#include "core.h"
#include "../fmt/flv.h"
#include "../net/sock.h"
#include <stdlib.h>
#include <string.h>

/* Destinations of an output. */

void sink_state(sink *s, bool ok, const char *fmt, ...)
{
    char t[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    mtx_lock(&s->m);
    bool ch = s->ok != ok || strcmp(s->state, t);
    s->ok = ok;
    x_strlcpy(s->state, t, sizeof s->state);
    mtx_unlock(&s->m);
    if (ch) engine_event(s->e, ok ? LOG_INFO : LOG_WARN, s->owner, "%s: %s", s->c->url, t);
}

/* ------------------------------------------------- UDP and RTP datagrams */

#define GRAM_MAX (12 + 7 * 204)
typedef struct {
    bool rtp; int per, size;
    uint8_t part[GRAM_MAX]; int n; int64_t t0; /* the datagram being filled */
    uint16_t seq; uint32_t ssrc;
    void (*out)(void *ctx, const uint8_t *d, int n);
    void *ctx;
} grams;

static void grams_init(grams *g, const dest_cfg *c, bool rtp)
{
    memset(g, 0, sizeof *g);
    g->rtp = rtp; g->per = c->per_datagram; g->size = c->packet_size;
    plat_random(&g->seq, 2);
    plat_random(&g->ssrc, 4);
}
static void grams_flush(grams *g)
{
    if (!g->n) return;
    int h = g->rtp ? 12 : 0;
    if (h) rtp_put_header(g->part, 33, false, g->seq++, (uint32_t)(g->t0 / 300), g->ssrc);
    g->out(g->ctx, g->part, h + g->n * g->size);
    g->n = 0;
}
static void grams_put(grams *g, const uint8_t *p, int64_t t, bool rs)
{
    uint8_t *d = g->part + (g->rtp ? 12 : 0) + g->n * g->size;
    if (!g->n) g->t0 = t;
    memcpy(d, p, TS_SIZE);
    if (g->size == 204) { if (rs) rs204_parity(p, d + 188); else memset(d + 188, 0xFF, 16); }
    if (++g->n == g->per) grams_flush(g);
}

typedef struct { grams g; sock_t s; addr_t to; uint8_t buf[64][GRAM_MAX]; udp_msg m[64]; int n; sink *k; int64_t retry; } udp_sink;

static void udp_flush(udp_sink *u)
{
    if (!u->n) return;
    int sent = u->s == SOCK_BAD ? 0 : udp_send_batch(u->s, &u->to, u->m, u->n);
    int64_t b = 0;
    for (int i = 0; i < sent; i++) b += u->m[i].len;
    at_add64(&u->k->bytes, b);
    if (sent < u->n) {
        at_add64(&u->k->errors, u->n - sent);
        if (u->s != SOCK_BAD && u->k->ok) { char e[128]; sink_state(u->k, false, "sending: %s", sock_error(e, sizeof e)); }
    } else if (!u->k->ok) sink_state(u->k, true, "sending");
    u->n = 0;
}
static void udp_gram(void *ctx, const uint8_t *d, int n)
{
    udp_sink *u = ctx;
    memcpy(u->buf[u->n], d, (size_t)n);
    u->m[u->n].d = u->buf[u->n];
    u->m[u->n].len = n;
    if (++u->n == 64) udp_flush(u);
}
static void udp_open(udp_sink *u)
{
    char err[200] = "";
    dest_cfg *c = u->k->c;
    if (!addr_resolve(u->k->u.host, u->k->u.port, SOCK_DGRAM, &u->to)) snprintf(err, sizeof err, "cannot resolve \"%s\"", u->k->u.host);
    else u->s = udp_tx_open(&u->to, c->iface, c->ttl, c->dscp << 2, c->source_port, c->loop, err, sizeof err);
    if (u->s == SOCK_BAD) sink_state(u->k, false, "%s", err); else sink_state(u->k, true, "sending");
}
static void udp_packets(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    udp_sink *u = s->p;
    for (int i = 0; i < n; i++) grams_put(&u->g, d + (size_t)i * TS_SIZE, t[i], s->c->rs);
}
static void udp_tick(sink *s, int64_t now)
{
    udp_sink *u = s->p;
    if (u->g.n && now - u->g.t0 > MS27(20)) grams_flush(&u->g); /* a slow stream does not wait for 7 packets */
    udp_flush(u);
    if (u->s == SOCK_BAD && now > u->retry) { u->retry = now + 5 * CLK27; udp_open(u); }
}
static void udp_close(sink *s) { udp_sink *u = s->p; sock_close(u->s); free(u); }

/* --------------------------------------------- queue with a thread behind */

typedef struct { grams g; fan *f; fan_sub *sub; thr_t th; volatile int stop; sink *k; flv_out *flv; blk *hdr[2]; const char *problem; } net_sink;

static bool nap(net_sink *n, int ms) { while (ms > 0 && !at_load(&n->stop)) { int k = TSR_MIN(ms, 50); sleep_ms(k); ms -= k; } return !at_load(&n->stop); }

static void gram_to_fan(void *ctx, const uint8_t *d, int n) { net_sink *k = ctx; blk *b = blk_new(0, 0, d, n); b->key = true; at_add64(&k->k->bytes, n); fan_publish(k->f, b); }

static void rtsp_packets(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    net_sink *k = s->p;
    if (s->c->listen && !fan_viewers(k->f)) { k->g.n = 0; return; }
    for (int i = 0; i < n; i++) if (ts_pid(d + (size_t)i * TS_SIZE) != PID_NULL || s->c->packet_size == 188) grams_put(&k->g, d + (size_t)i * TS_SIZE, t[i], s->c->rs);
}
static void rtsp_tick(sink *s, int64_t now) { net_sink *k = s->p; if (k->g.n && now - k->g.t0 > MS27(20)) grams_flush(&k->g); }

static void drain(net_sink *k) { blk *b; while ((b = fan_pop(k->sub, 0))) blk_unref(b); }

static void rtsp_main(void *arg)
{
    net_sink *k = arg;
    int wait = 500;
    char err[200];
    while (!at_load(&k->stop)) {
        rtsp_push *p = rtsp_push_open(k->k->c->url, k->k->c->verify, &k->stop, err, sizeof err);
        if (!p) {
            if (at_load(&k->stop)) break;
            sink_state(k->k, false, "%s", err);
            nap(k, wait = TSR_MIN(wait * 2, 10000));
            continue;
        }
        sink_state(k->k, true, "publishing");
        wait = 500;
        drain(k);
        bool ok = true;
        while (ok && !at_load(&k->stop)) { blk *b = fan_pop(k->sub, 100); if (b) { ok = rtsp_push_send(p, b->d, b->len); blk_unref(b); } }
        rtsp_push_close(p);
        if (!ok) { at_add64(&k->k->errors, 1); sink_state(k->k, false, "connection lost"); nap(k, 1000); }
    }
}

static void flv_tag(void *ctx, int type, uint32_t ts, bool hdr, bool key, const uint8_t *d, int n)
{
    net_sink *k = ctx;
    blk *b = blk_new(type, ts, d, n);
    b->header = hdr;
    /* viewers start at a key frame of the video; without video anywhere */
    b->key = type == FLV_VIDEO ? key : k->hdr[0] == NULL;
    if (hdr) { /* kept for viewers that come later */
        int i = type == FLV_VIDEO ? 0 : 1, c = 0;
        blk *h[2];
        blk_unref(k->hdr[i]);
        k->hdr[i] = blk_new(type, 0, d, n);
        k->hdr[i]->header = true;
        for (int j = 0; j < 2; j++) if (k->hdr[j]) { at_add(&k->hdr[j]->refs, 1); h[c++] = k->hdr[j]; }
        fan_set_headers(k->f, h, c);
    }
    at_add64(&k->k->bytes, n);
    fan_publish(k->f, b);
}

static void rtmp_packets(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    net_sink *k = s->p;
    (void)t;
    for (int i = 0; i < n; i++) flv_out_ts(k->flv, d + (size_t)i * TS_SIZE);
    const char *p = flv_out_problem(k->flv);
    if (p && (!k->problem || strcmp(p, k->problem))) engine_event(s->e, LOG_WARN, s->owner, "%s: %s", s->c->url, p);
    k->problem = p;
}

static void rtmp_main(void *arg)
{
    net_sink *k = arg;
    int wait = 500;
    char err[200];
    while (!at_load(&k->stop)) {
        rtmp *r = rtmp_open(k->k->c->url, true, k->k->c->verify, &k->stop, err, sizeof err);
        if (!r) {
            if (at_load(&k->stop)) break;
            sink_state(k->k, false, "%s", err);
            nap(k, wait = TSR_MIN(wait * 2, 10000));
            continue;
        }
        sink_state(k->k, true, "publishing");
        wait = 500;
        fan_unsubscribe(k->sub); /* anew: first the headers, then from a key frame on */
        k->sub = fan_subscribe(k->f, true);
        bool ok = true, first = true;
        uint32_t base = 0;
        while (ok && !at_load(&k->stop)) {
            blk *b = fan_pop(k->sub, 100);
            if (!b) continue;
            if (first && !b->header) { first = false; base = b->ts; }
            ok = rtmp_send(r, b->type, first || b->ts < base ? 0 : b->ts - base, b->d, b->len);
            blk_unref(b);
        }
        rtmp_close(r);
        if (!ok) { at_add64(&k->k->errors, 1); sink_state(k->k, false, "connection lost"); nap(k, 1000); }
    }
}

static void ts_to_fan(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    net_sink *k = s->p;
    (void)t;
    blk *b = blk_new(0, 0, d, n * TS_SIZE);
    b->key = true;
    fan_publish(k->f, b);
}

static void file_main(void *arg)
{
    net_sink *k = arg;
    const char *path = k->k->u.path;
#ifdef _WIN32
    if (path[0] == '/' && path[1] && path[2] == ':') path++;
#endif
    FILE *f = NULL;
    uint8_t rs[204];
    while (!at_load(&k->stop)) {
        if (!f && !(f = f_open(path, "ab"))) { sink_state(k->k, false, "cannot write %s", path); nap(k, 5000); drain(k); continue; }
        if (!k->k->ok) sink_state(k->k, true, "recording");
        blk *b = fan_pop(k->sub, 100);
        if (!b) { fflush(f); continue; }
        size_t want = 0, got = 0;
        if (k->k->c->packet_size == 204) for (int i = 0; i < b->len; i += TS_SIZE) {
            memcpy(rs, b->d + i, TS_SIZE);
            if (k->k->c->rs) rs204_parity(b->d + i, rs + 188); else memset(rs + 188, 0xFF, 16);
            want += 204; got += fwrite(rs, 1, 204, f);
        } else { want = (size_t)b->len; got = fwrite(b->d, 1, want, f); }
        at_add64(&k->k->bytes, (int64_t)got);
        blk_unref(b);
        if (got != want) { at_add64(&k->k->errors, 1); sink_state(k->k, false, "writing to %s failed", path); fclose(f); f = NULL; nap(k, 5000); }
    }
    if (f) fclose(f);
}

static void net_close(sink *s)
{
    net_sink *k = s->p;
    at_store(&k->stop, 1);
    if (k->sub) { thr_join(k->th); fan_unsubscribe(k->sub); }
    engine_fan_del(s->e, k->f);
    fan_close(k->f);
    flv_out_free(k->flv);
    blk_unref(k->hdr[0]);
    blk_unref(k->hdr[1]);
    free(k);
}
static void net_status(sink *s, json *o) { net_sink *k = s->p; if (s->c->listen) j_seti(o, "viewers", fan_viewers(k->f)); }

/* ----------------------------------------------------------------- common */

sink *sink_new(engine *e, const char *owner, dest_cfg *c)
{
    sink *s = x_calloc(1, sizeof *s);
    s->e = e; s->owner = owner; s->c = c;
    s->type = dest_type(c);
    mtx_init(&s->m);
    x_strlcpy(s->state, "starting", sizeof s->state);
    url_parse(c->url, &s->u);
    switch (s->type) {
    case DT_UDP: case DT_RTP: {
        udp_sink *u = x_calloc(1, sizeof *u);
        s->p = u;
        u->k = s; u->s = SOCK_BAD;
        grams_init(&u->g, c, s->type == DT_RTP);
        u->g.out = udp_gram; u->g.ctx = u;
        s->packets = udp_packets; s->tick = udp_tick; s->close = udp_close;
        udp_open(u);
        break;
    }
    case DT_RTSP: case DT_RTMP: case DT_FILE: {
        net_sink *k = x_calloc(1, sizeof *k);
        s->p = k;
        k->k = s;
        k->f = fan_new(s->type == DT_FILE ? 64u << 20 : 16u << 20);
        s->close = net_close; s->status = net_status;
        void (*fn)(void *) = NULL;
        if (s->type == DT_RTSP) { grams_init(&k->g, c, true); k->g.out = gram_to_fan; k->g.ctx = k; s->packets = rtsp_packets; s->tick = rtsp_tick; fn = rtsp_main; }
        else if (s->type == DT_RTMP) { k->flv = flv_out_new(c->program, flv_tag, k); s->packets = rtmp_packets; fn = rtmp_main; }
        else { s->packets = ts_to_fan; fn = file_main; }
        if (c->listen && s->type != DT_FILE) {
            if (engine_fan_add(e, s->type, s->u.path + 1, k->f)) sink_state(s, true, "serving on port %d", s->type == DT_RTSP ? e->sys.rtsp_port : e->sys.rtmp_port);
            else sink_state(s, false, "the path is in use by another destination");
        } else { k->sub = fan_subscribe(k->f, false); thr_start(&k->th, fn, k, "tsr-sink", 0); }
        break;
    }
    case DT_HLS: sink_hls_init(s); break;
    case DT_DASH: sink_dash_init(s); break;
    default: sink_state(s, false, "unknown kind of address"); break;
    }
    return s;
}

void sink_free(sink *s) { if (!s) return; if (s->close) s->close(s); mtx_free(&s->m); free(s); }
