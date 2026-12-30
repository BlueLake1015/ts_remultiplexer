#include "http.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- client */

struct http_client {
    http_opts o;
    const volatile int *stop;
    conn *c;
    char host[256]; int port; bool tls;
    uint8_t in[16384]; int pos, len;
};

http_client *http_new(const http_opts *o, const volatile int *stop)
{
    http_client *h = x_calloc(1, sizeof *h);
    h->o = *o;
    h->stop = stop;
    if (!h->o.user_agent[0]) x_strlcpy(h->o.user_agent, "tsremux/1.0", sizeof h->o.user_agent);
    if (!h->o.timeout_ms) h->o.timeout_ms = 10000;
    return h;
}

static void drop(http_client *h) { conn_close(h->c); h->c = NULL; h->pos = h->len = 0; }
void http_free(http_client *h) { if (!h) return; drop(h); free(h); }

static int fill(http_client *h) { h->pos = 0; h->len = conn_read(h->c, h->in, sizeof h->in); if (h->len < 0) { h->len = 0; return -1; } return h->len; }

static bool line(http_client *h, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        if (h->pos == h->len && fill(h) <= 0) return false;
        char c = (char)h->in[h->pos++];
        if (c == '\n') break;
        if (n + 1 < cap) out[n++] = c;
    }
    if (n && out[n - 1] == '\r') n--;
    out[n] = 0;
    return true;
}

typedef struct { int status; int64_t length; bool chunked, close; char location[2048]; } reply;

static bool request(http_client *h, const url_t *u, int64_t from, int64_t len, reply *r, char *err, size_t cap)
{
    bool tls = !strcmp(u->scheme, "https");
    int port = u->port ? u->port : tls ? 443 : 80;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused = h->c != NULL;
        if (h->c && (strcmp(h->host, u->host) || h->port != port || h->tls != tls)) { drop(h); reused = false; }
        if (!h->c) {
            h->c = conn_open(u->host, port, tls, h->o.verify, h->o.timeout_ms, h->stop, err, cap);
            if (!h->c) return false;
            x_strlcpy(h->host, u->host, sizeof h->host); h->port = port; h->tls = tls; h->pos = h->len = 0;
        }
        buf_t b = { 0 };
        buf_printf(&b, "GET %s%s%s HTTP/1.1\r\nHost: %s", u->path, u->query[0] ? "?" : "", u->query, u->host);
        if (u->port) buf_printf(&b, ":%d", u->port);
        buf_printf(&b, "\r\nUser-Agent: %s\r\nAccept: */*\r\nConnection: keep-alive\r\n", h->o.user_agent);
        if (from >= 0 && len > 0) buf_printf(&b, "Range: bytes=%lld-%lld\r\n", (long long)from, (long long)(from + len - 1));
        if (u->user[0]) {
            char *p = x_sprintf("%s:%s", u->user, u->pass), *e = b64_encode((uint8_t *)p, strlen(p));
            buf_printf(&b, "Authorization: Basic %s\r\n", e);
            free(p); free(e);
        }
        for (const char *p = h->o.headers; *p;) { /* one header a line */
            size_t n = strcspn(p, "\r\n");
            if (n) buf_printf(&b, "%.*s\r\n", (int)n, p);
            p += n;
            while (*p == '\r' || *p == '\n') p++;
        }
        buf_puts(&b, "\r\n");
        char l[2300];
        bool ok = conn_write(h->c, b.p, b.len) && line(h, l, sizeof l);
        buf_free(&b);
        if (!ok) {
            bool late = conn_timed_out(h->c);
            drop(h);
            if (reused && !late) continue; /* the server had closed the idle connection */
            snprintf(err, cap, late ? "%s does not answer" : "%s closed the connection", u->host);
            return false;
        }
        memset(r, 0, sizeof *r);
        r->length = -1;
        if (sscanf(l, "HTTP/%*d.%*d %d", &r->status) != 1) { snprintf(err, cap, "not an HTTP answer"); drop(h); return false; }
        r->close = !strncmp(l, "HTTP/1.0", 8);
        while ((ok = line(h, l, sizeof l)) && l[0]) {
            char *v = strchr(l, ':');
            if (!v) continue;
            *v++ = 0;
            v = str_trim(v);
            if (!strcasecmp(l, "content-length")) r->length = strtoll(v, NULL, 10);
            else if (!strcasecmp(l, "transfer-encoding")) r->chunked = strstr(v, "chunked") != NULL;
            else if (!strcasecmp(l, "connection")) { if (!strcasecmp(v, "close")) r->close = true; else if (!strcasecmp(v, "keep-alive")) r->close = false; }
            else if (!strcasecmp(l, "location")) x_strlcpy(r->location, v, sizeof r->location);
        }
        if (!ok) { snprintf(err, cap, "the answer is cut off"); drop(h); return false; }
        return true;
    }
    return false;
}

static bool feed(http_client *h, int64_t n, bool (*cb)(void *, const uint8_t *, int), void *ctx, bool *stop)
{
    while (n) {
        if (h->pos == h->len) { int r = fill(h); if (r <= 0) return n < 0 && r == 0; }
        int k = h->len - h->pos;
        if (n > 0 && k > n) k = (int)n;
        if (!cb(ctx, h->in + h->pos, k)) { *stop = true; return true; }
        h->pos += k;
        if (n > 0) n -= k;
    }
    return true;
}

static int transfer(http_client *h, const char *url0, int64_t from, int64_t len, bool (*cb)(void *, const uint8_t *, int), void *ctx, char **final, char *err, size_t cap)
{
    char *url = x_strdup(url0);
    reply r;
    int status = 0;
    for (int hop = 0; ; hop++) {
        url_t u;
        if (hop > 8) { snprintf(err, cap, "too many redirections"); break; }
        if (!url_parse(url, &u) || (strcmp(u.scheme, "http") && strcmp(u.scheme, "https"))) { snprintf(err, cap, "bad address %s", url); break; }
        if (!request(h, &u, from, len, &r, err, cap)) break;
        bool redir = (r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) && r.location[0];
        if (redir || r.status < 200 || r.status > 299) {
            drop(h);
            if (redir) { char *n = url_resolve(url, r.location); free(url); url = n; continue; }
            snprintf(err, cap, "HTTP status %d", r.status);
            status = r.status;
            break;
        }
        bool stop = false, ok = true;
        if (r.chunked) {
            char l[64];
            for (;;) {
                if (!(ok = line(h, l, sizeof l))) break;
                int64_t n = strtoll(l, NULL, 16);
                if (n <= 0) { while ((ok = line(h, l, sizeof l)) && l[0]) {} break; }
                if (!(ok = feed(h, n, cb, ctx, &stop)) || stop || !(ok = line(h, l, sizeof l))) break;
            }
        } else ok = feed(h, r.length, cb, ctx, &stop);
        if (!ok) snprintf(err, cap, conn_timed_out(h->c) ? "time over while reading" : "connection lost while reading");
        if (!ok || stop || r.close || (!r.chunked && r.length < 0)) drop(h);
        status = ok ? r.status : 0;
        break;
    }
    if (final && status) *final = url; else free(url);
    return status;
}

typedef struct { buf_t *b; size_t max; bool over; } sink;
static bool to_buf(void *ctx, const uint8_t *d, int n)
{
    sink *s = ctx;
    if (s->b->len + (size_t)n > s->max) { s->over = true; return false; }
    buf_put(s->b, d, (size_t)n);
    return true;
}

int http_get(http_client *h, const char *url, int64_t from, int64_t len, size_t max, buf_t *body, char **final, char *err, size_t cap)
{
    sink s = { body, max, false };
    body->len = 0;
    int r = transfer(h, url, from, len, to_buf, &s, final, err, cap);
    if (r < 200 || r > 299) { if (final && r) { free(*final); *final = NULL; } return 0; }
    if (r && s.over) { snprintf(err, cap, "the resource is too large"); if (final) { free(*final); *final = NULL; } return 0; }
    /* a server without ranges sends everything */
    if (r == 200 && from >= 0 && len > 0 && (int64_t)body->len > from) {
        buf_drop(body, (size_t)from);
        if ((int64_t)body->len > len) body->len = (size_t)len;
    }
    return r;
}

int http_stream(http_client *h, const char *url, bool (*cb)(void *, const uint8_t *, int), void *ctx, char *err, size_t cap)
{
    return transfer(h, url, -1, -1, cb, ctx, NULL, err, cap);
}

/* ---------------------------------------------------------------- server */

struct http_server {
    sock_t l;
    tls_server *tls;
    volatile int stop, active;
    int max_conn; size_t max_body;
    http_handler fn; void *ctx;
    thr_t th;
};
typedef struct { http_server *s; sock_t c; addr_t from; } client;

void http_res_copy(http_res *r, int status, const char *ctype, const void *d, size_t n)
{
    void *p = x_malloc(n + 1);
    memcpy(p, d, n);
    r->status = status; r->data = p; r->len = n; r->release = free; r->owner = p;
    x_strlcpy(r->ctype, ctype, sizeof r->ctype);
}
void http_res_take(http_res *r, int status, const char *ctype, char *t)
{
    r->status = status; r->data = t; r->len = strlen(t); r->release = free; r->owner = t;
    x_strlcpy(r->ctype, ctype, sizeof r->ctype);
}

static const char *reason(int s)
{
    switch (s) {
    case 200: return "OK"; case 201: return "Created"; case 204: return "No Content"; case 206: return "Partial Content";
    case 302: return "Found"; case 304: return "Not Modified"; case 400: return "Bad Request"; case 401: return "Unauthorized";
    case 403: return "Forbidden"; case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 409: return "Conflict";
    case 413: return "Payload Too Large"; case 429: return "Too Many Requests"; case 503: return "Service Unavailable";
    default: return s < 400 ? "OK" : "Error";
    }
}

static bool serve_one(http_server *s, conn *c, buf_t *in, const char *peer, bool secure)
{
    char *hend = NULL;
    http_req rq;
    memset(&rq, 0, sizeof rq);
    x_strlcpy(rq.peer, peer, sizeof rq.peer);
    rq.secure = secure;
    for (;;) {
        if (in->len) { buf_reserve(in, 1); in->p[in->len] = 0; hend = strstr((char *)in->p, "\r\n\r\n"); }
        if (hend) break;
        if (in->len > 32768) return false;
        int r = conn_read(c, buf_reserve(in, 4096), 4095);
        if (r <= 0) return false;
        in->len += (size_t)r;
    }
    size_t hl = (size_t)(hend - (char *)in->p) + 4, need = 0;
    char *h = x_strndup((char *)in->p, hl - 2), *ln = h, *nx;
    bool ok = true, chunked = false, http11 = true, expect = false;
    for (int i = 0; ln && *ln; ln = nx, i++) {
        nx = strstr(ln, "\r\n");
        if (nx) { *nx = 0; nx += 2; }
        if (!i) {
            char target[2100], ver[16];
            if (sscanf(ln, "%7s %2099s %15s", rq.method, target, ver) != 3) { ok = false; break; }
            http11 = !strcmp(ver, "HTTP/1.1");
            rq.keep_alive = http11;
            char *q = strchr(target, '?');
            if (q) { *q++ = 0; x_strlcpy(rq.query, q, sizeof rq.query); }
            url_decode(target);
            x_strlcpy(rq.path, target, sizeof rq.path);
            continue;
        }
        char *v = strchr(ln, ':');
        if (!v) continue;
        *v++ = 0;
        v = str_trim(v);
        if (!strcasecmp(ln, "content-length")) need = (size_t)strtoull(v, NULL, 10);
        else if (!strcasecmp(ln, "transfer-encoding")) chunked = true;
        else if (!strcasecmp(ln, "connection")) rq.keep_alive = http11 ? strcasecmp(v, "close") != 0 : strcasecmp(v, "keep-alive") == 0;
        else if (!strcasecmp(ln, "host")) x_strlcpy(rq.host, v, sizeof rq.host);
        else if (!strcasecmp(ln, "cookie")) x_strlcpy(rq.cookie, v, sizeof rq.cookie);
        else if (!strcasecmp(ln, "authorization")) x_strlcpy(rq.auth, v, sizeof rq.auth);
        else if (!strcasecmp(ln, "content-type")) x_strlcpy(rq.ctype, v, sizeof rq.ctype);
        else if (!strcasecmp(ln, "origin")) x_strlcpy(rq.origin, v, sizeof rq.origin);
        else if (!strcasecmp(ln, "expect")) expect = true;
    }
    free(h);
    http_res rs;
    memset(&rs, 0, sizeof rs);
    if (!ok || chunked) { http_res_copy(&rs, 400, "text/plain", "bad request", 11); rq.keep_alive = false; need = 0; }
    else if (need > s->max_body) { http_res_copy(&rs, 413, "text/plain", "too large", 9); rq.keep_alive = false; need = 0; }
    else {
        if (expect && in->len < hl + need) conn_write(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        while (in->len < hl + need) {
            int r = conn_read(c, buf_reserve(in, 65536), 65535);
            if (r <= 0) return false;
            in->len += (size_t)r;
        }
        buf_reserve(in, 1);
        uint8_t save = in->p[hl + need];
        in->p[hl + need] = 0;
        rq.body = (char *)in->p + hl;
        rq.body_len = need;
        s->fn(s->ctx, &rq, &rs);
        in->p[hl + need] = save;
        if (!rs.status) http_res_copy(&rs, 404, "text/plain", "not found", 9);
    }
    buf_t o = { 0 };
    buf_printf(&o, "HTTP/1.1 %d %s\r\nContent-Length: %zu\r\n", rs.status, reason(rs.status), rs.len);
    if (rs.ctype[0]) buf_printf(&o, "Content-Type: %s\r\n", rs.ctype);
    if (rs.no_cache) buf_puts(&o, "Cache-Control: no-store\r\n");
    buf_puts(&o, rs.extra);
    buf_printf(&o, "Connection: %s\r\n\r\n", rq.keep_alive ? "keep-alive" : "close");
    bool head = !strcmp(rq.method, "HEAD");
    if (!head && rs.len && rs.len < 65536) { buf_put(&o, rs.data, rs.len); ok = conn_write(c, o.p, o.len); }
    else ok = conn_write(c, o.p, o.len) && (head || !rs.len || conn_write(c, rs.data, rs.len));
    buf_free(&o);
    if (rs.release) rs.release(rs.owner);
    buf_drop(in, hl + need);
    return ok && rq.keep_alive;
}

static void client_main(void *arg)
{
    client *k = arg;
    http_server *s = k->s;
    char peer[80];
    addr_text(&k->from, peer, sizeof peer);
    conn *c = conn_from(k->c, s->tls, &s->stop);
    free(k);
    buf_t in = { 0 };
    if (c) {
        while (!at_load(&s->stop) && serve_one(s, c, &in, peer, s->tls != NULL)) conn_set_timeout(c, 30000);
        conn_close(c);
    }
    buf_free(&in);
    at_add(&s->active, -1);
}

static void accept_main(void *arg)
{
    http_server *s = arg;
    while (!at_load(&s->stop)) {
        if (sock_wait(s->l, false, 200) <= 0) continue;
        client *k = x_calloc(1, sizeof *k);
        k->s = s;
        k->c = tcp_accept(s->l, &k->from);
        if (k->c == SOCK_BAD) { free(k); sleep_ms(10); continue; }
        if (at_add(&s->active, 1) > s->max_conn || !thr_detached(client_main, k, "tsr-http")) {
            at_add(&s->active, -1);
            sock_close(k->c);
            free(k);
        }
    }
}

http_server *http_server_new(const char *bind, int port, tls_server *tls, int max_conn, size_t max_body, http_handler fn, void *ctx, char *err, size_t cap)
{
    sock_t l = tcp_listen(bind, port, err, cap);
    if (l == SOCK_BAD) return NULL;
    sock_nonblock(l, true);
    http_server *s = x_calloc(1, sizeof *s);
    s->l = l; s->tls = tls; s->max_conn = max_conn; s->max_body = max_body; s->fn = fn; s->ctx = ctx;
    if (!thr_start(&s->th, accept_main, s, "tsr-accept", 0)) { sock_close(l); free(s); return NULL; }
    return s;
}

void http_server_free(http_server *s)
{
    if (!s) return;
    at_store(&s->stop, 1);
    thr_join(s->th);
    sock_close(s->l);
    while (at_load(&s->active) > 0) sleep_ms(10);
    tls_server_free(s->tls);
    free(s);
}
