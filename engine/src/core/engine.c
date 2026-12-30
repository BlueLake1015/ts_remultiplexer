#include "core.h"
#include "../../include/tsremux/tsremux.h"
#include "../crypto/csa2.h"
#include <stdlib.h>
#include <string.h>

/* The engine: lists of channels, threads, servers, stored configuration. */

#define VERSION "1.0.0"
const char *tsr_version(void) { return VERSION; }

/* ---------------------------------------------------------------- events */

static void add_event(engine *e, int level, const char *src, const char *text)
{
    mtx_lock(&e->ev_m);
    struct ev *v = &e->ev[e->ev_seq % EV_MAX];
    v->seq = ++e->ev_seq;
    v->time = wall_ms();
    v->level = level;
    x_strlcpy(v->src, src, sizeof v->src);
    x_strlcpy(v->text, text, sizeof v->text);
    mtx_unlock(&e->ev_m);
}

void engine_event(engine *e, int level, const char *src, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    add_event(e, level, src, t);
    log_msg(level, src, "%s", t);
}

/* ------------------------------------------------------- shared services */

input *engine_input(engine *e, const char *id)
{
    input *r = NULL;
    mtx_lock(&e->m);
    for (int i = 0; i < e->nin && !r; i++) if (!strcmp(e->in[i]->cfg.id, id)) { r = e->in[i]; at_add(&r->refs, 1); }
    mtx_unlock(&e->m);
    return r;
}

bool engine_fan_add(engine *e, int kind, const char *path, fan *f)
{
    bool ok = true;
    mtx_lock(&e->fans_m);
    for (int i = 0; i < e->nfans; i++) if (e->fans[i].kind == kind && !strcmp(e->fans[i].path, path)) ok = false;
    if (e->nfans == ARRAY_LEN(e->fans)) ok = false;
    if (ok) { x_strlcpy(e->fans[e->nfans].path, path, sizeof e->fans[0].path); e->fans[e->nfans].kind = kind; e->fans[e->nfans++].f = f; }
    mtx_unlock(&e->fans_m);
    return ok;
}
void engine_fan_del(engine *e, fan *f)
{
    mtx_lock(&e->fans_m);
    for (int i = 0; i < e->nfans; i++) if (e->fans[i].f == f) { e->fans[i] = e->fans[--e->nfans]; break; }
    mtx_unlock(&e->fans_m);
}
static fan_sub *fan_find(engine *e, int kind, const char *path, bool key)
{
    fan_sub *s = NULL;
    mtx_lock(&e->fans_m);
    for (int i = 0; i < e->nfans && !s; i++) if (e->fans[i].kind == kind && !strcmp(e->fans[i].path, path)) s = fan_subscribe(e->fans[i].f, key);
    mtx_unlock(&e->fans_m);
    return s;
}
static fan_sub *find_rtsp(void *ctx, const char *path) { return fan_find(ctx, DT_RTSP, path, false); }
static fan_sub *find_rtmp(void *ctx, const char *path) { return fan_find(ctx, DT_RTMP, path, true); }

static void *rtmp_publish(void *ctx, const char *path, const char *peer)
{
    engine *e = ctx;
    void *h = NULL;
    mtx_lock(&e->m);
    for (int i = 0; i < e->nin && !h; i++) {
        input *in = e->in[i];
        for (int k = 0; k < in->nsrc && !h; k++) {
            source *s = &in->src[k];
            url_t u;
            if (s->type != ST_RTMP || !s->cfg->listen || !s->started || !url_parse(s->cfg->url, &u) || strcmp(u.path + 1, path)) continue;
            h = source_rtmp_attach(s, peer);
        }
    }
    mtx_unlock(&e->m);
    if (!h) engine_event(e, LOG_WARN, "rtmp", "publisher %s refused: no free input for \"%s\"", peer, path);
    return h;
}

void engine_file_put(engine *e, const char *path, blk *b, const char *ctype, bool live)
{
    blk *old = NULL;
    mtx_lock(&e->files_m);
    mfile *f = e->files;
    while (f && strcmp(f->path, path)) f = f->next;
    if (!f) { f = x_calloc(1, sizeof *f); f->path = x_strdup(path); f->next = e->files; e->files = f; }
    old = f->b;
    f->b = b;
    f->live = live;
    x_strlcpy(f->ctype, ctype, sizeof f->ctype);
    mtx_unlock(&e->files_m);
    blk_unref(old);
}
void engine_file_del(engine *e, const char *path)
{
    mtx_lock(&e->files_m);
    for (mfile **p = &e->files; *p; p = &(*p)->next) if (!strcmp((*p)->path, path)) {
        mfile *f = *p;
        *p = f->next;
        blk_unref(f->b);
        free(f->path);
        free(f);
        break;
    }
    mtx_unlock(&e->files_m);
}

static void rel_blk(void *b) { blk_unref(b); }
void engine_media(void *ctx, const http_req *rq, http_res *rs)
{
    engine *e = ctx;
    x_strlcpy(rs->extra, "Access-Control-Allow-Origin: *\r\nX-Content-Type-Options: nosniff\r\n", sizeof rs->extra);
    if (strcmp(rq->method, "GET") && strcmp(rq->method, "HEAD")) { http_res_copy(rs, 405, "text/plain", "", 0); return; }
    mtx_lock(&e->files_m);
    for (mfile *f = e->files; f; f = f->next) if (!strcmp(f->path, rq->path + 1)) {
        at_add(&f->b->refs, 1);
        rs->status = 200; rs->data = f->b->d; rs->len = (size_t)f->b->len; rs->release = rel_blk; rs->owner = f->b;
        x_strlcpy(rs->ctype, f->ctype, sizeof rs->ctype);
        if (f->live) rs->no_cache = true;
        else strcat(rs->extra, "Cache-Control: max-age=3600\r\n");
        break;
    }
    mtx_unlock(&e->files_m);
}

scr_key *key_from_cfg(engine *e, int mode, const char *key, const char *id, const char *iv, int residue, char *err, size_t cap)
{
    uint8_t cw[33], v[17] = { 0 };
    int n, alg;
    if (mode == KM_BISS1 || mode == KM_BISS2 || mode == KM_BISS2E) {
        n = biss_key(mode, key, id, cw, err, cap);
        if (n < 0) return NULL;
        alg = mode == KM_BISS1 ? ALG_CSA2 : ALG_CISSA;
    } else {
        n = hex_decode(key, cw, 32);
        if (n < 0) { snprintf(err, cap, "the key is not hexadecimal"); return NULL; }
        alg = mode == KM_CSA2 ? ALG_CSA2 : mode == KM_CSA3 ? ALG_CSA3 : mode == KM_CISSA ? ALG_CISSA : ALG_AES_CBC;
        if (iv && iv[0] && hex_decode(iv, v, 16) != 16) { snprintf(err, cap, "the initialisation vector has 32 hexadecimal digits"); return NULL; }
        if (alg == ALG_CSA3 && !e->csa3 && e->csa3_err[0]) { snprintf(err, cap, "DVB-CSA3: %s", e->csa3_err); return NULL; }
    }
    return scr_key_new(alg, cw, n, v, residue, e->csa3, err, cap);
}

/* --------------------------------------------------------------- threads */

static void worker_main(void *arg)
{
    int k = (int)((intptr_t *)arg)[1];
    engine *e = (engine *)((intptr_t *)arg)[0];
    free(arg);
    ticker *tk = ticker_new();
    scr_job *jobs = NULL;
    int cj = 0;
    while (!at_load(&e->stop)) {
        int64_t t0 = now27();
        mtx_lock(&e->w[k].m);
        int n = e->w[k].n, nj = 0;
        for (int i = 0; i < n; i++) {
            output *o = e->w[k].o[i];
            mtx_lock(&o->m);
            output_make(o, t0);
            if (o->nj) {
                if (nj + o->nj > cj) { cj = (nj + o->nj) * 2; jobs = x_realloc(jobs, (size_t)cj * sizeof *jobs); }
                memcpy(jobs + nj, o->jobs, (size_t)o->nj * sizeof *jobs);
                nj += o->nj;
            }
        }
        if (nj) scr_encrypt(jobs, nj); /* the packets of all outputs together fill the lanes of the cipher */
        for (int i = 0; i < n; i++) {
            output *o = e->w[k].o[i];
            output_send(o, t0);
            if (t0 - o->tick_t > MS27(100)) { o->tick_t = t0; output_tick(o, t0); }
            mtx_unlock(&o->m);
        }
        mtx_unlock(&e->w[k].m);
        int64_t used = now27() - t0;
        e->w[k].load += ((double)used / MS27(1) - e->w[k].load) * 0.01;
        at_store(&e->w[k].permille, (int)(e->w[k].load * 1000));
        ticker_sleep_us(tk, n ? (int)TSR_MAX(100, 1000 - used / 27) : 20000);
    }
    free(jobs);
    ticker_free(tk);
}

static void worker_add(engine *e, output *o)
{
    int best = 0;
    for (int i = 1; i < e->nw; i++) if (e->w[i].n < e->w[best].n) best = i;
    mtx_lock(&e->w[best].m);
    o->worker = best;
    e->w[best].o[e->w[best].n++] = o;
    mtx_unlock(&e->w[best].m);
}
static void worker_del(engine *e, output *o)
{
    for (int k = 0; k < e->nw; k++) {
        mtx_lock(&e->w[k].m);
        for (int i = 0; i < e->w[k].n; i++) if (e->w[k].o[i] == o) { e->w[k].o[i] = e->w[k].o[--e->w[k].n]; break; }
        mtx_unlock(&e->w[k].m);
    }
}

/* Servers run only while something needs them. */
static void servers(engine *e)
{
    bool rtsp = false, rtmp = false, media = false;
    int restart = at_load(&e->restart_web);
    if (restart) at_store(&e->restart_web, 0);
    mtx_lock(&e->m);
    for (int i = 0; i < e->nin; i++) for (int k = 0; k < e->in[i]->nsrc; k++) if (e->in[i]->cfg.enabled && e->in[i]->src[k].type == ST_RTMP && e->in[i]->cfg.src[k].listen) rtmp = true;
    for (int i = 0; i < e->nout; i++) for (int k = 0; k < e->out[i]->cfg.ndst; k++) {
        dest_cfg *d = &e->out[i]->cfg.dst[k];
        int t = dest_type(d);
        if (!d->enabled || !e->out[i]->cfg.enabled) continue;
        if (t == DT_RTSP && d->listen) rtsp = true;
        if (t == DT_RTMP && d->listen) rtmp = true;
        if (t == DT_HLS || t == DT_DASH) media = true;
    }
    char bind[256], web_bind[256], cert[512], key[512];
    int port = e->sys.media_port, wport = e->port_override ? e->port_override : e->sys.web_port, p1 = e->sys.rtsp_port, p2 = e->sys.rtmp_port;
    x_strlcpy(bind, e->sys.media_bind, sizeof bind);
    x_strlcpy(web_bind, e->bind_override ? e->bind_override : e->sys.web_bind, sizeof web_bind);
    x_strlcpy(cert, e->sys.web_cert, sizeof cert);
    x_strlcpy(key, e->sys.web_key, sizeof key);
    mtx_unlock(&e->m);
    static const rtmp_server_cb none;
    rtmp_server_cb cb = none;
    cb.ctx = e; cb.publish = rtmp_publish; cb.tag = source_rtmp_tag; cb.unpublish = source_rtmp_detach; cb.play = find_rtmp;
    char err[256];
#define KEEP_SERVER(name, need, make, drop) do { \
        if (e->name && (!(need) || restart)) { drop(e->name); e->name = NULL; } \
        if (!(need)) e->name##_err[0] = 0; \
        else if (!e->name) { err[0] = 0; e->name = make; \
            if (!e->name && strcmp(err, e->name##_err)) engine_event(e, LOG_ERROR, #name, "%s", err); \
            if (e->name && e->name##_err[0]) engine_event(e, LOG_INFO, #name, "the server is running"); \
            x_strlcpy(e->name##_err, err, sizeof e->name##_err); } } while (0)
    KEEP_SERVER(rtsp, rtsp, rtsp_server_new(bind, p1, find_rtsp, e, err, sizeof err), rtsp_server_free);
    KEEP_SERVER(rtmp, rtmp, rtmp_server_new(bind, p2, &cb, err, sizeof err), rtmp_server_free);
    KEEP_SERVER(media, media, http_server_new(bind, port, NULL, 2000, 65536, engine_media, e, err, sizeof err), http_server_free);
#define PUBLISH(name) do { e->srv_##name.running = e->name != NULL; x_strlcpy(e->srv_##name.err, e->name##_err, sizeof e->srv_##name.err); } while (0)
    mtx_lock(&e->m);
    PUBLISH(rtsp); PUBLISH(rtmp); PUBLISH(media);
    mtx_unlock(&e->m);
    if (e->serve_web) {
        tls_server *tls = NULL;
        if (!e->web || restart) {
            if (e->web) { http_server_free(e->web); e->web = NULL; }
            err[0] = 0;
            if (cert[0]) tls = tls_server_new(cert, key, err, sizeof err);
            if (!err[0]) e->web = http_server_new(web_bind, wport, tls, 256, 64u << 20, engine_web, e, err, sizeof err);
            if (!e->web) { tls_server_free(cert[0] && tls ? tls : NULL); if (strcmp(err, e->web_err)) engine_event(e, LOG_ERROR, "web", "%s", err); }
            else engine_event(e, LOG_INFO, "web", "administration on %s://%s:%d/", cert[0] ? "https" : "http", web_bind[0] ? web_bind : "0.0.0.0", wport);
            x_strlcpy(e->web_err, err, sizeof e->web_err);
        }
    }
}

static void house_main(void *arg)
{
    engine *e = arg;
    input *in[MAX_CHANNELS];
    int64_t srv = 0;
    while (!at_load(&e->stop)) {
        int64_t now = now27();
        mtx_lock(&e->m);
        int n = e->nin;
        for (int i = 0; i < n; i++) { in[i] = e->in[i]; at_add(&in[i]->refs, 1); }
        mtx_unlock(&e->m);
        for (int i = 0; i < n; i++) { input_tick(in[i], now); input_unref(in[i]); }
        if (now >= srv || at_load(&e->restart_web)) { servers(e); srv = now + CLK27 / 2; }
        sleep_ms(100);
    }
}

static void load_xmltv(engine *e, const char *url)
{
    char err[256] = "";
    buf_t b = { 0 };
    int n = -1;
    if (str_starts(url, "http://") || str_starts(url, "https://")) {
        http_opts o;
        memset(&o, 0, sizeof o);
        o.verify = true; o.timeout_ms = 30000;
        http_client *h = http_new(&o, &e->stop);
        if (http_get(h, url, -1, -1, 256u << 20, &b, NULL, err, sizeof err)) n = epg_import_xmltv(e->g, (char *)b.p, b.len, err, sizeof err);
        http_free(h);
    } else {
        size_t l;
        uint8_t *d = f_read_all(str_starts(url, "file://") ? url + 7 : url, &l, 256u << 20);
        if (!d) snprintf(err, sizeof err, "cannot read the file");
        else n = epg_import_xmltv(e->g, (char *)d, l, err, sizeof err);
        free(d);
    }
    buf_free(&b);
    if (n >= 0) engine_event(e, LOG_INFO, "epg", "%s: %d events", url, n);
    else if (!at_load(&e->stop)) engine_event(e, LOG_WARN, "epg", "%s: %s", url, err);
}

static void guide_main(void *arg)
{
    engine *e = arg;
    struct { uint64_t h; int64_t next; } seen[32];
    memset(seen, 0, sizeof seen);
    for (int round = 0; !at_load(&e->stop); round++) {
        for (int i = 0; i < 32; i++) {
            char url[2048] = "";
            int hours = 12;
            mtx_lock(&e->m);
            if (i < e->sys.nxmltv) { x_strlcpy(url, e->sys.xmltv[i].url, sizeof url); hours = e->sys.xmltv[i].hours; }
            mtx_unlock(&e->m);
            if (!url[0]) continue;
            uint64_t h = hash64(url, strlen(url), 0);
            if (seen[i].h == h && now_ms() < seen[i].next) continue;
            seen[i].h = h;
            seen[i].next = now_ms() + (int64_t)hours * 3600000;
            load_xmltv(e, url);
        }
        if (round % 60 == 0) epg_expire(e->g);
        if (e->dir && epg_dirty(e->g)) {
            json *j = epg_save(e->g);
            char *t = j_dump(j, false), *p = x_sprintf("%s/epg.json", e->dir);
            if (!f_write_atomic(p, t, strlen(t), false)) engine_event(e, LOG_ERROR, "epg", "cannot write %s", p);
            free(t); free(p);
            j_free(j);
        }
        for (int i = 0; i < 10 && !at_load(&e->stop); i++) sleep_ms(100);
    }
}

/* --------------------------------------------------------- configuration
 *
 * Locks: cfg_m serialises all changes, and whoever holds it may walk through the
 * lists. A worker holds the lock of an output when it asks for an input (m), so
 * nobody may lock an output while holding m. */

json *engine_config(engine *e)
{
    json *c = j_new(J_OBJ), *a;
    j_seti(c, "version", 1);
    mtx_lock(&e->m);
    j_set(c, "system", j_clone(e->sys_json));
    a = j_set(c, "inputs", j_new(J_ARR));
    for (int i = 0; i < e->nin; i++) j_push(a, j_clone(e->in[i]->cfg_json));
    a = j_set(c, "outputs", j_new(J_ARR));
    for (int i = 0; i < e->nout; i++) j_push(a, j_clone(e->out[i]->cfg_json));
    mtx_unlock(&e->m);
    return c;
}

bool engine_save(engine *e)
{
    if (!e->dir) return true;
    json *c = engine_config(e);
    char *t = j_dump(c, true), *p = x_sprintf("%s/config.json", e->dir);
    bool ok = f_write_atomic(p, t, strlen(t), true);
    if (!ok) engine_event(e, LOG_ERROR, "engine", "cannot write %s", p);
    free(t); free(p);
    j_free(c);
    return ok;
}

static void touch_outputs(engine *e) { mtx_lock(&e->m); for (int i = 0; i < e->nout; i++) at_store(&e->out[i]->dirty, 1); mtx_unlock(&e->m); }

static void new_id(engine *e, const char *kind, char out[24])
{
    for (int n = 1; ; n++) {
        bool taken = false;
        snprintf(out, 24, "%s%d", kind, n);
        for (int i = 0; i < e->nin; i++) if (!strcmp(e->in[i]->cfg.id, out)) taken = true;
        for (int i = 0; i < e->nout; i++) if (!strcmp(e->out[i]->cfg.id, out)) taken = true;
        if (!taken) return;
    }
}

/* cfg_m is held by the callers of the functions below. */
int engine_set_input(engine *e, json *j, const char *id, char *err, size_t cap)
{
    input_cfg c;
    char nid[24];
    int at = -1;
    if (id) j_sets(j, "id", id);
    else if (str_empty(j_str(j, "id", ""))) { new_id(e, "in", nid); j_sets(j, "id", nid); }
    if (!cf_parse(&input_schema, j, &c, err, cap)) return 400;
    if (!c.name[0]) { free(c.name); c.name = x_strdup(c.id); }
    if (!input_check(&c, err, cap)) { cf_free(&input_schema, &c); return 400; }
    for (int i = 0; i < e->nin; i++) if (!strcmp(e->in[i]->cfg.id, c.id)) at = i;
    if (id ? at < 0 : at >= 0) { snprintf(err, cap, id ? "there is no input \"%s\"" : "there is an input \"%s\" already", c.id); cf_free(&input_schema, &c); return id ? 404 : 409; }
    if (at < 0 && e->nin == MAX_CHANNELS) { snprintf(err, cap, "not more than %d inputs", MAX_CHANNELS); cf_free(&input_schema, &c); return 409; }
    json *full = cf_dump(&input_schema, &c);
    if (at >= 0 && j_equal(full, e->in[at]->cfg_json)) { j_free(full); cf_free(&input_schema, &c); j_free(j); return 200; }
    j_free(j);
    input *old = at >= 0 ? e->in[at] : NULL;
    if (old) input_close(old); /* frees its ports */
    input *n = input_new(e, &c, full, old && old->cfg.buffer == c.buffer ? old->r : NULL);
    mtx_lock(&e->m);
    if (old) e->in[at] = n; else e->in[e->nin++] = n;
    mtx_unlock(&e->m);
    if (old) input_unref(old);
    touch_outputs(e);
    return old ? 200 : 201;
}

int engine_set_output(engine *e, json *j, const char *id, char *err, size_t cap)
{
    output_cfg c;
    char nid[24];
    int at = -1;
    if (id) j_sets(j, "id", id);
    else if (str_empty(j_str(j, "id", ""))) { new_id(e, "out", nid); j_sets(j, "id", nid); }
    if (!cf_parse(&output_schema, j, &c, err, cap)) return 400;
    if (!c.name[0]) { free(c.name); c.name = x_strdup(c.id); }
    int st = 0;
    if (!output_check(&c, err, cap)) st = 400;
    for (int i = 0; i < c.nsvc && !st; i++) { /* keys are checked now, not on air */
        scr_cfg *s = &c.svc[i].scr;
        char ke[200];
        for (int k = 0; k < 2 && s->mode && !st; k++) {
            if (k && !s->odd[0]) break;
            scr_key *q = key_from_cfg(e, s->mode, k ? s->odd : s->even, s->id, s->iv, s->residue, ke, sizeof ke);
            if (!q) { snprintf(err, cap, "services[%d].scrambling: %s", i, ke); st = 400; }
            scr_key_unref(q);
        }
    }
    for (int i = 0; i < e->nout; i++) if (!strcmp(e->out[i]->cfg.id, c.id)) at = i;
    if (!st && (id ? at < 0 : at >= 0)) { snprintf(err, cap, id ? "there is no output \"%s\"" : "there is an output \"%s\" already", c.id); st = id ? 404 : 409; }
    if (!st && at < 0 && e->nout == MAX_CHANNELS) { snprintf(err, cap, "not more than %d outputs", MAX_CHANNELS); st = 409; }
    if (st) { cf_free(&output_schema, &c); return st; }
    json *full = cf_dump(&output_schema, &c);
    if (at >= 0 && j_equal(full, e->out[at]->cfg_json)) { j_free(full); cf_free(&output_schema, &c); j_free(j); return 200; }
    j_free(j);
    output *old = NULL;
    if (at >= 0) {
        mtx_lock(&e->m);
        old = e->out[at];
        for (int i = at; i + 1 < e->nout; i++) e->out[i] = e->out[i + 1];
        e->nout--;
        mtx_unlock(&e->m);
        worker_del(e, old);
    }
    output *n = output_new(e, &c, full, old);
    output_free(old);
    mtx_lock(&e->m);
    if (at < 0) at = e->nout;
    for (int i = e->nout; i > at; i--) e->out[i] = e->out[i - 1];
    e->out[at] = n;
    e->nout++;
    mtx_unlock(&e->m);
    if (n->cfg.enabled) worker_add(e, n);
    return old ? 200 : 201;
}

int engine_del_input(engine *e, const char *id, char *err, size_t cap)
{
    int at = -1;
    for (int i = 0; i < e->nin; i++) if (!strcmp(e->in[i]->cfg.id, id)) at = i;
    if (at < 0) { snprintf(err, cap, "there is no input \"%s\"", id); return 404; }
    for (int i = 0; i < e->nout; i++) {
        output_cfg *c = &e->out[i]->cfg;
        bool uses = c->mode == MODE_PASS && !strcmp(c->input, id);
        if (c->mode == MODE_REMUX) {
            for (int k = 0; k < c->nsvc; k++) uses = uses || !strcmp(c->svc[k].input, id);
            for (int k = 0; k < c->npids; k++) uses = uses || !strcmp(c->pids[k].input, id);
            uses = uses || !strcmp(c->psi.si_input, id);
        }
        if (uses) { snprintf(err, cap, "output \"%s\" uses this input", c->name); return 409; }
    }
    input *o = e->in[at];
    mtx_lock(&e->m);
    for (int i = at; i + 1 < e->nin; i++) e->in[i] = e->in[i + 1];
    e->nin--;
    mtx_unlock(&e->m);
    input_close(o);
    input_unref(o);
    touch_outputs(e);
    return 200;
}

int engine_del_output(engine *e, const char *id, char *err, size_t cap)
{
    output *o = NULL;
    mtx_lock(&e->m);
    for (int i = 0; i < e->nout; i++) if (!strcmp(e->out[i]->cfg.id, id)) {
        o = e->out[i];
        for (; i + 1 < e->nout; i++) e->out[i] = e->out[i + 1];
        e->nout--;
        break;
    }
    mtx_unlock(&e->m);
    if (!o) { snprintf(err, cap, "there is no output \"%s\"", id); return 404; }
    worker_del(e, o);
    output_free(o);
    return 200;
}

static void load_csa3(engine *e)
{
    cipher_mod_unref(e->csa3);
    e->csa3 = NULL;
    e->csa3_err[0] = 0;
    if (!e->sys.csa3_module[0]) return;
    e->csa3 = cipher_mod_load(e->sys.csa3_module, e->csa3_err, sizeof e->csa3_err);
    if (e->csa3) engine_event(e, LOG_INFO, "engine", "cipher module for DVB-CSA3: %s", cipher_mod_name(e->csa3));
    else engine_event(e, LOG_ERROR, "engine", "%s", e->csa3_err);
}

int engine_set_system(engine *e, json *j, char *err, size_t cap)
{
    system_cfg c;
    if (!cf_parse(&system_schema, j, &c, err, cap)) return 400;
    j_free(j);
    bool web = !e->sys_json, csa = !e->sys_json;
    if (e->sys_json) {
        web = strcmp(c.web_bind, e->sys.web_bind) || c.web_port != e->sys.web_port || strcmp(c.web_cert, e->sys.web_cert) || strcmp(c.web_key, e->sys.web_key)
           || strcmp(c.media_bind, e->sys.media_bind) || c.media_port != e->sys.media_port || c.rtsp_port != e->sys.rtsp_port || c.rtmp_port != e->sys.rtmp_port;
        csa = strcmp(c.csa3_module, e->sys.csa3_module) != 0;
    }
    mtx_lock(&e->m);
    if (e->sys_json) cf_free(&system_schema, &e->sys);
    j_free(e->sys_json);
    e->sys = c;
    e->sys_json = cf_dump(&system_schema, &c);
    mtx_unlock(&e->m);
    log_set_level(c.log_level);
    if (csa) { load_csa3(e); touch_outputs(e); }
    if (web) at_store(&e->restart_web, 1);
    return 200;
}

/* A whole configuration in place of the present one. Checked as a whole first. */
int engine_replace(engine *e, const json *cfg, char *err, size_t cap)
{
    if (!cfg || cfg->type != J_OBJ) { snprintf(err, cap, "not a configuration"); return 400; }
    json *in = j_get(cfg, "inputs"), *out = j_get(cfg, "outputs"), *sys = j_get(cfg, "system");
    if ((in && in->n > MAX_CHANNELS) || (out && out->n > MAX_CHANNELS)) { snprintf(err, cap, "not more than %d inputs and outputs", MAX_CHANNELS); return 400; }
    J_EACH(j, in) { input_cfg c; char m[200]; if (!cf_parse(&input_schema, j, &c, m, sizeof m)) { snprintf(err, cap, "input %s: %s", j_str(j, "id", "?"), m); return 400; } bool ok = input_check(&c, m, sizeof m); cf_free(&input_schema, &c); if (!ok) { snprintf(err, cap, "input %s: %s", j_str(j, "id", "?"), m); return 400; } }
    J_EACH(j, out) { output_cfg c; char m[200]; if (!cf_parse(&output_schema, j, &c, m, sizeof m)) { snprintf(err, cap, "output %s: %s", j_str(j, "id", "?"), m); return 400; } bool ok = output_check(&c, m, sizeof m); cf_free(&output_schema, &c); if (!ok) { snprintf(err, cap, "output %s: %s", j_str(j, "id", "?"), m); return 400; } }
    if (sys) { json *c = j_clone(sys); int r = engine_set_system(e, c, err, cap); if (r != 200) { j_free(c); return r; } }
    /* what is not in the new configuration goes, the rest is set; equal channels keep running */
    for (int i = e->nout - 1; i >= 0; i--) {
        bool keep = false;
        char id[48];
        x_strlcpy(id, e->out[i]->cfg.id, sizeof id);
        J_EACH(j, out) if (!strcmp(j_str(j, "id", ""), id)) keep = true;
        if (!keep) engine_del_output(e, id, err, cap);
    }
    int bad = 0;
    char m[256], first[256] = "";
    J_EACH(j, in) {
        json *c = j_clone(j);
        bool have = false;
        char id[48];
        x_strlcpy(id, j_str(j, "id", ""), sizeof id);
        for (int i = 0; i < e->nin; i++) if (!strcmp(e->in[i]->cfg.id, id)) have = true;
        if (engine_set_input(e, c, have ? id : NULL, m, sizeof m) >= 400) { j_free(c); if (!bad++) snprintf(first, sizeof first, "input %s: %.200s", id, m); }
    }
    J_EACH(j, out) {
        json *c = j_clone(j);
        bool have = false;
        char id[48];
        x_strlcpy(id, j_str(j, "id", ""), sizeof id);
        for (int i = 0; i < e->nout; i++) if (!strcmp(e->out[i]->cfg.id, id)) have = true;
        if (engine_set_output(e, c, have ? id : NULL, m, sizeof m) >= 400) { j_free(c); if (!bad++) snprintf(first, sizeof first, "output %s: %.200s", id, m); engine_event(e, LOG_ERROR, id, "%s", m); }
    }
    for (int i = e->nin - 1; i >= 0; i--) { bool keep = false; char id[48]; J_EACH(j, in) if (!strcmp(j_str(j, "id", ""), e->in[i]->cfg.id)) keep = true; x_strlcpy(id, e->in[i]->cfg.id, sizeof id); if (!keep) engine_del_input(e, id, m, sizeof m); }
    if (bad) { snprintf(err, cap, "%s", first); return 400; }
    return 200;
}

/* ----------------------------------------------------------------- users */

json *user_new(const char *name, const char *role, const char *pw)
{
    uint8_t salt[16], h[32];
    char hx[65];
    json *u = j_new(J_OBJ);
    plat_random(salt, 16);
    pbkdf2_sha256(pw, salt, 16, 100000, h);
    j_sets(u, "name", name);
    j_sets(u, "role", role);
    hex_encode(salt, 16, hx); j_sets(u, "salt", hx);
    hex_encode(h, 32, hx); j_sets(u, "hash", hx);
    j_seti(u, "iterations", 100000);
    return u;
}

bool user_check(const json *u, const char *pw)
{
    uint8_t salt[16], h[32], want[33];
    int it = (int)j_int(u, "iterations", 100000);
    if (hex_decode(j_str(u, "salt", ""), salt, 16) != 16 || hex_decode(j_str(u, "hash", ""), want, 32) != 32 || it < 1000) return false;
    pbkdf2_sha256(pw, salt, 16, it, h);
    int d = 0;
    for (int i = 0; i < 32; i++) d |= h[i] ^ want[i];
    return d == 0;
}

static bool users_write(const char *dir, const json *users)
{
    char *t = j_dump(users, true), *p = x_sprintf("%s/users.json", dir);
    bool ok = f_write_atomic(p, t, strlen(t), true);
    free(t); free(p);
    return ok;
}
bool engine_users_save(engine *e) { return !e->dir || users_write(e->dir, e->users); }

static json *load_json(const char *dir, const char *name, char *err, size_t cap)
{
    char *p = x_sprintf("%s/%s", dir, name), m[128];
    size_t n;
    json *j = NULL;
    err[0] = 0;
    if (f_exists(p)) {
        uint8_t *d = f_read_all(p, &n, 256u << 20);
        j = d ? j_parse((char *)d, n, m, sizeof m) : NULL;
        if (!j) snprintf(err, cap, "%s: %s", p, d ? m : "cannot be read");
        free(d);
    }
    free(p);
    return j;
}

int tsr_set_password(const char *dir, const char *user, const char *pw, char *err, size_t cap)
{
    plat_init();
    if (strlen(pw) < 8) { snprintf(err, cap, "a password has at least 8 characters"); return 0; }
    if (!id_valid(user)) { snprintf(err, cap, "a user name has 1 to 40 letters, digits, '-' or '_'"); return 0; }
    f_mkdirs(dir);
    json *u = load_json(dir, "users.json", err, cap), *n = NULL;
    if (err[0]) return 0;
    if (!u) u = j_new(J_ARR);
    J_EACH(k, u) if (!strcmp(j_str(k, "name", ""), user)) n = k;
    json *f = user_new(user, n ? j_str(n, "role", "admin") : "admin", pw);
    if (n) { j_set(n, "salt", j_clone(j_get(f, "salt"))); j_set(n, "hash", j_clone(j_get(f, "hash"))); j_seti(n, "iterations", 100000); j_free(f); }
    else j_push(u, f);
    bool ok = users_write(dir, u);
    if (!ok) snprintf(err, cap, "cannot write the list of users into %s", dir);
    j_free(u);
    return ok;
}

/* ---------------------------------------------------------- start and end */

static void on_log(void *ctx, int level, const char *who, const char *text) { (void)ctx; (void)level; (void)who; (void)text; }

tsr_engine *tsr_open(const tsr_options *opt, char *err, size_t cap)
{
    plat_init();
    rs204_init();
    crc32_mpeg((const uint8_t *)"", 0); /* tables that are made at the first use: now, by one thread */
    csa2_key ck;
    csa2_key_set(&ck, (const uint8_t *)"12345678");
    log_set_stderr(opt->log_stderr != 0);
    log_set_sink(on_log, NULL);
    engine *e = x_calloc(1, sizeof *e);
    json *cfg = NULL, *guide = NULL;
    if (opt->data_dir) {
        e->dir = x_strdup(opt->data_dir);
        if (!f_mkdirs(e->dir)) { snprintf(err, cap, "cannot create the directory %s", e->dir); free(e->dir); free(e); return NULL; }
        cfg = load_json(e->dir, "config.json", err, cap);
        if (!err[0]) e->users = load_json(e->dir, "users.json", err, cap);
        if (err[0]) { j_free(cfg); free(e->dir); free(e); return NULL; }
        char w[256];
        guide = load_json(e->dir, "epg.json", w, sizeof w);
        if (w[0]) log_msg(LOG_WARN, "epg", "%s", w);
    }
    mtx_init(&e->cfg_m); mtx_init(&e->m); mtx_init(&e->files_m); mtx_init(&e->fans_m); mtx_init(&e->ev_m); mtx_init(&e->ses_m);
    e->ev = x_calloc(EV_MAX, sizeof *e->ev);
    e->started = now_ms();
    e->serve_web = opt->serve_web != 0;
    e->bind_override = opt->web_bind ? x_strdup(opt->web_bind) : NULL;
    e->port_override = opt->web_port;
    plat_random(e->salt, sizeof e->salt);
    e->g = epg_new();
    if (guide) { epg_load(e->g, guide); j_free(guide); }
    json *sys = j_get(cfg, "system") ? j_clone(j_get(cfg, "system")) : j_new(J_OBJ);
    if (engine_set_system(e, sys, err, cap) != 200) {
        /* a settings block that cannot be read must not keep the service from starting: take the defaults */
        log_msg(LOG_ERROR, "engine", "system settings: %s", err);
        j_free(sys);
        engine_set_system(e, j_new(J_OBJ), err, cap);
    }
    if (e->serve_web && (!e->users || !e->users->n)) { /* the first start: a random password, never a known one */
        static const char az[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        uint8_t r[16];
        char pw[17];
        plat_random(r, 16);
        for (int i = 0; i < 16; i++) pw[i] = az[r[i] % (sizeof az - 1)];
        pw[16] = 0;
        j_free(e->users);
        e->users = j_new(J_ARR);
        j_push(e->users, user_new("admin", "admin", pw));
        engine_users_save(e);
        if (e->dir) {
            char *p = x_sprintf("%s/initial-password.txt", e->dir), *t = x_sprintf("user: admin\npassword: %s\n", pw);
            f_write_atomic(p, t, strlen(t), true);
            log_msg(LOG_WARN, "web", "first start: the user is \"admin\", the password is in %s", p);
            free(p); free(t);
        } else log_msg(LOG_WARN, "web", "first start: the user is \"admin\", the password is %s", pw);
    }
    if (!e->users) e->users = j_new(J_ARR);
    int cpus = plat_cpu_count();
    e->nw = e->sys.workers ? e->sys.workers : TSR_CLAMP(cpus / 2, 1, 16);
    e->w = x_calloc((size_t)e->nw, sizeof *e->w);
    for (int i = 0; i < e->nw; i++) {
        mtx_init(&e->w[i].m);
        intptr_t *a = x_malloc(2 * sizeof *a);
        a[0] = (intptr_t)e; a[1] = i;
        thr_start(&e->w[i].th, worker_main, a, "tsr-mux", 1);
    }
    if (cfg) {
        /* channel by channel: one that is broken does not stop the others */
        char m[256];
        J_EACH(j, j_get(cfg, "inputs")) { json *c = j_clone(j); if (engine_set_input(e, c, NULL, m, sizeof m) >= 400) { j_free(c); engine_event(e, LOG_ERROR, j_str(j, "id", "?"), "not loaded: %.200s", m); } }
        J_EACH(j, j_get(cfg, "outputs")) { json *c = j_clone(j); if (engine_set_output(e, c, NULL, m, sizeof m) >= 400) { j_free(c); engine_event(e, LOG_ERROR, j_str(j, "id", "?"), "not loaded: %.200s", m); } }
        j_free(cfg);
    } else engine_save(e);
    thr_start(&e->house, house_main, e, "tsr-house", 0);
    thr_start(&e->guide, guide_main, e, "tsr-guide", 0);
    engine_event(e, LOG_INFO, "engine", "tsremux %s started with %d inputs, %d outputs, %d workers", VERSION, e->nin, e->nout, e->nw);
    return e;
}

void tsr_close(tsr_engine *e)
{
    if (!e) return;
    at_store(&e->stop, 1);
    thr_join(e->house); /* it starts servers: first of all */
    thr_join(e->guide);
    http_server_free(e->web); /* waits for requests that are being answered */
    for (int i = 0; i < e->nw; i++) thr_join(e->w[i].th);
    rtsp_server_free(e->rtsp);
    for (int i = 0; i < e->nin; i++) input_close(e->in[i]);
    rtmp_server_free(e->rtmp);
    http_server_free(e->media);
    for (int i = 0; i < e->nout; i++) output_free(e->out[i]);
    for (int i = 0; i < e->nin; i++) input_unref(e->in[i]);
    for (mfile *f = e->files; f;) { mfile *n = f->next; blk_unref(f->b); free(f->path); free(f); f = n; }
    epg_free(e->g);
    cipher_mod_unref(e->csa3);
    cf_free(&system_schema, &e->sys);
    j_free(e->sys_json);
    j_free(e->users);
    for (int i = 0; i < e->nw; i++) mtx_free(&e->w[i].m);
    free(e->w); free(e->ev); free(e->dir); free(e->bind_override);
    mtx_free(&e->cfg_m); mtx_free(&e->m); mtx_free(&e->files_m); mtx_free(&e->fans_m); mtx_free(&e->ev_m); mtx_free(&e->ses_m);
    free(e);
}

void tsr_free(void *p) { free(p); }
char *tsr_request(tsr_engine *e, const char *method, const char *path, const char *query, const char *body, size_t n, int *status, size_t *len)
{
    int st;
    char ct[64];
    size_t l;
    char *r = engine_api(e, "admin", method, path, query ? query : "", body ? body : "", body ? n : 0, &st, ct, &l);
    if (status) *status = st;
    if (len) *len = l;
    return r;
}
