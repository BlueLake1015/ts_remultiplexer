#include "core.h"
#include "../fmt/flv.h"
#include "../net/sock.h"
#include <stdlib.h>
#include <string.h>

/* One source of an input: receives, finds the packets, times and measures them,
 * descrambles them and hands them to the input. */

void source_state(source *s, int st, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    mtx_lock(&s->m);
    bool ch = s->state != st || (st == SRC_ERROR && strcmp(s->info, t));
    s->state = st;
    x_strlcpy(s->info, t, sizeof s->info);
    if (st == SRC_RUNNING && ch) s->connects++;
    mtx_unlock(&s->m);
    if (ch && st == SRC_ERROR && !at_load(&s->stop)) engine_event(s->e, LOG_WARN, s->in->cfg.id, "source %d: %s", s->idx + 1, t);
    else if (ch && st == SRC_RUNNING) engine_event(s->e, LOG_INFO, s->in->cfg.id, "source %d: %s", s->idx + 1, t[0] ? t : "receiving");
}

bool source_sleep(source *s, int ms)
{
    while (ms > 0 && !at_load(&s->stop)) { int k = TSR_MIN(ms, 50); sleep_ms(k); ms -= k; }
    return !at_load(&s->stop);
}

/* ------------------------------------------------------ from the timeline */

static void drop_keys(source *s)
{
    for (int i = 0; i < s->in->cfg.ndes; i++) { if (s->key_e) scr_key_unref(s->key_e[i]); if (s->key_o) scr_key_unref(s->key_o[i]); }
    free(s->key_e); free(s->key_o);
    s->key_e = s->key_o = NULL;
    s->has_keys = false;
}

static void make_keys(source *s)
{
    int n = s->in->cfg.ndes;
    if (!n) return;
    s->key_e = x_calloc((size_t)n, sizeof *s->key_e);
    s->key_o = x_calloc((size_t)n, sizeof *s->key_o);
    for (int i = 0; i < n; i++) {
        descr_cfg *d = &s->in->cfg.des[i];
        char err[256];
        if (d->mode == KM_NONE) continue;
        s->key_e[i] = key_from_cfg(s->e, d->mode, d->even, d->id, d->iv, d->residue, err, sizeof err);
        if (!s->key_e[i]) { engine_event(s->e, LOG_ERROR, s->in->cfg.id, "descrambling: %s", err); continue; }
        s->key_o[i] = d->odd[0] ? key_from_cfg(s->e, d->mode, d->odd, d->id, d->iv, d->residue, err, sizeof err) : scr_key_ref(s->key_e[i]);
        s->has_keys = true;
    }
    s->key_gen = -1;
}

static void map_keys(source *s)
{
    ts_info *i = probe_info(s->pr);
    if (i->gen != s->key_gen) {
        s->key_gen = i->gen;
        memset(s->pid_key, 0, sizeof s->pid_key);
        for (int k = 0; k < s->in->cfg.ndes && k < 255; k++) {
            if (!s->key_e[k]) continue;
            for (int g = 0; g < i->nprogs; g++) {
                if (s->in->cfg.des[k].program && s->in->cfg.des[k].program != i->progs[g].sid) continue;
                for (int j = 0; j < i->progs[g].nes; j++) s->pid_key[i->progs[g].es[j].pid] = (uint8_t)(k + 1);
            }
        }
    }
    ts_info_unref(i);
}

static void on_packets(void *ctx, tpkt *p, int n)
{
    source *s = ctx;
    input *in = s->in;
    mtx_lock(&s->m);
    for (int i = 0; i < n; i++) probe_packet(s->pr, p[i].d, p[i].t);
    int64_t now = now27();
    at_store64(&s->last_pkt, now);
    if (!s->ok_since) s->ok_since = now;
    s->line_t = p[n - 1].t;
    s->jitter_ms = timeline_jitter_ms(s->tl);
    s->drift_ppm = timeline_drift_ppm(s->tl);
    if (s->has_keys) map_keys(s);
    mtx_unlock(&s->m);
    if (s->has_keys) {
        scr_job j[256];
        int nj = 0;
        for (int i = 0; i < n; i++) {
            int k = s->pid_key[ts_pid(p[i].d)], c = ts_scr(p[i].d);
            if (k && c >= 2) j[nj++] = (scr_job){ p[i].d, c == 3 ? s->key_o[k - 1] : s->key_e[k - 1], c == 3 };
            if (nj == ARRAY_LEN(j)) { scr_decrypt(j, nj); nj = 0; }
        }
        if (nj) scr_decrypt(j, nj);
    }
    mtx_lock(&in->m);
    if (at_load(&in->active) == s->idx) {
        ring *r = in->r;
        int64_t w = r->wr;
        for (int i = 0; i < n; i++) {
            slot *o = &r->s[w & r->mask];
            o->t = p[i].t; o->pcr_t = p[i].pcr_t; o->flags = p[i].flags;
            if (s->disc) { o->flags |= SF_DISC; s->disc = false; }
            memcpy(o->d, p[i].d, TS_SIZE);
            at_store64(&r->wr, ++w);
        }
    }
    mtx_unlock(&in->m);
}

/* ---------------------------------------------------------------- framing */

static void framed(source *s, const uint8_t *p, int64_t a) { timeline_push(s->tl, p, a); }

/* Finds packets of 188 or 204 bytes in a run of bytes. */
static void frame(source *s, const uint8_t *d, int n, int64_t a)
{
    /* the usual case: a datagram with whole packets */
    if (!s->npart && n && d[0] == 0x47) {
        int z = n % 188 == 0 && (n == 188 || d[188] == 0x47) ? 188 : n % 204 == 0 && (n == 204 || d[204] == 0x47) ? 204 : 0;
        if (z) {
            bool ok = true;
            for (int o = 0; o < n && ok; o += z) ok = d[o] == 0x47;
            if (ok) {
                at_store(&s->pkt_size, z);
                if (!s->sync) { s->sync = true; mtx_lock(&s->m); probe_sync(s->pr, false, 0, 0); mtx_unlock(&s->m); }
                s->bad = 0;
                for (int o = 0; o < n; o += z) framed(s, d + o, a);
                return;
            }
        }
    }
    static const int sz[2] = { 188, 204 };
    int skipped = 0;
    while (n > 0) {
        int k = TSR_MIN(n, (int)sizeof s->part - s->npart);
        memcpy(s->part + s->npart, d, (size_t)k);
        s->npart += k; d += k; n -= k;
        int o = 0;
        for (;;) {
            int left = s->npart - o;
            if (s->sync) {
                if (left < s->pkt_size) break;
                if (s->part[o] == 0x47) { framed(s, s->part + o, a); o += s->pkt_size; s->bad = 0; continue; }
                /* a wrong sync byte: tolerated twice in a row */
                skipped++;
                if (++s->bad < 3) { o += s->pkt_size; continue; }
                s->sync = false;
                mtx_lock(&s->m);
                probe_sync(s->pr, true, 0, a);
                mtx_unlock(&s->m);
            }
            if (left < 205) break;
            int z = 0;
            for (int i = 0; i < 2; i++) if (s->part[o] == 0x47 && s->part[o + sz[i]] == 0x47) { z = sz[i]; break; }
            if (z) { s->sync = true; s->bad = 0; at_store(&s->pkt_size, z); mtx_lock(&s->m); probe_sync(s->pr, false, 0, a); mtx_unlock(&s->m); }
            else { o++; skipped++; }
        }
        memmove(s->part, s->part + o, (size_t)(s->npart - o));
        s->npart -= o;
    }
    if (skipped) { mtx_lock(&s->m); probe_sync(s->pr, !s->sync, skipped, a); mtx_unlock(&s->m); }
}

void source_bytes(source *s, const uint8_t *d, int n, int64_t a)
{
    at_add64(&s->bytes, n);
    frame(s, d, n, a);
}

/* ----------------------------------------------- paced sources: the queue */

typedef struct qb { struct qb *next; int64_t arrival; size_t n; bool disc; uint8_t d[]; } qb;
struct pq { mutex_t m; cond_t cv; qb *head, *tail; size_t bytes; thr_t th; };
#define QUEUE_MAX (96u << 20)

static void feeder(void *arg)
{
    source *s = arg;
    struct pq *q = s->q;
    while (!at_load(&s->stop)) {
        mtx_lock(&q->m);
        if (!q->head) cnd_wait_ms(&q->cv, &q->m, 100);
        qb *b = q->head;
        if (b) { q->head = b->next; if (!q->head) q->tail = NULL; q->bytes -= b->n; }
        mtx_unlock(&q->m);
        if (!b) continue;
        if (b->disc) { s->npart = 0; timeline_restart(s->tl); }
        for (size_t o = 0; o < b->n && !at_load(&s->stop); ) {
            int k = (int)TSR_MIN(b->n - o, (size_t)(188 * 32));
            frame(s, b->d + o, k, b->arrival);
            o += (size_t)k;
            for (;;) { /* not more than 150 ms ahead of the time */
                int64_t ahead = timeline_last(s->tl) - now27();
                if (ahead < MS27(150) || ahead > MS27(60000) || at_load(&s->stop)) break;
                sleep_ms((int)TSR_MIN((ahead - MS27(150)) / 27000 + 1, 50));
            }
        }
        free(b);
    }
}

static void enqueue(source *s, const uint8_t *d, size_t n, bool disc)
{
    struct pq *q = s->q;
    qb *b = x_malloc(sizeof *b + n);
    b->next = NULL; b->arrival = now27(); b->n = n; b->disc = disc;
    if (n) memcpy(b->d, d, n);
    mtx_lock(&q->m);
    while (q->bytes > QUEUE_MAX && !at_load(&s->stop)) { mtx_unlock(&q->m); sleep_ms(20); mtx_lock(&q->m); }
    if (q->tail) q->tail->next = b; else q->head = b;
    q->tail = b;
    q->bytes += n;
    cnd_signal(&q->cv);
    mtx_unlock(&q->m);
}
void source_queue(source *s, const uint8_t *d, size_t n) { at_add64(&s->bytes, (int64_t)n); enqueue(s, d, n, false); }
void source_queue_disc(source *s) { enqueue(s, NULL, 0, true); }
size_t source_backlog(source *s) { mtx_lock(&s->q->m); size_t n = s->q->bytes; mtx_unlock(&s->q->m); return n; }

/* ------------------------------------------------------------- UDP and RTP */

static void rtp_payload(void *ctx, const uint8_t *d, int n, uint32_t ts, bool m, bool gap, int64_t a) { (void)ts; (void)m; (void)gap; source_bytes(ctx, d, n, a); }

static void run_udp(source *s)
{
    url_t u;
    char err[200], src[256] = "";
    url_parse(s->cfg->url, &u);
    if (u.user[0]) x_strlcpy(src, u.user, sizeof src); /* udp://source@group:port */
    sock_t k = udp_rx_open(u.host, u.port, s->cfg->iface, src, 8 << 20, err, sizeof err);
    if (k == SOCK_BAD) { source_state(s, SRC_ERROR, "%s", err); return; }
    source_state(s, SRC_CONNECTING, "waiting for data");
    rtp_in *r = rtp_in_new(s->cfg->jitter_ms, rtp_payload, s);
    udp_batch *b = x_malloc(sizeof *b);
    int kind = s->type == ST_RTP ? 1 : -1; /* -1: look at the data */
    int64_t last = now_ms();
    bool run = false;
    while (!at_load(&s->stop)) {
        int n = udp_recv_batch(k, b, 100);
        if (n < 0) { source_state(s, SRC_ERROR, "receiving: %s", sock_error(err, sizeof err)); break; }
        for (int i = 0; i < n; i++) {
            const uint8_t *d = b->d[i];
            int l = b->len[i], o, pl, pt;
            if (kind < 0 && l >= 12) kind = d[0] != 0x47 && rtp_header(d, l, &o, &pl, &pt) && pl > 0 && d[o] == 0x47 ? 1 : 0;
            if (kind == 1) rtp_in_push(r, d, l, b->t[i]);
            else source_bytes(s, d, l, b->t[i]);
        }
        rtp_in_poll(r, now27());
        timeline_poll(s->tl, now27());
        if (n > 0) {
            last = now_ms();
            if (!run) { run = true; source_state(s, SRC_RUNNING, kind == 1 ? "receiving RTP" : "receiving UDP"); }
            mtx_lock(&s->m);
            s->rtp = *rtp_in_stats(r);
            mtx_unlock(&s->m);
            if (n < 8) sleep_ms(1); /* gathers datagrams: fewer wake-ups; the kernel keeps their times */
        } else if (run && now_ms() - last > 2000) { run = false; kind = s->type == ST_RTP ? 1 : -1; source_state(s, SRC_ERROR, "no data"); }
    }
    free(b);
    rtp_in_free(r);
    sock_close(k);
}

/* ------------------------------------------------- connections of all kinds */

typedef struct { source *s; rtp_stats st; } rtsp_ctx;
static void rtsp_data(void *ctx, const uint8_t *d, int n, int64_t a)
{
    rtsp_ctx *x = ctx;
    (void)a;
    mtx_lock(&x->s->m);
    x->s->rtp = x->st;
    mtx_unlock(&x->s->m);
    source_queue(x->s, d, (size_t)n);
}
static void rtsp_up(void *ctx, const char *what) { source_state(((rtsp_ctx *)ctx)->s, SRC_RUNNING, "receiving RTSP, %s", what); }

static void run_rtsp(source *s)
{
    char err[256] = "";
    rtsp_ctx x;
    memset(&x, 0, sizeof x);
    x.s = s;
    rtsp_cb cb = { &x, rtsp_data, rtsp_up };
    source_state(s, SRC_CONNECTING, "connecting");
    source_queue_disc(s);
    rtsp_receive(s->cfg->url, s->cfg->transport, s->cfg->verify, s->cfg->jitter_ms, s->cfg->iface, &cb, &x.st, &s->stop, err, sizeof err);
    source_state(s, SRC_ERROR, "RTSP: %s", err);
}

static void ts_pkts_queue(void *ctx, const uint8_t *d, int n) { source_queue(ctx, d, (size_t)n * TS_SIZE); }

static void run_rtmp(source *s)
{
    char err[256] = "";
    if (s->cfg->listen) { /* the server hands publishers over */
        source_state(s, SRC_CONNECTING, "waiting for a publisher on port %d", s->e->sys.rtmp_port);
        while (source_sleep(s, 200)) {}
        return;
    }
    source_state(s, SRC_CONNECTING, "connecting");
    rtmp *r = rtmp_open(s->cfg->url, false, s->cfg->verify, &s->stop, err, sizeof err);
    if (!r) { source_state(s, SRC_ERROR, "RTMP: %s", err); return; }
    source_queue_disc(s);
    flv_in *f = flv_in_new(s->in->cfg.name, ts_pkts_queue, s);
    source_state(s, SRC_RUNNING, "receiving RTMP");
    uint32_t ts;
    const uint8_t *d;
    int n, t;
    while (!at_load(&s->stop) && (t = rtmp_recv(r, &ts, &d, &n, err, sizeof err))) flv_in_tag(f, t, ts, d, n);
    flv_in_free(f);
    rtmp_close(r);
    source_state(s, SRC_ERROR, "RTMP: %s", err);
}

typedef struct { source *s; flv_in *f; } ingest;
void *source_rtmp_attach(source *s, const char *peer)
{
    mtx_lock(&s->ing_m);
    if (s->ingesting || !s->q || at_load(&s->stop)) { mtx_unlock(&s->ing_m); return NULL; }
    s->ingesting = true;
    ingest *g = x_calloc(1, sizeof *g);
    g->s = s;
    at_add(&s->in->refs, 1); /* the input stays in memory as long as the connection */
    source_queue_disc(s);
    g->f = flv_in_new(s->in->cfg.name, ts_pkts_queue, s);
    mtx_unlock(&s->ing_m);
    source_state(s, SRC_RUNNING, "receiving RTMP from %s", peer);
    return g;
}
bool source_rtmp_tag(void *h, int type, uint32_t ts, const uint8_t *d, int n)
{
    ingest *g = h;
    source *s = g->s;
    mtx_lock(&s->ing_m);
    bool ok = s->q && !at_load(&s->stop);
    if (ok) flv_in_tag(g->f, type, ts, d, n);
    mtx_unlock(&s->ing_m);
    return ok;
}
void source_rtmp_detach(void *h)
{
    ingest *g = h;
    input *in = g->s->in;
    mtx_lock(&g->s->ing_m);
    g->s->ingesting = false;
    mtx_unlock(&g->s->ing_m);
    if (!at_load(&g->s->stop)) source_state(g->s, SRC_ERROR, "the publisher has left");
    flv_in_free(g->f);
    free(g);
    input_unref(in);
}

static bool http_data(void *ctx, const uint8_t *d, int n)
{
    source *s = ctx;
    if (s->state != SRC_RUNNING) source_state(s, SRC_RUNNING, "receiving HTTP");
    source_queue(s, d, (size_t)n);
    return !at_load(&s->stop);
}

static void run_http(source *s)
{
    char err[256] = "";
    http_opts o;
    memset(&o, 0, sizeof o);
    x_strlcpy(o.user_agent, s->cfg->user_agent, sizeof o.user_agent);
    x_strlcpy(o.headers, s->cfg->headers, sizeof o.headers);
    o.verify = s->cfg->verify;
    source_state(s, SRC_CONNECTING, "connecting");
    source_queue_disc(s);
    http_client *h = http_new(&o, &s->stop);
    int r = http_stream(h, s->cfg->url, http_data, s, err, sizeof err);
    http_free(h);
    source_state(s, SRC_ERROR, "HTTP: %s", r >= 200 && r < 300 ? "the server ended the stream" : err);
}

static void run_file(source *s)
{
    url_t u;
    url_parse(s->cfg->url, &u);
    const char *path = u.path;
#ifdef _WIN32
    if (path[0] == '/' && path[1] && path[2] == ':') path++; /* file:///C:/... */
#endif
    FILE *f = f_open(path, "rb");
    if (!f) { source_state(s, SRC_ERROR, "cannot open %s", path); return; }
    uint8_t *b = x_malloc(188 * 512);
    source_state(s, SRC_RUNNING, "playing in a loop");
    size_t total = 0;
    while (!at_load(&s->stop)) {
        size_t n = fread(b, 1, 188 * 512, f);
        if (!n) {
            if (!total) { source_state(s, SRC_ERROR, "the file is empty"); break; }
            rewind(f);
            total = 0;
            continue;
        }
        total += n;
        source_queue(s, b, n);
        while (source_backlog(s) > 2u << 20 && source_sleep(s, 20)) {}
    }
    free(b);
    fclose(f);
}

/* ------------------------------------------------------------- life cycle */

static void source_main(void *arg)
{
    source *s = arg;
    int wait = 500;
    while (!at_load(&s->stop)) {
        int64_t t = now_ms();
        switch (s->type) {
        case ST_UDP: case ST_RTP: run_udp(s); break;
        case ST_RTSP: run_rtsp(s); break;
        case ST_RTMP: run_rtmp(s); break;
        case ST_HTTP: run_http(s); break;
        case ST_FILE: run_file(s); break;
        case ST_HLS: src_hls(s); break;
        case ST_DASH: src_dash(s); break;
        default: source_state(s, SRC_ERROR, "unknown kind of address"); break;
        }
        wait = now_ms() - t > 10000 ? 500 : TSR_MIN(wait * 2, 10000);
        source_sleep(s, wait);
    }
}

static void on_section(void *ctx, int pid, const uint8_t *d, int n)
{
    source *s = ctx;
    if (pid == PID_EIT && at_load(&s->in->active) == s->idx) epg_section(s->e->g, s->in->cfg.id, d, n);
}

static void on_alarm(void *ctx, int ind, bool raised, const char *detail)
{
    source *s = ctx;
    if (tr_defs[ind].prio > 2) return; /* the third priority is shown, not reported */
    engine_event(s->e, raised ? (tr_defs[ind].prio == 1 ? LOG_ERROR : LOG_WARN) : LOG_INFO, s->in->cfg.id, "source %d: %s %s%s%s", s->idx + 1, tr_defs[ind].name, raised ? "raised" : "cleared", *detail ? ": " : "", detail);
}

static void on_tables(void *ctx) { source *s = ctx; if (at_load(&s->in->active) == s->idx) at_add64(&s->in->gen, 1); }

void source_start(source *s)
{
    if (s->started) return;
    probe_cb cb = { s, on_section, on_alarm, on_tables };
    s->stop = 0;
    s->type = source_type(s->cfg);
    s->paced = s->type != ST_UDP && s->type != ST_RTP;
    s->pkt_size = 188; s->npart = 0; s->sync = false; s->disc = true;
    at_store64(&s->last_pkt, 0); s->ok_since = 0;
    if (!s->pr) s->pr = probe_new(&cb); else probe_reset(s->pr);
    s->tl = timeline_new(s->paced, on_packets, s);
    make_keys(s);
    if (s->paced) {
        s->q = x_calloc(1, sizeof *s->q);
        mtx_init(&s->q->m);
        cnd_init(&s->q->cv);
        thr_start(&s->q->th, feeder, s, "tsr-feed", 0);
    }
    s->started = thr_start(&s->th, source_main, s, "tsr-src", 0);
}

void source_stop(source *s)
{
    if (!s->started) return;
    at_store(&s->stop, 1);
    thr_join(s->th);
    if (s->q) {
        thr_join(s->q->th);
        mtx_lock(&s->ing_m);
        for (qb *b = s->q->head; b;) { qb *n = b->next; free(b); b = n; }
        mtx_free(&s->q->m);
        cnd_free(&s->q->cv);
        free(s->q);
        s->q = NULL;
        mtx_unlock(&s->ing_m);
    }
    drop_keys(s);
    s->started = false;
    mtx_lock(&s->m);
    timeline_free(s->tl);
    s->tl = NULL;
    s->state = SRC_IDLE;
    s->info[0] = 0;
    at_store64(&s->last_pkt, 0);
    mtx_unlock(&s->m);
}
