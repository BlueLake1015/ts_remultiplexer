#include "rtsp.h"
#include "sock.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ----------------------------------------------- messages, both directions */

typedef struct { int status; char method[16], uri[1024]; int cseq; char session[128]; int timeout; char transport[512], auth[1024], base[1024], range[64]; char *body; int body_len; } msg;

typedef struct {
    conn *c;
    uint8_t in[65536 + 16]; int len;
    int cseq;
    char url[1100], base[1100], session[128];
    char user[128], pass[128], realm[256], nonce[256]; bool digest, have_auth;
    int timeout;
} rtsp;

static void msg_free(msg *m) { free(m->body); m->body = NULL; }

static void header(msg *m, char *l)
{
    char *v = strchr(l, ':');
    if (!v) return;
    *v++ = 0;
    v = str_trim(v);
    if (!strcasecmp(l, "cseq")) m->cseq = atoi(v);
    else if (!strcasecmp(l, "content-length")) m->body_len = atoi(v);
    else if (!strcasecmp(l, "transport")) x_strlcpy(m->transport, v, sizeof m->transport);
    else if (!strcasecmp(l, "content-base")) x_strlcpy(m->base, v, sizeof m->base);
    else if (!strcasecmp(l, "session")) {
        const char *t = strstr(v, "timeout=");
        if (t) m->timeout = atoi(t + 8);
        x_strlcpy(m->session, v, sizeof m->session);
        m->session[strcspn(m->session, "; ")] = 0;
    } else if (!strcasecmp(l, "www-authenticate") && (!m->auth[0] || !strncasecmp(v, "digest", 6))) x_strlcpy(m->auth, v, sizeof m->auth);
}

/* Takes one message or interleaved frame out of the input.
 * 1 message, 2 frame (channel, data, size), 0 more data needed, -1 error. */
static int take(rtsp *r, msg *m, int *ch, uint8_t *frame, int *fn)
{
    int n = r->len;
    if (n < 4) return 0;
    if (r->in[0] == '$') {
        int l = (int)rd16(r->in + 2);
        if (n < 4 + l) return 0;
        *ch = r->in[1]; *fn = l;
        memcpy(frame, r->in + 4, (size_t)l);
        r->len -= 4 + l;
        memmove(r->in, r->in + 4 + l, (size_t)r->len);
        return 2;
    }
    r->in[n] = 0;
    if (r->in[0] == '\r' || r->in[0] == '\n') { r->len--; memmove(r->in, r->in + 1, (size_t)r->len); return take(r, m, ch, frame, fn); }
    char *e = strstr((char *)r->in, "\r\n\r\n");
    if (!e) return n > 16384 ? -1 : 0;
    int hl = (int)(e - (char *)r->in) + 4;
    char *h = x_strndup((char *)r->in, (size_t)hl - 2);
    memset(m, 0, sizeof *m);
    char *l = h, *nx;
    for (int i = 0; l && *l; l = nx, i++) {
        nx = strstr(l, "\r\n");
        if (nx) { *nx = 0; nx += 2; }
        if (i) { header(m, l); continue; }
        if (!strncmp(l, "RTSP/", 5)) { if (sscanf(l, "RTSP/%*s %d", &m->status) != 1) m->status = 500; }
        else if (sscanf(l, "%15s %1023s", m->method, m->uri) != 2) { free(h); return -1; }
    }
    free(h);
    if (m->body_len < 0 || m->body_len > 65536 - hl) return -1;
    if (n < hl + m->body_len) return 0;
    if (m->body_len) m->body = x_strndup((char *)r->in + hl, (size_t)m->body_len);
    r->len -= hl + m->body_len;
    memmove(r->in, r->in + hl + m->body_len, (size_t)r->len);
    return 1;
}

static int more(rtsp *r)
{
    int room = 65536 - r->len;
    if (room <= 0) return -1;
    int k = conn_read(r->c, r->in + r->len, room);
    if (k <= 0) return -1;
    r->len += k;
    return k;
}

/* ---------------------------------------------------------------- client */

static void auth_field(const char *h, const char *key, char *out, size_t cap)
{
    char k[32];
    snprintf(k, sizeof k, "%s=\"", key);
    const char *p = strstr(h, k);
    *out = 0;
    if (!p) return;
    p += strlen(k);
    size_t n = strcspn(p, "\"");
    if (n < cap) { memcpy(out, p, n); out[n] = 0; }
}

static bool call(rtsp *r, const char *method, const char *uri, const char *extra, const char *body, msg *m, char *err, size_t cap)
{
    uint8_t *fr = x_malloc(65536);
    bool ok = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        buf_t b = { 0 };
        buf_printf(&b, "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: tsremux/1.0\r\n", method, uri, ++r->cseq);
        if (r->session[0]) buf_printf(&b, "Session: %s\r\n", r->session);
        if (r->have_auth) {
            if (r->digest) {
                char *a1 = x_sprintf("%s:%s:%s", r->user, r->realm, r->pass), *a2 = x_sprintf("%s:%s", method, uri), h1[33], h2[33], h3[33];
                md5_hex(a1, h1); md5_hex(a2, h2);
                char *a3 = x_sprintf("%s:%s:%s", h1, r->nonce, h2);
                md5_hex(a3, h3);
                buf_printf(&b, "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"\r\n", r->user, r->realm, r->nonce, uri, h3);
                free(a1); free(a2); free(a3);
            } else {
                char *a = x_sprintf("%s:%s", r->user, r->pass), *e = b64_encode((uint8_t *)a, strlen(a));
                buf_printf(&b, "Authorization: Basic %s\r\n", e);
                free(a); free(e);
            }
        }
        if (extra) buf_puts(&b, extra);
        if (body) buf_printf(&b, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n", strlen(body));
        buf_puts(&b, "\r\n");
        if (body) buf_puts(&b, body);
        ok = conn_write(r->c, b.p, b.len);
        buf_free(&b);
        int k = 0, ch, fn;
        while (ok && (k = take(r, m, &ch, fr, &fn)) != 1) {
            if (k < 0 || (k == 0 && more(r) < 0)) ok = false; /* frames before the answer are dropped */
        }
        if (!ok) { snprintf(err, cap, "%s: %s", method, conn_timed_out(r->c) ? "no answer" : "connection lost"); break; }
        if (m->session[0]) x_strlcpy(r->session, m->session, sizeof r->session);
        if (m->timeout > 0) r->timeout = m->timeout;
        if (m->status == 401 && !attempt && r->user[0] && m->auth[0]) {
            r->have_auth = true;
            r->digest = !strncasecmp(m->auth, "digest", 6);
            auth_field(m->auth, "realm", r->realm, sizeof r->realm);
            auth_field(m->auth, "nonce", r->nonce, sizeof r->nonce);
            msg_free(m);
            continue;
        }
        if (m->status != 200) { snprintf(err, cap, "%s: status %d%s", method, m->status, m->status == 401 ? " (user name or password)" : m->status == 404 ? " (no such stream)" : ""); ok = false; msg_free(m); }
        break;
    }
    free(fr);
    return ok;
}

static bool open_client(rtsp *r, const char *url, bool verify, const volatile int *stop, char *err, size_t cap)
{
    url_t u;
    memset(r, 0, sizeof *r);
    r->timeout = 60;
    if (!url_parse(url, &u) || !u.host[0]) { snprintf(err, cap, "bad address"); return false; }
    bool tls = !strcmp(u.scheme, "rtsps");
    x_strlcpy(r->user, u.user, sizeof r->user);
    x_strlcpy(r->pass, u.pass, sizeof r->pass);
    bool v6 = strchr(u.host, ':') != NULL;
    char port[8] = "";
    if (u.port) snprintf(port, sizeof port, ":%d", u.port);
    snprintf(r->url, sizeof r->url, "%s://%s%s%s%s%s%s%s", u.scheme, v6 ? "[" : "", u.host, v6 ? "]" : "", port, u.path, u.query[0] ? "?" : "", u.query);
    r->c = conn_open(u.host, u.port ? u.port : tls ? 322 : 554, tls, verify, 10000, stop, err, cap);
    return r->c != NULL;
}

#define MAX_TR 4
typedef struct rcv rcv;
typedef struct {
    rcv *o;
    char control[1100];
    int pt, clock; bool is_ts;
    depay d;
    rtp_in *in;
    int ch; sock_t rtp, rtcp;
    int mux;
    /* time stamps to a common 90 kHz line */
    bool have; uint32_t last; int64_t t; int64_t off;
    bool have_sr; double sr_line;
    bool dts_have; int64_t dts_last, reorder;
} track;
struct rcv {
    const rtsp_cb *cb; track t[MAX_TR]; int n;
    esmux *m; int64_t arrival, t0; bool started, aligned;
};

static void on_ts_out(void *ctx, const uint8_t *p, int n) { rcv *o = ctx; o->cb->ts(o->cb->ctx, p, n * TS_SIZE, o->arrival); }

static int64_t line_time(track *t, uint32_t ts)
{
    if (!t->have) {
        t->have = true; t->last = ts; t->t = 0;
        if (!t->o->started) { t->o->started = true; t->o->t0 = t->o->arrival; }
        t->off = (t->o->arrival - t->o->t0) / 300 + 90000;
    }
    t->t += (int32_t)(ts - t->last);
    t->last = ts;
    return t->t * 90000 / t->clock + t->off;
}

static void on_au(void *ctx, uint32_t ts, bool key, const uint8_t *d, int n)
{
    track *t = ctx;
    int64_t p = line_time(t, ts);
    /* RTP carries presentation times only. The frames come in decoding order, so with
     * B pictures the time goes back; the decoding time follows a little behind. */
    int64_t dts = p;
    if (codec_is_video(t->d.codec)) {
        if (t->dts_have) {
            if (p < t->dts_last + 1) { int64_t need = t->dts_last + 1 - p; if (need > t->reorder && need < 90000) t->reorder = need; }
            dts = p - t->reorder;
            if (dts <= t->dts_last && t->dts_last - dts < 90000) dts = t->dts_last + 1;
            if (dts > p) dts = p;
        }
        t->dts_last = dts;
        t->dts_have = true;
    }
    esmux_write(t->o->m, t->mux, p, dts, key, d, n);
}

static void on_payload(void *ctx, const uint8_t *d, int n, uint32_t ts, bool marker, bool gap, int64_t arrival)
{
    track *t = ctx;
    t->o->arrival = arrival;
    if (t->is_ts) t->o->cb->ts(t->o->cb->ctx, d, n, arrival);
    else depay_push(&t->d, d, n, ts, marker, gap, on_au, t);
}

static bool parse_sdp(rcv *o, const rtsp *r, const char *sdp, char *err, size_t cap)
{
    char *s = x_strdup(sdp), *l = s, *nx, common[1100];
    track *t = NULL;
    x_strlcpy(common, r->base, sizeof common);
    for (; l && *l; l = nx) {
        nx = strchr(l, '\n');
        if (nx) *nx++ = 0;
        l = str_trim(l);
        int pt;
        if (!strncmp(l, "m=", 2)) {
            t = NULL;
            char kind[16];
            if (o->n < MAX_TR && sscanf(l, "m=%15s %*s %*s %d", kind, &pt) == 2 && (!strcmp(kind, "video") || !strcmp(kind, "audio") || !strcmp(kind, "application"))) {
                t = &o->t[o->n++];
                memset(t, 0, sizeof *t);
                t->o = o; t->pt = pt; t->clock = 90000; t->rtp = t->rtcp = SOCK_BAD;
                t->is_ts = pt == 33;
                if (pt == 14) t->d.codec = CODEC_MPA;
                x_strlcpy(t->control, common, sizeof t->control);
            }
        } else if (!strncmp(l, "a=control:", 10)) {
            const char *c = l + 10;
            char full[1100];
            if (!strcmp(c, "*")) continue;
            if (strstr(c, "://")) x_strlcpy(full, c, sizeof full);
            else snprintf(full, sizeof full, "%s%s%s", r->base, str_ends(r->base, "/") ? "" : "/", c);
            x_strlcpy(t ? t->control : common, full, sizeof full);
        } else if (t && !strncmp(l, "a=rtpmap:", 9)) {
            char enc[32];
            int clk;
            if (sscanf(l, "a=rtpmap:%d %31[^/]/%d", &pt, enc, &clk) != 3 || pt != t->pt || clk <= 0) continue;
            t->clock = clk;
            if (!strcasecmp(enc, "MP2T")) t->is_ts = true;
            else if (!strcasecmp(enc, "H264")) t->d.codec = CODEC_H264;
            else if (!strcasecmp(enc, "H265")) t->d.codec = CODEC_HEVC;
            else if (!strcasecmp(enc, "MPEG4-GENERIC")) t->d.codec = CODEC_AAC;
            else if (!strcasecmp(enc, "MPA")) t->d.codec = CODEC_MPA;
        } else if (t && !strncmp(l, "a=fmtp:", 7)) {
            uint8_t b[1024];
            buf_t ps = { 0 };
            static const uint8_t sc[4] = { 0, 0, 0, 1 };
            for (char *p = strchr(l, ' '); p && *p;) {
                while (*p == ' ' || *p == ';') p++;
                char *e = p + strcspn(p, ";");
                char *v = memchr(p, '=', (size_t)(e - p)), save = *e;
                *e = 0;
                if (v) {
                    *v++ = 0;
                    if (!strcasecmp(p, "config")) { int k = hex_decode(v, b, sizeof b); if (k > 0) aac_parse_asc(b, k, &t->d.aac); }
                    else if (!strcasecmp(p, "sizelength")) t->d.size_len = atoi(v);
                    else if (!strcasecmp(p, "indexlength")) t->d.index_len = atoi(v);
                    else if (!strcasecmp(p, "indexdeltalength")) t->d.index_delta = atoi(v);
                    else if (!strcasecmp(p, "sprop-parameter-sets") || !strncasecmp(p, "sprop-", 6)) {
                        while (*v) {
                            size_t n = strcspn(v, ",");
                            int k = b64_decode(v, n, b, sizeof b);
                            if (k > 1) { buf_put(&ps, sc, 4); buf_put(&ps, b, (size_t)k); }
                            v += n;
                            if (*v) v++;
                        }
                    }
                }
                *e = save;
                p = e;
            }
            if (ps.len) { t->d.ps.codec = t->d.codec; vparam_scan(&t->d.ps, ps.p, (int)ps.len); }
            buf_free(&ps);
        }
    }
    free(s);
    int k = 0;
    for (int i = 0; i < o->n; i++) { /* unknown formats are left out */
        t = &o->t[i];
        bool ok = t->is_ts || t->d.codec == CODEC_H264 || t->d.codec == CODEC_HEVC || t->d.codec == CODEC_MPA
               || (t->d.codec == CODEC_AAC && t->d.aac.rate && t->d.size_len > 0);
        if (!ok) { vparam_free(&t->d.ps); continue; }
        if (k != i) o->t[k] = *t;
        k++;
    }
    o->n = k;
    for (int i = 0; i < k; i++) if (o->t[i].is_ts) { track x = o->t[i]; o->t[0] = x; o->n = 1; break; }
    if (!k) snprintf(err, cap, "the stream has no format that can be used");
    return k > 0;
}

/* Sender reports tie the time stamps of the tracks together. */
static void on_rtcp(track *t, const uint8_t *d, int n)
{
    if (t->is_ts || n < 28 || d[1] != 200 || !t->have || t->o->aligned) return;
    double ntp = rd32(d + 8) + rd32(d + 12) / 4294967296.0;
    double line = (double)(t->t + (int32_t)(rd32(d + 16) - t->last)) * 90000.0 / t->clock + (double)t->off;
    t->sr_line = line - ntp * 90000.0;
    t->have_sr = true;
    rcv *o = t->o;
    for (int i = 0; i < o->n; i++) if (!o->t[i].have_sr) return;
    for (int i = 1; i < o->n; i++) {
        int64_t diff = (int64_t)(o->t[0].sr_line - o->t[i].sr_line);
        if (diff > -450000 && diff < 450000) o->t[i].off += diff;
    }
    o->aligned = true;
}

static bool udp_pair(track *t, const char *iface, int *port, char *err, size_t cap)
{
    uint16_t r;
    for (int i = 0; i < 50; i++) {
        plat_random(&r, 2);
        int p = 20000 + (r % 20000) * 2;
        t->rtp = udp_rx_open("", p, NULL, NULL, 4 << 20, err, cap);
        if (t->rtp == SOCK_BAD) continue;
        t->rtcp = udp_rx_open("", p + 1, NULL, NULL, 65536, err, cap);
        if (t->rtcp != SOCK_BAD) { *port = p; (void)iface; return true; }
        sock_close(t->rtp);
        t->rtp = SOCK_BAD;
    }
    return false;
}

bool rtsp_receive(const char *url, int transport, bool verify, int jitter, const char *iface, const rtsp_cb *cb,
                  rtp_stats *st, const volatile int *stop, char *err, size_t cap)
{
    rtsp *r = x_malloc(sizeof *r);
    rcv *o = x_calloc(1, sizeof *o);
    uint8_t *fr = x_malloc(65536);
    udp_batch *ub = NULL;
    msg m;
    bool ok = false, udp = transport == RTSP_UDP;
    char x[256];
    memset(&m, 0, sizeof m);
    o->cb = cb;
    if (!open_client(r, url, verify, stop, err, cap)) goto out;
    if (!call(r, "OPTIONS", r->url, NULL, NULL, &m, err, cap)) goto out;
    msg_free(&m);
    if (!call(r, "DESCRIBE", r->url, "Accept: application/sdp\r\n", NULL, &m, err, cap)) goto out;
    x_strlcpy(r->base, m.base[0] ? m.base : r->url, sizeof r->base);
    ok = m.body && parse_sdp(o, r, m.body, err, cap);
    if (!m.body) snprintf(err, cap, "DESCRIBE: no description");
    msg_free(&m);
    if (!ok) goto out;
    if (!o->t[0].is_ts) o->m = esmux_new("RTSP", on_ts_out, o);
    for (int i = 0; i < o->n; i++) {
        track *t = &o->t[i];
        t->d.rate = t->clock;
        t->in = rtp_in_new(jitter, on_payload, t);
        if (o->m) t->mux = esmux_add(o->m, t->d.codec, NULL);
        for (;;) {
            int port = 0;
            if (udp) {
                if (!udp_pair(t, iface, &port, err, cap)) { ok = false; break; }
                snprintf(x, sizeof x, "Transport: RTP/AVP;unicast;client_port=%d-%d\r\n", port, port + 1);
            } else snprintf(x, sizeof x, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n", i * 2, i * 2 + 1);
            ok = call(r, "SETUP", t->control, x, NULL, &m, err, cap);
            if (!ok && transport == RTSP_AUTO && !udp && i == 0) { udp = true; continue; }
            break;
        }
        if (!ok) goto out;
        t->ch = i * 2;
        const char *il = strstr(m.transport, "interleaved=");
        if (il) t->ch = atoi(il + 12);
        const char *sp = strstr(m.transport, "server_port=");
        if (udp && sp) { /* opens the way through a firewall */
            addr_t a;
            socklen_t al = sizeof a.a;
            if (!getpeername(conn_sock(r->c), (struct sockaddr *)&a.a, &al)) {
                a.len = (int)al;
                addr_set_port(&a, atoi(sp + 12));
                uint8_t e[12] = { 0x80 };
                sendto(t->rtp, (char *)e, 12, 0, (struct sockaddr *)&a.a, al);
            }
        }
        msg_free(&m);
    }
    ok = call(r, "PLAY", r->base, "Range: npt=0.000-\r\n", NULL, &m, err, cap);
    if (!ok) goto out;
    msg_free(&m);
    snprintf(x, sizeof x, "%s over %s", o->t[0].is_ts ? "transport stream" : "elementary streams", udp ? "UDP" : "TCP");
    cb->connected(cb->ctx, x);
    if (udp) ub = x_malloc(sizeof *ub);
    int64_t last = now_ms(), ka = last;
    ok = false;
    snprintf(err, cap, "stopped");
    while (!at_load(stop)) {
        int64_t now = now_ms();
        bool got = false;
        if (udp) for (int i = 0; i < o->n; i++) {
            track *t = &o->t[i];
            int k = udp_recv_batch(t->rtp, ub, i ? 0 : 10);
            for (int j = 0; j < k; j++) rtp_in_push(t->in, ub->d[j], ub->len[j], ub->t[j]);
            got = got || k > 0;
            k = udp_recv_batch(t->rtcp, ub, 0);
            for (int j = 0; j < k; j++) on_rtcp(t, ub->d[j], ub->len[j]);
        }
        int pr = conn_poll(r->c, udp ? 0 : 20);
        if (pr < 0 || (pr > 0 && more(r) < 0)) { snprintf(err, cap, "the server closed the connection"); break; }
        int k, ch, fn;
        while ((k = take(r, &m, &ch, fr, &fn)) > 0) {
            if (k == 1) { msg_free(&m); continue; }
            for (int i = 0; i < o->n; i++) {
                if (ch == o->t[i].ch) { rtp_in_push(o->t[i].in, fr, fn, now27()); got = true; }
                else if (ch == o->t[i].ch + 1) on_rtcp(&o->t[i], fr, fn);
            }
        }
        if (k < 0) { snprintf(err, cap, "protocol error"); break; }
        memset(st, 0, sizeof *st);
        for (int i = 0; i < o->n; i++) {
            rtp_in_poll(o->t[i].in, now27());
            const rtp_stats *s = rtp_in_stats(o->t[i].in);
            st->received += s->received; st->lost += s->lost; st->reordered += s->reordered; st->duplicate += s->duplicate;
        }
        if (got) last = now;
        else if (now - last > 10000) { snprintf(err, cap, udp ? "no data over UDP for 10 s; try TCP" : "no data for 10 s"); break; }
        if (now - ka > r->timeout * 400) { /* keeps the session; the answer is read above */
            char b[1500];
            int n = snprintf(b, sizeof b, "GET_PARAMETER %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\nUser-Agent: tsremux/1.0\r\n\r\n", r->base, ++r->cseq, r->session);
            if (!conn_write(r->c, b, (size_t)TSR_MIN(n, (int)sizeof b - 1))) { snprintf(err, cap, "connection lost"); break; }
            ka = now;
        }
    }
    if (at_load(stop)) { char e2[64]; conn_set_timeout(r->c, 200); if (call(r, "TEARDOWN", r->base, NULL, NULL, &m, e2, sizeof e2)) msg_free(&m); }
out:
    for (int i = 0; i < o->n; i++) { rtp_in_free(o->t[i].in); depay_free(&o->t[i].d); sock_close(o->t[i].rtp); sock_close(o->t[i].rtcp); }
    esmux_free(o->m);
    conn_close(r->c);
    free(r); free(o); free(fr); free(ub);
    return ok;
}

/* ------------------------------------------------------------ publishing */

struct rtsp_push { rtsp r; int64_t ka; };

rtsp_push *rtsp_push_open(const char *url, bool verify, const volatile int *stop, char *err, size_t cap)
{
    rtsp_push *p = x_calloc(1, sizeof *p);
    msg m;
    char x[128];
    static const char sdp[] = "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=tsremux\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\nm=video 0 RTP/AVP 33\r\na=rtpmap:33 MP2T/90000\r\na=control:trackID=0\r\n";
    if (!open_client(&p->r, url, verify, stop, err, cap)) { free(p); return NULL; }
    char *ctl = x_sprintf("%s/trackID=0", p->r.url);
    bool ok = call(&p->r, "OPTIONS", p->r.url, NULL, NULL, &m, err, cap);
    if (ok) { msg_free(&m); ok = call(&p->r, "ANNOUNCE", p->r.url, NULL, sdp, &m, err, cap); }
    if (ok) { msg_free(&m); snprintf(x, sizeof x, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=record\r\n"); ok = call(&p->r, "SETUP", ctl, x, NULL, &m, err, cap); }
    if (ok) { msg_free(&m); ok = call(&p->r, "RECORD", p->r.url, "Range: npt=0.000-\r\n", NULL, &m, err, cap); }
    if (ok) msg_free(&m);
    free(ctl);
    if (!ok) { conn_close(p->r.c); free(p); return NULL; }
    p->ka = now_ms();
    return p;
}

bool rtsp_push_send(rtsp_push *p, const uint8_t *rtp, int n)
{
    uint8_t f[UDP_MTU + 4] = { '$', 0 };
    if (n > UDP_MTU) return false;
    wr16(f + 2, (unsigned)n);
    memcpy(f + 4, rtp, (size_t)n);
    while (conn_poll(p->r.c, 0) == 1) { /* answers and reports are read and dropped */
        if (more(&p->r) < 0) return false;
        p->r.len = 0;
    }
    if (now_ms() - p->ka > p->r.timeout * 400) {
        char b[1500];
        int k = snprintf(b, sizeof b, "GET_PARAMETER %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n", p->r.url, ++p->r.cseq, p->r.session);
        if (!conn_write(p->r.c, b, (size_t)TSR_MIN(k, (int)sizeof b - 1))) return false;
        p->ka = now_ms();
    }
    return conn_write(p->r.c, f, (size_t)n + 4);
}

void rtsp_push_close(rtsp_push *p)
{
    if (!p) return;
    msg m;
    char e[64];
    conn_set_timeout(p->r.c, 300);
    if (call(&p->r, "TEARDOWN", p->r.url, NULL, NULL, &m, e, sizeof e)) msg_free(&m);
    conn_close(p->r.c);
    free(p);
}

/* ---------------------------------------------------------------- server */

struct rtsp_server { sock_t l; thr_t th; volatile int stop, active; rtsp_find find; void *ctx; };
typedef struct { rtsp_server *s; sock_t c; addr_t from; } peer;

static bool reply(rtsp *r, const msg *q, int status, const char *text, const char *extra, const char *body)
{
    buf_t b = { 0 };
    buf_printf(&b, "RTSP/1.0 %d %s\r\nCSeq: %d\r\nServer: tsremux\r\n", status, text, q->cseq);
    if (r->session[0]) buf_printf(&b, "Session: %s;timeout=60\r\n", r->session);
    if (extra) buf_puts(&b, extra);
    if (body) buf_printf(&b, "Content-Length: %zu\r\n", strlen(body));
    buf_puts(&b, "\r\n");
    if (body) buf_puts(&b, body);
    bool ok = conn_write(r->c, b.p, b.len);
    buf_free(&b);
    return ok;
}

static void stream_path(const char *uri, char *out, size_t cap)
{
    const char *p = strstr(uri, "://");
    p = p ? strchr(p + 3, '/') : uri;
    x_strlcpy(out, p ? p + 1 : "", cap);
    out[strcspn(out, "?")] = 0;
    char *t = strstr(out, "/trackID=");
    if (t) *t = 0;
    size_t n = strlen(out);
    while (n && out[n - 1] == '/') out[--n] = 0;
    url_decode(out);
}

static void session(void *arg)
{
    peer *k = arg;
    rtsp_server *s = k->s;
    rtsp *r = x_calloc(1, sizeof *r);
    r->c = conn_from(k->c, NULL, &s->stop);
    addr_t to = k->from;
    free(k);
    uint8_t *fr = x_malloc(65536), id[8];
    fan_sub *sub = NULL;
    bool playing = false, udp = false, end = false;
    int ch = 0;
    sock_t us = SOCK_BAD;
    char err[200], path[512], x[512];
    int64_t alive = now_ms();
    while (!end && !at_load(&s->stop)) {
        msg m;
        int c, fn, t;
        while (!end && (t = take(r, &m, &c, fr, &fn)) != 0) {
            alive = now_ms();
            if (t < 0) { end = true; break; }
            if (t == 2) continue; /* receiver reports */
            if (m.status) { msg_free(&m); continue; }
            stream_path(m.uri, path, sizeof path);
            if (!strcmp(m.method, "OPTIONS")) end = !reply(r, &m, 200, "OK", "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER\r\n", NULL);
            else if (!strcmp(m.method, "DESCRIBE")) {
                fan_sub *p = s->find(s->ctx, path);
                if (!p) end = !reply(r, &m, 404, "Not Found", NULL, NULL);
                else {
                    fan_unsubscribe(p);
                    char *sdp = x_sprintf("v=0\r\no=- %lld 1 IN IP4 0.0.0.0\r\ns=%s\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\na=control:*\r\n"
                                          "m=video 0 RTP/AVP 33\r\na=rtpmap:33 MP2T/90000\r\na=control:trackID=0\r\n", (long long)wall_ms(), path);
                    snprintf(x, sizeof x, "Content-Base: %.400s/\r\nContent-Type: application/sdp\r\n", m.uri);
                    end = !reply(r, &m, 200, "OK", x, sdp);
                    free(sdp);
                }
            } else if (!strcmp(m.method, "SETUP")) {
                if (!sub) sub = s->find(s->ctx, path);
                const char *cp = strstr(m.transport, "client_port="), *il = strstr(m.transport, "interleaved=");
                if (!sub) end = !reply(r, &m, 404, "Not Found", NULL, NULL);
                else if (strstr(m.transport, "RTP/AVP/TCP") || (!cp && !strstr(m.transport, "multicast"))) {
                    ch = il ? atoi(il + 12) & 255 : 0;
                    udp = false;
                    snprintf(x, sizeof x, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n", ch, ch + 1);
                } else if (cp && !strstr(m.transport, "multicast")) {
                    addr_set_port(&to, atoi(cp + 12));
                    sock_close(us);
                    us = udp_tx_open(&to, NULL, 64, 0, 0, false, err, sizeof err);
                    addr_t me;
                    socklen_t ml = sizeof me.a;
                    memset(&me, 0, sizeof me);
                    char z[1] = { 0 };
                    sendto(us, z, 0, 0, (struct sockaddr *)&to.a, (socklen_t)to.len);
                    getsockname(us, (struct sockaddr *)&me.a, &ml);
                    udp = true;
                    int sp = addr_port(&me);
                    snprintf(x, sizeof x, "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\n", atoi(cp + 12), atoi(cp + 12) + 1, sp, sp + 1);
                } else { end = !reply(r, &m, 461, "Unsupported Transport", NULL, NULL); msg_free(&m); continue; }
                if (sub) {
                    if (!r->session[0]) { plat_random(id, 8); hex_encode(id, 8, r->session); }
                    end = !reply(r, &m, 200, "OK", x, NULL);
                }
            } else if (!strcmp(m.method, "PLAY")) {
                if (!sub) end = !reply(r, &m, 455, "Method Not Valid in This State", NULL, NULL);
                else {
                    blk *b;
                    while ((b = fan_pop(sub, 0))) blk_unref(b);
                    end = !reply(r, &m, 200, "OK", "Range: npt=0.000-\r\n", NULL);
                    playing = true;
                }
            } else if (!strcmp(m.method, "PAUSE")) { playing = false; end = !reply(r, &m, 200, "OK", NULL, NULL); }
            else if (!strcmp(m.method, "GET_PARAMETER") || !strcmp(m.method, "SET_PARAMETER")) end = !reply(r, &m, 200, "OK", NULL, NULL);
            else if (!strcmp(m.method, "TEARDOWN")) { reply(r, &m, 200, "OK", NULL, NULL); end = true; }
            else end = !reply(r, &m, 501, "Not Implemented", NULL, NULL);
            msg_free(&m);
        }
        if (end) break;
        if (!playing) {
            if (sub) { blk *b; while ((b = fan_pop(sub, 0))) blk_unref(b); }
            int p = conn_poll(r->c, 50);
            if (p < 0 || (p > 0 && more(r) < 0)) break;
            if (now_ms() - alive > 60000) break;
            continue;
        }
        for (int i = 0; i < 256; i++) {
            blk *b = fan_pop(sub, i ? 0 : 10);
            if (!b) break;
            if (udp) sendto(us, (char *)b->d, b->len, 0, (struct sockaddr *)&to.a, (socklen_t)to.len);
            else {
                uint8_t h[4] = { '$', (uint8_t)ch };
                wr16(h + 2, (unsigned)b->len);
                memcpy(fr, h, 4);
                memcpy(fr + 4, b->d, (size_t)TSR_MIN(b->len, 65000));
                if (!conn_write(r->c, fr, (size_t)b->len + 4)) end = true;
            }
            blk_unref(b);
            if (end) break;
        }
        int p = conn_poll(r->c, 0);
        if (p < 0 || (p > 0 && more(r) < 0)) break;
        if (fan_closed(sub) || (udp && now_ms() - alive > 90000)) break;
    }
    fan_unsubscribe(sub);
    sock_close(us);
    conn_close(r->c);
    free(r); free(fr);
    at_add(&s->active, -1);
}

static void acceptor(void *arg)
{
    rtsp_server *s = arg;
    while (!at_load(&s->stop)) {
        if (sock_wait(s->l, false, 200) <= 0) continue;
        peer *k = x_calloc(1, sizeof *k);
        k->s = s;
        k->c = tcp_accept(s->l, &k->from);
        if (k->c == SOCK_BAD) { free(k); sleep_ms(10); continue; }
        if (at_add(&s->active, 1) > 512 || !thr_detached(session, k, "tsr-rtsp")) { at_add(&s->active, -1); sock_close(k->c); free(k); }
    }
}

rtsp_server *rtsp_server_new(const char *bind, int port, rtsp_find find, void *ctx, char *err, size_t cap)
{
    sock_t l = tcp_listen(bind, port, err, cap);
    if (l == SOCK_BAD) return NULL;
    sock_nonblock(l, true);
    rtsp_server *s = x_calloc(1, sizeof *s);
    s->l = l; s->find = find; s->ctx = ctx;
    if (!thr_start(&s->th, acceptor, s, "tsr-rtsp-srv", 0)) { sock_close(l); free(s); return NULL; }
    return s;
}
void rtsp_server_free(rtsp_server *s)
{
    if (!s) return;
    at_store(&s->stop, 1);
    thr_join(s->th);
    sock_close(s->l);
    while (at_load(&s->active) > 0) sleep_ms(10);
    free(s);
}
int rtsp_server_sessions(rtsp_server *s) { return s ? at_load(&s->active) : 0; }
