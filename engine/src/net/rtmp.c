#include "rtmp.h"
#include <stdlib.h>
#include <string.h>

#define MAX_MSG (16 << 20)
typedef struct { int id; uint32_t ts, delta; int len, type; uint32_t sid; bool ext; buf_t b; } chan;

struct rtmp {
    conn *c;
    chan ch[32]; int nch;
    int in_chunk, out_chunk;
    uint32_t window; int64_t in_bytes, acked;
    uint32_t sid;
    int tx;
    uint8_t rb[16384]; int rp, rn;
    buf_t msg, out;
};

/* ------------------------------------------------------------------ AMF0 */

static void a_num(buf_t *b, double v) { uint64_t u; memcpy(&u, &v, 8); buf_u8(b, 0); buf_be64(b, u); }
static void a_bool(buf_t *b, bool v) { buf_u8(b, 1); buf_u8(b, v); }
static void a_str(buf_t *b, const char *s) { size_t n = strlen(s); if (n > 65535) n = 65535; buf_u8(b, 2); buf_be16(b, (unsigned)n); buf_put(b, s, n); }
static void a_null(buf_t *b) { buf_u8(b, 5); }
static void a_obj(buf_t *b) { buf_u8(b, 3); }
static void a_key(buf_t *b, const char *k) { buf_be16(b, (unsigned)strlen(k)); buf_puts(b, k); }
static void a_end(buf_t *b) { buf_be24(b, 9); }

static json *a_read(const uint8_t *d, int n, int *o, int depth)
{
    if (*o >= n || depth > 16) return NULL;
    int t = d[(*o)++], l;
    switch (t) {
    case 0: {
        if (*o + 8 > n) return NULL;
        uint64_t u = rd64(d + *o);
        double v;
        memcpy(&v, &u, 8);
        *o += 8;
        return j_new_num(v);
    }
    case 1: if (*o >= n) return NULL; return j_new_bool(d[(*o)++]);
    case 2: case 12: {
        int w = t == 2 ? 2 : 4;
        if (*o + w > n) return NULL;
        l = w == 2 ? (int)rd16(d + *o) : (int)rd32(d + *o);
        *o += w;
        if (l < 0 || l > n - *o) return NULL;
        json *j = j_new(J_STR);
        j->str = x_strndup((const char *)d + *o, (size_t)l);
        *o += l;
        return j;
    }
    case 3: case 8: {
        if (t == 8) *o += 4;
        json *j = j_new(J_OBJ);
        while (*o + 3 <= n) {
            l = (int)rd16(d + *o);
            *o += 2;
            if (!l && d[*o] == 9) { (*o)++; return j; }
            if (l > n - *o) break;
            char *k = x_strndup((const char *)d + *o, (size_t)l);
            *o += l;
            json *v = a_read(d, n, o, depth + 1);
            if (v) j_set(j, k, v);
            free(k);
            if (!v) break;
        }
        return j;
    }
    case 5: case 6: return j_new(J_NULL);
    case 10: {
        if (*o + 4 > n) return NULL;
        uint32_t c = rd32(d + *o);
        *o += 4;
        json *j = j_new(J_ARR);
        while (c--) { json *v = a_read(d, n, o, depth + 1); if (!v) break; j_push(j, v); }
        return j;
    }
    case 11: *o += 10; return j_new(J_NULL);
    default: return NULL;
    }
}

static json *a_all(const uint8_t *d, int n)
{
    json *a = j_new(J_ARR), *v;
    int o = 0;
    while (o < n && (v = a_read(d, n, &o, 0))) j_push(a, v);
    return a;
}
static const char *at_str(const json *a, int i) { json *j = j_at(a, i); return j && j->type == J_STR ? j->str : ""; }

/* ---------------------------------------------------------------- chunks */

static bool rd(rtmp *r, void *d, int n)
{
    uint8_t *p = d;
    while (n) {
        if (r->rp == r->rn) { r->rp = 0; r->rn = conn_read(r->c, r->rb, sizeof r->rb); if (r->rn <= 0) { r->rn = 0; return false; } r->in_bytes += r->rn; }
        int k = TSR_MIN(n, r->rn - r->rp);
        memcpy(p, r->rb + r->rp, (size_t)k);
        p += k; r->rp += k; n -= k;
    }
    return true;
}

static bool send_msg(rtmp *r, int csid, int type, uint32_t ts, uint32_t sid, const uint8_t *d, int n)
{
    buf_t *b = &r->out;
    b->len = 0;
    uint32_t t = ts >= 0xFFFFFF ? 0xFFFFFF : ts;
    buf_u8(b, (unsigned)csid);
    buf_be24(b, t);
    buf_be24(b, (unsigned)n);
    buf_u8(b, (unsigned)type);
    uint8_t le[4] = { (uint8_t)sid, (uint8_t)(sid >> 8), (uint8_t)(sid >> 16), (uint8_t)(sid >> 24) };
    buf_put(b, le, 4);
    if (t == 0xFFFFFF) buf_be32(b, ts);
    for (int o = 0; o < n;) {
        if (o) { buf_u8(b, 0xC0 | (unsigned)csid); if (t == 0xFFFFFF) buf_be32(b, ts); }
        int k = TSR_MIN(n - o, r->out_chunk);
        buf_put(b, d + o, (size_t)k);
        o += k;
    }
    return conn_write(r->c, b->p, b->len);
}

static bool send_ctl(rtmp *r, int type, uint32_t v)
{
    uint8_t d[5];
    wr32(d, v);
    d[4] = 2;
    return send_msg(r, 2, type, 0, 0, d, type == 6 ? 5 : 4);
}
static bool send_event(rtmp *r, int ev, uint32_t a, uint32_t b, bool two)
{
    uint8_t d[10];
    wr16(d, (unsigned)ev); wr32(d + 2, a); wr32(d + 6, b);
    return send_msg(r, 2, 4, 0, 0, d, two ? 10 : 6);
}

/* One complete message into r->msg; its type, or 0 at the end. Messages of the
 * protocol itself (types 1 to 6) are dealt with here; the caller passes over them. */
static int read_msg(rtmp *r, uint32_t *ts, uint32_t *sid)
{
    for (;;) {
        uint8_t h[12];
        if (!rd(r, h, 1)) return 0;
        int fmt = h[0] >> 6, id = h[0] & 63;
        if (id == 0) { if (!rd(r, h, 1)) return 0; id = 64 + h[0]; }
        else if (id == 1) { if (!rd(r, h, 2)) return 0; id = 64 + h[0] + h[1] * 256; }
        chan *c = NULL;
        for (int i = 0; i < r->nch; i++) if (r->ch[i].id == id) c = &r->ch[i];
        if (!c) { if (r->nch == ARRAY_LEN(r->ch)) return 0; c = &r->ch[r->nch++]; c->id = id; }
        static const int hs[4] = { 11, 7, 3, 0 };
        if (hs[fmt] && !rd(r, h, hs[fmt])) return 0;
        uint32_t t = c->ext ? 0xFFFFFF : 0;
        if (fmt < 3) t = rd24(h);
        if (fmt < 2) { c->len = (int)rd24(h + 3); c->type = h[6]; }
        if (fmt == 0) c->sid = h[7] | (uint32_t)h[8] << 8 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 24;
        if (fmt < 3) c->ext = t == 0xFFFFFF;
        if (c->ext) { if (!rd(r, h, 4)) return 0; t = rd32(h); }
        if (!c->b.len) { /* a new message */
            if (fmt == 0) { c->ts = t; c->delta = 0; }
            else if (fmt < 3) { c->delta = t; c->ts += t; }
            else c->ts += c->delta;
        }
        if (c->len > MAX_MSG) return 0;
        int k = TSR_MIN(c->len - (int)c->b.len, r->in_chunk);
        if (k > 0) { if (!rd(r, buf_reserve(&c->b, (size_t)k), k)) return 0; c->b.len += (size_t)k; }
        if (r->window && r->in_bytes - r->acked > r->window / 2) { r->acked = r->in_bytes; if (!send_ctl(r, 3, (uint32_t)r->in_bytes)) return 0; }
        if ((int)c->b.len < c->len) continue;
        buf_t m = r->msg;
        r->msg = c->b;
        c->b = m;
        c->b.len = 0;
        const uint8_t *d = r->msg.p;
        int n = (int)r->msg.len;
        switch (c->type) {
        case 1: if (n >= 4) { uint32_t v = rd32(d) & 0x7fffffff; if (v < 1) return 0; r->in_chunk = (int)TSR_MIN(v, MAX_MSG); } break;
        case 5: if (n >= 4) r->window = rd32(d); break;
        case 4: if (n >= 6 && rd16(d) == 6 && !send_event(r, 7, rd32(d + 2), 0, false)) return 0; break;
        default: break;
        }
        *ts = c->ts;
        *sid = c->sid;
        return c->type;
    }
}

static bool send_cmd(rtmp *r, uint32_t sid, buf_t *b) { bool ok = send_msg(r, sid ? 5 : 3, 20, 0, sid, b->p, (int)b->len); b->len = 0; return ok; }

static void rtmp_free(rtmp *r)
{
    if (!r) return;
    conn_close(r->c);
    for (int i = 0; i < r->nch; i++) buf_free(&r->ch[i].b);
    buf_free(&r->msg); buf_free(&r->out);
    free(r);
}

static rtmp *rtmp_new(conn *c) { rtmp *r = x_calloc(1, sizeof *r); r->c = c; r->in_chunk = r->out_chunk = 128; return r; }

/* ---------------------------------------------------------------- client */

/* Waits for the answer to a transaction or for an onStatus. */
static json *wait_answer(rtmp *r, int tx, bool status, char *err, size_t cap)
{
    int64_t end = now_ms() + 15000;
    while (now_ms() < end) {
        uint32_t ts, sid;
        int t = read_msg(r, &ts, &sid);
        if (!t) { snprintf(err, cap, conn_timed_out(r->c) ? "no answer from the server" : "the server closed the connection"); return NULL; }
        if (t != 20 && t != 17) continue;
        int skip = t == 17;
        json *a = a_all(r->msg.p + skip, (int)r->msg.len - skip);
        const char *n = at_str(a, 0);
        json *id = j_at(a, 1), *info = j_at(a, 3);
        if (!strcmp(n, "_error") && id && (int)id->num == tx) { snprintf(err, cap, "refused: %s", j_str(info, "description", j_str(info, "code", "error"))); j_free(a); return NULL; }
        if (status && !strcmp(n, "onStatus")) {
            if (!strcmp(j_str(info, "level", ""), "error")) { snprintf(err, cap, "%s", j_str(info, "description", j_str(info, "code", "refused"))); j_free(a); return NULL; }
            return a;
        }
        if (!status && !strcmp(n, "_result") && id && (int)id->num == tx) return a;
        j_free(a);
    }
    snprintf(err, cap, "no answer from the server");
    return NULL;
}

rtmp *rtmp_open(const char *url, bool publish, bool verify, const volatile int *stop, char *err, size_t cap)
{
    url_t u;
    if (!url_parse(url, &u) || !u.host[0]) { snprintf(err, cap, "bad address"); return NULL; }
    bool tls = !strcmp(u.scheme, "rtmps");
    char *path = u.path + 1, *key = strrchr(path, '/');
    if (!key || !key[1]) { snprintf(err, cap, "the address needs an application and a stream name: rtmp://host/app/stream"); return NULL; }
    *key++ = 0;
    int port = u.port ? u.port : tls ? 443 : 1935;
    conn *c = conn_open(u.host, port, tls, verify, 15000, stop, err, cap);
    if (!c) return NULL;
    rtmp *r = rtmp_new(c);
    uint8_t *h = x_calloc(1, 1537 + 3073);
    buf_t b = { 0 };
    json *a = NULL;
    char *full = x_sprintf("%s%s%s", key, u.query[0] ? "?" : "", u.query);
    char *tc = x_sprintf("%s://%s:%d/%s", u.scheme, u.host, port, path);
    bool ok = false;
    h[0] = 3;
    plat_random(h + 9, 1528);
    if (!conn_write(c, h, 1537) || !rd(r, h + 1537, 3073) || !conn_write(c, h + 1538, 1536)) { snprintf(err, cap, "RTMP handshake failed"); goto out; }
    a_str(&b, "connect"); a_num(&b, ++r->tx);
    a_obj(&b);
    a_key(&b, "app"); a_str(&b, path);
    if (publish) { a_key(&b, "type"); a_str(&b, "nonprivate"); }
    a_key(&b, "flashVer"); a_str(&b, publish ? "FMLE/3.0 (compatible; tsremux)" : "LNX 9,0,124,2");
    a_key(&b, "tcUrl"); a_str(&b, tc);
    a_key(&b, "fourCcList"); buf_u8(&b, 10); buf_be32(&b, 2); a_str(&b, "hvc1"); a_str(&b, "avc1");
    if (!publish) {
        a_key(&b, "fpad"); a_bool(&b, false);
        a_key(&b, "capabilities"); a_num(&b, 15);
        a_key(&b, "audioCodecs"); a_num(&b, 4071);
        a_key(&b, "videoCodecs"); a_num(&b, 252);
        a_key(&b, "videoFunction"); a_num(&b, 1);
    }
    a_end(&b);
    if (!send_cmd(r, 0, &b) || !(a = wait_answer(r, r->tx, false, err, cap))) goto out;
    j_free(a);
    a = NULL;
    r->out_chunk = 60000;
    send_ctl(r, 1, 60000);
    if (publish) {
        a_str(&b, "releaseStream"); a_num(&b, ++r->tx); a_null(&b); a_str(&b, full); send_cmd(r, 0, &b);
        a_str(&b, "FCPublish"); a_num(&b, ++r->tx); a_null(&b); a_str(&b, full); send_cmd(r, 0, &b);
    } else send_ctl(r, 5, 2500000);
    a_str(&b, "createStream"); a_num(&b, ++r->tx); a_null(&b);
    if (!send_cmd(r, 0, &b) || !(a = wait_answer(r, r->tx, false, err, cap))) goto out;
    json *sid = j_at(a, 3);
    r->sid = sid ? (uint32_t)sid->num : 1;
    j_free(a);
    a = NULL;
    if (publish) { a_str(&b, "publish"); a_num(&b, ++r->tx); a_null(&b); a_str(&b, full); a_str(&b, "live"); }
    else { send_event(r, 3, r->sid, 3000, true); a_str(&b, "play"); a_num(&b, ++r->tx); a_null(&b); a_str(&b, full); a_num(&b, -2000); }
    if (!send_cmd(r, r->sid, &b) || !(a = wait_answer(r, r->tx, true, err, cap))) goto out;
    ok = true;
out:
    j_free(a);
    buf_free(&b);
    free(h); free(full); free(tc);
    if (!ok) { rtmp_free(r); return NULL; }
    return r;
}

void rtmp_close(rtmp *r)
{
    if (!r) return;
    buf_t b = { 0 };
    conn_set_timeout(r->c, 300);
    a_str(&b, "deleteStream"); a_num(&b, ++r->tx); a_null(&b); a_num(&b, r->sid);
    send_cmd(r, 0, &b);
    buf_free(&b);
    rtmp_free(r);
}

bool rtmp_send(rtmp *r, int type, uint32_t ts, const uint8_t *d, int n)
{
    /* acknowledgements and pings of the server are answered on the way */
    while (r->rp < r->rn || conn_poll(r->c, 0) == 1) {
        uint32_t t, s;
        int k = read_msg(r, &t, &s);
        if (!k) return false;
        if (k == 20) {
            json *a = a_all(r->msg.p, (int)r->msg.len);
            bool bad = !strcmp(at_str(a, 0), "onStatus") && !strcmp(j_str(j_at(a, 3), "level", ""), "error");
            j_free(a);
            if (bad) return false;
        }
        if (r->rp == r->rn && conn_poll(r->c, 0) != 1) break;
    }
    return send_msg(r, type == 8 ? 4 : type == 9 ? 6 : 5, type, ts, r->sid, d, n);
}

int rtmp_recv(rtmp *r, uint32_t *ts, const uint8_t **d, int *n, char *err, size_t cap)
{
    for (;;) {
        uint32_t sid;
        int t = read_msg(r, ts, &sid);
        if (!t) { snprintf(err, cap, conn_timed_out(r->c) ? "no data" : "the server closed the connection"); return 0; }
        if (t == 8 || t == 9 || t == 18) { *d = r->msg.p; *n = (int)r->msg.len; return t; }
        if (t == 20) {
            json *a = a_all(r->msg.p, (int)r->msg.len);
            const char *code = j_str(j_at(a, 3), "code", "");
            bool end = !strcmp(at_str(a, 0), "onStatus") && (!strcmp(code, "NetStream.Play.Stop") || !strcmp(code, "NetStream.Play.UnpublishNotify") || !strcmp(code, "NetStream.Play.StreamNotFound"));
            if (end) snprintf(err, cap, "%s", code);
            j_free(a);
            if (end) return 0;
        }
    }
}

/* ---------------------------------------------------------------- server */

struct rtmp_server { sock_t l; thr_t th; volatile int stop, active; rtmp_server_cb cb; };
typedef struct { rtmp_server *s; sock_t c; addr_t from; } peer;

static bool status(rtmp *r, uint32_t sid, const char *level, const char *code, const char *text)
{
    buf_t b = { 0 };
    a_str(&b, "onStatus"); a_num(&b, 0); a_null(&b);
    a_obj(&b);
    a_key(&b, "level"); a_str(&b, level);
    a_key(&b, "code"); a_str(&b, code);
    a_key(&b, "description"); a_str(&b, text);
    a_end(&b);
    bool ok = send_cmd(r, sid, &b);
    buf_free(&b);
    return ok;
}

static void play_loop(rtmp *r, rtmp_server *s, fan_sub *sub, uint32_t sid)
{
    while (!at_load(&s->stop)) {
        blk *b = fan_pop(sub, 100);
        if (b) {
            bool ok = send_msg(r, b->type == 8 ? 4 : 6, b->type, b->ts, sid, b->d, b->len);
            blk_unref(b);
            if (!ok) return;
        } else if (fan_closed(sub)) { status(r, sid, "status", "NetStream.Play.Stop", "the stream has ended"); return; }
        while (r->rp < r->rn || conn_poll(r->c, 0) == 1) {
            uint32_t t, x;
            int k = read_msg(r, &t, &x);
            if (!k) return;
            if (k == 20) {
                json *a = a_all(r->msg.p, (int)r->msg.len);
                bool end = !strcmp(at_str(a, 0), "deleteStream") || !strcmp(at_str(a, 0), "closeStream");
                j_free(a);
                if (end) return;
            }
        }
    }
}

static void session(void *arg)
{
    peer *k = arg;
    rtmp_server *s = k->s;
    char who[80], app[256] = "", path[600];
    addr_text(&k->from, who, sizeof who);
    rtmp *r = rtmp_new(conn_from(k->c, NULL, &s->stop));
    free(k);
    uint8_t *h = x_calloc(1, 1537 + 1536 * 2);
    buf_t b = { 0 };
    void *pub = NULL;
    if (!rd(r, h, 1537) || h[0] != 3) goto out;
    uint8_t *o = x_calloc(1, 3073);
    o[0] = 3;
    plat_random(o + 9, 1528);
    memcpy(o + 1537, h + 1, 1536);
    bool hs = conn_write(r->c, o, 3073) && rd(r, h, 1536);
    free(o);
    if (!hs) goto out;
    for (;;) {
        uint32_t ts, sid;
        int t = read_msg(r, &ts, &sid);
        if (!t) break;
        if ((t == 8 || t == 9 || t == 18) && pub) { if (!s->cb.tag(pub, t, ts, r->msg.p, (int)r->msg.len)) break; continue; }
        if (t != 20 && t != 17) continue;
        int skip = t == 17;
        json *a = a_all(r->msg.p + skip, (int)r->msg.len - skip);
        const char *n = at_str(a, 0);
        double tx = j_at(a, 1) ? j_at(a, 1)->num : 0;
        bool ok = true;
        if (!strcmp(n, "connect")) {
            x_strlcpy(app, j_str(j_at(a, 2), "app", ""), sizeof app);
            app[strcspn(app, "?")] = 0;
            size_t l = strlen(app);
            while (l && app[l - 1] == '/') app[--l] = 0;
            send_ctl(r, 5, 2500000);
            send_ctl(r, 6, 2500000);
            send_ctl(r, 1, 60000);
            r->out_chunk = 60000;
            a_str(&b, "_result"); a_num(&b, tx);
            a_obj(&b); a_key(&b, "fmsVer"); a_str(&b, "FMS/3,0,1,123"); a_key(&b, "capabilities"); a_num(&b, 31); a_end(&b);
            a_obj(&b); a_key(&b, "level"); a_str(&b, "status"); a_key(&b, "code"); a_str(&b, "NetConnection.Connect.Success");
            a_key(&b, "description"); a_str(&b, "Connection succeeded."); a_key(&b, "objectEncoding"); a_num(&b, 0); a_end(&b);
            ok = send_cmd(r, 0, &b);
        } else if (!strcmp(n, "createStream")) {
            a_str(&b, "_result"); a_num(&b, tx); a_null(&b); a_num(&b, 1);
            ok = send_cmd(r, 0, &b);
        } else if (!strcmp(n, "publish") || !strcmp(n, "play")) {
            char key[256];
            x_strlcpy(key, at_str(a, 3), sizeof key);
            key[strcspn(key, "?")] = 0;
            snprintf(path, sizeof path, "%s/%s", app, key);
            if (n[1] == 'u') {
                if (!pub) pub = s->cb.publish(s->cb.ctx, path, who);
                ok = pub ? status(r, sid, "status", "NetStream.Publish.Start", "publishing") : (status(r, sid, "error", "NetStream.Publish.BadName", "no such input, or it is in use"), false);
            } else {
                fan_sub *f = s->cb.play(s->cb.ctx, path);
                if (!f) { status(r, sid, "error", "NetStream.Play.StreamNotFound", "no such stream"); ok = false; }
                else {
                    send_event(r, 0, sid, 0, false);
                    status(r, sid, "status", "NetStream.Play.Reset", "playing");
                    if (status(r, sid, "status", "NetStream.Play.Start", "playing")) play_loop(r, s, f, sid);
                    fan_unsubscribe(f);
                    ok = false;
                }
            }
        } else if (!strcmp(n, "getStreamLength")) { a_str(&b, "_result"); a_num(&b, tx); a_null(&b); a_num(&b, 0); ok = send_cmd(r, 0, &b); }
        else if (!strcmp(n, "deleteStream") || !strcmp(n, "FCUnpublish") || !strcmp(n, "closeStream")) ok = !pub;
        else if (tx > 0 && strcmp(n, "_checkbw")) { a_str(&b, "_result"); a_num(&b, tx); a_null(&b); a_null(&b); ok = send_cmd(r, 0, &b); }
        j_free(a);
        if (!ok) break;
    }
out:
    if (pub) s->cb.unpublish(pub);
    free(h);
    buf_free(&b);
    rtmp_free(r);
    at_add(&s->active, -1);
}

static void acceptor(void *arg)
{
    rtmp_server *s = arg;
    while (!at_load(&s->stop)) {
        if (sock_wait(s->l, false, 200) <= 0) continue;
        peer *k = x_calloc(1, sizeof *k);
        k->s = s;
        k->c = tcp_accept(s->l, &k->from);
        if (k->c == SOCK_BAD) { free(k); sleep_ms(10); continue; }
        if (at_add(&s->active, 1) > 512 || !thr_detached(session, k, "tsr-rtmp")) { at_add(&s->active, -1); sock_close(k->c); free(k); }
    }
}

rtmp_server *rtmp_server_new(const char *bind, int port, const rtmp_server_cb *cb, char *err, size_t cap)
{
    sock_t l = tcp_listen(bind, port, err, cap);
    if (l == SOCK_BAD) return NULL;
    sock_nonblock(l, true);
    rtmp_server *s = x_calloc(1, sizeof *s);
    s->l = l; s->cb = *cb;
    if (!thr_start(&s->th, acceptor, s, "tsr-rtmp-srv", 0)) { sock_close(l); free(s); return NULL; }
    return s;
}
void rtmp_server_free(rtmp_server *s)
{
    if (!s) return;
    at_store(&s->stop, 1);
    thr_join(s->th);
    sock_close(s->l);
    while (at_load(&s->active) > 0) sleep_ms(10);
    free(s);
}
