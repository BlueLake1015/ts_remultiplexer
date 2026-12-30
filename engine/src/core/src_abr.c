#include "core.h"
#include "../fmt/mp4.h"
#include "mbedtls/aes.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Segmented streams as sources: HLS and MPEG-DASH. */

/* ---------------------------------------------------------- frame merger
 * Video and audio come in separate files. Their frames are put into the order of
 * their decoding times and multiplexed into one transport stream. */

typedef struct { int track; int64_t pts, dts; bool key; size_t off; int len; } fr;
typedef struct { fr *f; int n, cap; buf_t d; int64_t end; bool used; int mux, codec; char lang[4]; } lane;
typedef struct { source *s; lane l[8]; int n; esmux *m; } merger;

static void to_queue(void *ctx, const uint8_t *d, int n) { source_queue(ctx, d, (size_t)n * TS_SIZE); }

static void merger_init(merger *m, source *s) { memset(m, 0, sizeof *m); m->s = s; m->m = esmux_new(s->in->cfg.name, to_queue, s); }
static void merger_free(merger *m) { for (int i = 0; i < m->n; i++) { free(m->l[i].f); buf_free(&m->l[i].d); } esmux_free(m->m); }

static int merger_lane(merger *m, int codec, const char *lang)
{
    if (m->n == ARRAY_LEN(m->l)) return -1;
    lane *l = &m->l[m->n];
    l->codec = codec;
    l->mux = esmux_add(m->m, codec, lang);
    l->end = INT64_MIN;
    return l->mux < 0 ? -1 : m->n++;
}

static void merger_add(merger *m, int li, int64_t pts, int64_t dts, bool key, const uint8_t *d, int n)
{
    if (li < 0) return;
    lane *l = &m->l[li];
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 512; l->f = x_realloc(l->f, (size_t)l->cap * sizeof *l->f); }
    l->f[l->n++] = (fr){ li, pts, dts, key, l->d.len, n };
    buf_put(&l->d, d, (size_t)n);
    l->end = dts;
    l->used = true;
}

/* Writes everything up to the time that all lanes have reached. */
static void merger_run(merger *m, bool all)
{
    int64_t upto = INT64_MAX;
    if (!all) for (int i = 0; i < m->n; i++) if (m->l[i].used && m->l[i].end < upto) upto = m->l[i].end;
    int at[8] = { 0 };
    for (;;) {
        int b = -1;
        for (int i = 0; i < m->n; i++) if (at[i] < m->l[i].n && m->l[i].f[at[i]].dts <= upto && (b < 0 || m->l[i].f[at[i]].dts < m->l[b].f[at[b]].dts)) b = i;
        if (b < 0) break;
        fr *f = &m->l[b].f[at[b]++];
        esmux_write(m->m, m->l[b].mux, f->pts + 90000, f->dts + 90000, f->key, m->l[b].d.p + f->off, f->len);
    }
    for (int i = 0; i < m->n; i++) {
        lane *l = &m->l[i];
        if (!at[i]) continue;
        size_t cut = at[i] < l->n ? l->f[at[i]].off : l->d.len;
        buf_drop(&l->d, cut);
        l->n -= at[i];
        memmove(l->f, l->f + at[i], (size_t)l->n * sizeof *l->f);
        for (int k = 0; k < l->n; k++) l->f[k].off -= cut;
    }
}

/* A rendition: segments of fragmented MP4 or, next to others, of transport stream. */
typedef struct { merger *m; mp4_in in; mp4_frames fr; int lane[8]; tsdemux *d; int tlane[24]; int gen; int want; bool have_init; int64_t shift; } rend;

static void rend_free(rend *r) { mp4_in_free(&r->in); mp4_frames_free(&r->fr); tsdemux_free(r->d); memset(r, 0, sizeof *r); }

static bool rend_init(rend *r, const uint8_t *d, size_t n, char *err, size_t cap)
{
    bool first = !r->have_init;
    if (!mp4_in_init(&r->in, d, n)) { snprintf(err, cap, "the init segment has no track that can be used"); return false; }
    if (r->in.encrypted) { snprintf(err, cap, "the stream is protected by DRM"); return false; }
    for (int i = 0; first && i < r->in.n; i++) r->lane[i] = merger_lane(r->m, r->in.t[i].codec, r->in.t[i].lang);
    r->have_init = true;
    return true;
}

static void ts_frame(void *ctx, const es_frame *f)
{
    rend *r = ctx;
    if (tsdemux_generation(r->d) != r->gen) {
        const es_track *t;
        int n = tsdemux_tracks(r->d, &t);
        r->gen = tsdemux_generation(r->d);
        for (int i = 0; i < 24; i++) r->tlane[i] = i < n && (!r->want || t[i].kind == r->want) && (t[i].kind == ES_VIDEO || t[i].kind == ES_AUDIO) ? merger_lane(r->m, t[i].codec, t[i].lang) : -1;
    }
    merger_add(r->m, r->tlane[f->track], f->pts, f->dts, f->key, f->data, f->len);
}

static bool rend_segment(rend *r, const uint8_t *d, size_t n)
{
    if (n > 376 && d[0] == 0x47 && d[188] == 0x47) {
        if (!r->d) r->d = tsdemux_new(0, ts_frame, r);
        for (size_t o = 0; o + 188 <= n; o += 188) if (d[o] == 0x47) tsdemux_push(r->d, d + o);
        return true;
    }
    if (!r->have_init) { char e[8]; if (!rend_init(r, d, n, e, sizeof e)) return false; } /* self-initialising */
    r->fr.n = 0; r->fr.data.len = 0;
    if (!mp4_in_segment(&r->in, d, n, &r->fr)) return false;
    for (int i = 0; i < r->fr.n; i++) {
        mp4_frame *f = &r->fr.f[i];
        merger_add(r->m, r->lane[f->track], f->pts + r->shift, f->dts + r->shift, f->key, r->fr.data.p + f->off, f->len);
    }
    return true;
}

static http_client *client(source *s)
{
    http_opts o;
    memset(&o, 0, sizeof o);
    x_strlcpy(o.user_agent, s->cfg->user_agent, sizeof o.user_agent);
    x_strlcpy(o.headers, s->cfg->headers, sizeof o.headers);
    o.verify = s->cfg->verify;
    return http_new(&o, &s->stop);
}

/* ------------------------------------------------------------------- HLS */

typedef struct { char *url, *map, *key; uint8_t iv[16]; bool has_iv, disc; double dur; int64_t from, len, map_from, map_len; } hseg;
typedef struct { hseg *s; int n; int64_t seq; double target; bool end; } hlist;

static void hlist_free(hlist *h) { for (int i = 0; i < h->n; i++) { free(h->s[i].url); free(h->s[i].map); free(h->s[i].key); } free(h->s); memset(h, 0, sizeof *h); }

static bool attr(const char *l, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *p = strchr(l, ':') ? strchr(l, ':') + 1 : l; *p;) {
        const char *eq = strchr(p, '=');
        if (!eq) return false;
        const char *v = eq + 1, *e = *v == '"' ? strchr(v + 1, '"') : v + strcspn(v, ",");
        if (!e) return false;
        if ((size_t)(eq - p) == kl && !strncmp(p, key, kl)) {
            if (*v == '"') v++;
            size_t n = TSR_MIN((size_t)(e - v), cap - 1);
            memcpy(out, v, n);
            out[n] = 0;
            return true;
        }
        p = *e == '"' ? e + 1 : e;
        while (*p == ',' || *p == ' ') p++;
    }
    return false;
}

static void byterange(const char *v, int64_t *from, int64_t *len, int64_t *next)
{
    char *e;
    *len = strtoll(v, &e, 10);
    *from = *e == '@' ? strtoll(e + 1, NULL, 10) : *next;
    *next = *from + *len;
}

static bool parse_media(char *text, const char *base, hlist *h)
{
    memset(h, 0, sizeof *h);
    char *map = NULL, *key = NULL, v[2048];
    uint8_t iv[16];
    bool has_iv = false, disc = false;
    double dur = 0;
    int64_t bf = -1, bl = -1, bn = 0, mf = -1, ml = -1, z = 0;
    for (char *l = text, *nx; l && *l; l = nx) {
        nx = strchr(l, '\n');
        if (nx) *nx++ = 0;
        l = str_trim(l);
        if (!strncmp(l, "#EXTINF:", 8)) dur = strtod(l + 8, NULL);
        else if (!strncmp(l, "#EXT-X-TARGETDURATION:", 22)) h->target = strtod(l + 22, NULL);
        else if (!strncmp(l, "#EXT-X-MEDIA-SEQUENCE:", 22)) h->seq = strtoll(l + 22, NULL, 10);
        else if (!strcmp(l, "#EXT-X-ENDLIST")) h->end = true;
        else if (!strcmp(l, "#EXT-X-DISCONTINUITY")) disc = true;
        else if (!strncmp(l, "#EXT-X-BYTERANGE:", 17)) byterange(l + 17, &bf, &bl, &bn);
        else if (!strncmp(l, "#EXT-X-MAP:", 11)) {
            free(map);
            map = attr(l, "URI", v, sizeof v) ? url_resolve(base, v) : NULL;
            mf = ml = -1;
            if (attr(l, "BYTERANGE", v, sizeof v)) byterange(v, &mf, &ml, &z);
        } else if (!strncmp(l, "#EXT-X-KEY:", 11)) {
            free(key);
            key = NULL;
            has_iv = false;
            if (attr(l, "METHOD", v, sizeof v) && strcmp(v, "NONE")) {
                bool aes = !strcmp(v, "AES-128");
                key = aes && attr(l, "URI", v, sizeof v) ? url_resolve(base, v) : x_strdup("?");
                if (attr(l, "IV", v, sizeof v)) has_iv = hex_decode(v, iv, 16) == 16;
            }
        } else if (*l && *l != '#') {
            h->s = x_realloc(h->s, (size_t)(h->n + 1) * sizeof *h->s);
            hseg *s = &h->s[h->n++];
            memset(s, 0, sizeof *s);
            s->url = url_resolve(base, l);
            s->map = map ? x_strdup(map) : NULL; s->map_from = mf; s->map_len = ml;
            s->key = key ? x_strdup(key) : NULL;
            s->has_iv = has_iv;
            memcpy(s->iv, iv, 16);
            s->dur = dur; s->disc = disc; s->from = bf; s->len = bl;
            disc = false; bf = bl = -1;
        }
    }
    free(map);
    free(key);
    return h->n > 0 || h->target > 0;
}

/* One playlist that is followed. */
typedef struct { char *url; int64_t next; bool started, over; rend r; char *map, *key; uint8_t kb[16]; hlist h; int64_t reload; } follow;

static bool fetch_seg(source *s, http_client *c, follow *f, hseg *g, int64_t seq, buf_t *b, char *err, size_t cap)
{
    if (!http_get(c, g->url, g->from, g->len, 256u << 20, b, NULL, err, cap)) return false;
    if (g->key) {
        if (!strcmp(g->key, "?")) { snprintf(err, cap, "the segments are encrypted by a method other than AES-128"); return false; }
        if (!f->key || strcmp(f->key, g->key)) {
            buf_t k = { 0 };
            bool ok = http_get(c, g->key, -1, -1, 4096, &k, NULL, err, cap) && k.len == 16;
            if (ok) { memcpy(f->kb, k.p, 16); free(f->key); f->key = x_strdup(g->key); }
            buf_free(&k);
            if (!ok) return false;
        }
        uint8_t iv[16] = { 0 };
        if (g->has_iv) memcpy(iv, g->iv, 16); else { wr32(iv + 8, (uint32_t)(seq >> 32)); wr32(iv + 12, (uint32_t)seq); }
        mbedtls_aes_context a;
        mbedtls_aes_init(&a);
        mbedtls_aes_setkey_dec(&a, f->kb, 128);
        b->len &= ~(size_t)15;
        mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_DECRYPT, b->len, iv, b->p, b->p);
        mbedtls_aes_free(&a);
        if (b->len && b->p[b->len - 1] <= 16) b->len -= b->p[b->len - 1];
    }
    (void)s;
    return true;
}

void src_hls(source *s)
{
    char err[256] = "", v[2048], *final = NULL, *media = NULL, *audio = NULL;
    buf_t b = { 0 };
    http_client *c = client(s);
    follow f[2];
    merger m;
    int nf = 1;
    bool direct = false, decided = false;
    memset(f, 0, sizeof f);
    merger_init(&m, s);
    source_state(s, SRC_CONNECTING, "loading the playlist");
    source_queue_disc(s);
    if (!http_get(c, s->cfg->url, -1, -1, 8 << 20, &b, &final, err, sizeof err)) goto out;
    buf_u8(&b, 0);
    if (strncmp((char *)b.p, "#EXTM3U", 7) && !strstr((char *)b.p, "#EXTM3U")) { snprintf(err, sizeof err, "not an HLS playlist"); goto out; }
    if (strstr((char *)b.p, "#EXT-X-STREAM-INF")) { /* a master playlist: the best variant within the limit */
        int64_t best = -1;
        char *group = NULL, *t = x_strdup((char *)b.p);
        for (char *l = t, *nx; l && *l; l = nx) {
            nx = strchr(l, '\n');
            if (nx) *nx++ = 0;
            if (strncmp(l, "#EXT-X-STREAM-INF:", 18)) continue;
            int64_t bw = attr(l, "BANDWIDTH", v, sizeof v) ? strtoll(v, NULL, 10) : 0;
            char g[256] = "";
            attr(l, "AUDIO", g, sizeof g);
            char *u = nx;
            while (u && (*u == '#' || *u == '\r' || *u == '\n')) u = strchr(u, '\n') ? strchr(u, '\n') + 1 : NULL;
            if (!u) break;
            char *line = x_strndup(u, strcspn(u, "\r\n"));
            bool fits = !s->cfg->max_bandwidth || bw <= s->cfg->max_bandwidth;
            if (best < 0 || (fits && bw > best) || (s->cfg->max_bandwidth && best > s->cfg->max_bandwidth && bw < best)) {
                best = bw;
                free(media); free(group);
                media = url_resolve(final, line);
                group = x_strdup(g);
            }
            free(line);
        }
        free(t);
        for (char *l = (char *)b.p, *nx; group && *group && l && *l; l = nx) {
            nx = strchr(l, '\n');
            if (nx) *nx++ = 0;
            char g[256] = "", ty[32] = "", df[8] = "";
            if (strncmp(l, "#EXT-X-MEDIA:", 13) || !attr(l, "TYPE", ty, sizeof ty) || strcmp(ty, "AUDIO") || !attr(l, "GROUP-ID", g, sizeof g) || strcmp(g, group)) continue;
            attr(l, "DEFAULT", df, sizeof df);
            if ((!audio || !strcmp(df, "YES")) && attr(l, "URI", v, sizeof v)) { free(audio); audio = url_resolve(final, v); }
        }
        free(group);
        if (!media) { snprintf(err, sizeof err, "the master playlist names no stream"); goto out; }
    } else media = x_strdup(final);
    f[0].url = media; f[0].r.m = &m;
    if (audio) { f[1].url = audio; f[1].r.m = &m; f[1].r.want = ES_AUDIO; f[0].r.want = ES_VIDEO; nf = 2; }
    media = audio = NULL;
    err[0] = 0;
    int fails = 0;
    while (!at_load(&s->stop)) {
        bool any = false;
        for (int k = 0; k < nf && !at_load(&s->stop); k++) {
            follow *w = &f[k];
            if (now_ms() >= w->reload && !w->h.end) {
                char *fu = NULL;
                if (!http_get(c, w->url, -1, -1, 8 << 20, &b, &fu, err, sizeof err)) { free(fu); if (++fails > 5) goto out; source_sleep(s, 1000); continue; }
                buf_u8(&b, 0);
                hlist_free(&w->h);
                bool ok = parse_media((char *)b.p, fu, &w->h);
                free(fu);
                if (!ok) { snprintf(err, sizeof err, "the playlist is empty"); goto out; }
                fails = 0;
                if (!w->started) { w->started = true; w->next = w->h.end ? w->h.seq : w->h.seq + TSR_MAX(0, w->h.n - 3); }
                if (w->next < w->h.seq || w->next > w->h.seq + w->h.n + 5) { /* too late, or the server began anew */
                    w->next = w->h.seq + TSR_MAX(0, w->h.n - 3);
                    source_queue_disc(s);
                }
                w->reload = now_ms() + (int64_t)(TSR_CLAMP(w->h.target, 1, 12) * 500);
            }
            /* the renditions advance together */
            if (w->next < w->h.seq + w->h.n && (nf == 1 || !m.l[0].used || k == 1 || m.n < 2 || m.l[0].end - m.l[m.n - 1].end < 1800000)) {
                hseg *g = &w->h.s[w->next - w->h.seq];
                if (g->map && (!w->map || strcmp(w->map, g->map))) {
                    if (!http_get(c, g->map, g->map_from, g->map_len, 8 << 20, &b, NULL, err, sizeof err) || !rend_init(&w->r, b.p, b.len, err, sizeof err)) goto out;
                    free(w->map);
                    w->map = x_strdup(g->map);
                }
                if (!fetch_seg(s, c, w, g, w->next, &b, err, sizeof err)) {
                    if (at_load(&s->stop)) break;
                    engine_event(s->e, LOG_WARN, s->in->cfg.id, "segment %lld: %s", (long long)w->next, err);
                    if (++fails > 5) goto out;
                } else {
                    if (!decided) { decided = true; direct = nf == 1 && !g->map && b.len > 376 && b.p[0] == 0x47; source_state(s, SRC_RUNNING, "receiving HLS, %s", direct ? "transport stream" : "separate frames"); }
                    if (direct) { source_queue(s, b.p, b.len); }
                    else {
                        if (!rend_segment(&w->r, b.p, b.len)) engine_event(s->e, LOG_WARN, s->in->cfg.id, "segment %lld has no frames that can be read", (long long)w->next);
                        merger_run(&m, false);
                    }
                    fails = 0;
                }
                w->next++;
                any = true;
            }
        }
        bool end = true;
        for (int k = 0; k < nf; k++) end = end && f[k].h.end && f[k].next >= f[k].h.seq + f[k].h.n;
        if (end) { /* on demand: plays again */
            if (!direct) merger_run(&m, true);
            for (int k = 0; k < nf; k++) f[k].next = f[k].h.seq;
            if (!direct) { snprintf(err, sizeof err, "end of the stream"); goto out; }
        }
        /* on demand: no more than some megabytes in stock */
        while (f[0].h.end && source_backlog(s) > 8u << 20 && source_sleep(s, 100)) {}
        if (!any) source_sleep(s, 100);
    }
out:
    if (!at_load(&s->stop)) source_state(s, SRC_ERROR, "HLS: %s", err);
    for (int k = 0; k < 2; k++) { free(f[k].url); free(f[k].map); free(f[k].key); hlist_free(&f[k].h); rend_free(&f[k].r); }
    merger_free(&m);
    http_free(c);
    buf_free(&b);
    free(final); free(media); free(audio);
}

/* ------------------------------------------------------------------ DASH */

/* xs:duration to seconds */
static double iso_dur(const char *s)
{
    double t = 0, v;
    bool time = false;
    if (!s || *s != 'P') return -1;
    for (s++; *s;) {
        if (*s == 'T') { time = true; s++; continue; }
        char *e;
        v = strtod(s, &e);
        if (e == s) return -1;
        t += v * (*e == 'D' ? 86400 : *e == 'H' ? 3600 : *e == 'M' ? (time ? 60 : 2592000) : *e == 'S' ? 1 : 0);
        s = e + 1;
    }
    return t;
}

typedef struct {
    char *base; const xnode *set, *rep, *tpl; char id[128]; int64_t bw;
    double scale; int64_t pto;
    int64_t next_num, next_time; bool started;
    char *init; rend r; int64_t last_end;
    int64_t try_since, retry_at;       /* a segment that is not there yet */
} dtrack;

static char *expand(const char *t, const dtrack *d, int64_t num, int64_t time)
{
    buf_t b = { 0 };
    while (*t) {
        if (*t != '$') { buf_u8(&b, (unsigned char)*t++); continue; }
        const char *e = strchr(t + 1, '$');
        if (!e) break;
        size_t n = (size_t)(e - t - 1);
        int w = 1;
        const char *pc = memchr(t + 1, '%', n);
        if (pc) { w = atoi(pc + 1); n = (size_t)(pc - t - 1); }
        if (!n) buf_u8(&b, '$');
        else if (n == 16 && !strncmp(t + 1, "RepresentationID", 16)) buf_puts(&b, d->id);
        else if (n == 9 && !strncmp(t + 1, "Bandwidth", 9)) buf_printf(&b, "%0*lld", w, (long long)d->bw);
        else if (n == 6 && !strncmp(t + 1, "Number", 6)) buf_printf(&b, "%0*lld", w, (long long)num);
        else if (n == 4 && !strncmp(t + 1, "Time", 4)) buf_printf(&b, "%0*lld", w, (long long)time);
        t = e + 1;
    }
    return buf_str(&b);
}

static char *base_of(char *base, const xnode *n)
{
    xnode *b = x_child(n, "BaseURL");
    if (!b || !b->text) return base;
    char *t = str_trim(b->text), *r = url_resolve(base, t);
    free(base);
    return r;
}

/* Which segment comes next: its number, time and duration. 1 found, 0 not yet, -1 end. */
static int next_seg(dtrack *d, bool live, double ast, double pstart, double pdur, double tsbd, double delay, int64_t *num, int64_t *time, double *dur)
{
    const char *sn = x_attr(d->tpl, "startNumber"), *du = x_attr(d->tpl, "duration");
    int64_t first = sn ? strtoll(sn, NULL, 10) : 1;
    xnode *tl = x_child(d->tpl, "SegmentTimeline");
    double now = (double)wall_ms() / 1000;
    if (tl) {
        int64_t t = 0, n = first, total = 0;
        for (int pass = 0; pass < 2; pass++) {
            t = 0; n = first;
            int64_t i = 0;
            for (xnode *s = x_child(tl, "S"); s; s = x_next(s, "S")) {
                const char *ts = x_attr(s, "t"), *ds = x_attr(s, "d"), *rs = x_attr(s, "r");
                int64_t sd = ds ? strtoll(ds, NULL, 10) : 0, r = rs ? strtoll(rs, NULL, 10) : 0;
                if (ts) t = strtoll(ts, NULL, 10);
                if (sd <= 0) continue;
                if (r < 0) {
                    xnode *nx = x_next(s, "S");
                    double end = nx && x_attr(nx, "t") ? strtod(x_attr(nx, "t"), NULL) : ((live ? now - ast - pstart : pdur) * d->scale + (double)d->pto);
                    r = (int64_t)((end - (double)t) / (double)sd) - 1;
                    if (r < 0) r = 0;
                }
                for (int64_t k = 0; k <= r; k++, t += sd, n++, i++) {
                    if (!pass) { total++; continue; }
                    bool take = d->started ? t >= d->next_time : !live || i >= total - 3;
                    if (!take) continue;
                    *num = n; *time = t; *dur = (double)sd / d->scale;
                    return 1;
                }
            }
        }
        return live ? 0 : -1;
    }
    if (!du) return -1;
    double sd = strtod(du, NULL) / d->scale;
    if (sd <= 0) return -1;
    int64_t n;
    if (live) {
        int64_t edge = (int64_t)floor((now - ast - pstart) / sd) - 1 + first; /* the last complete one */
        if (!d->started) n = TSR_MAX(first, edge - (int64_t)ceil(TSR_MAX(delay, 3 * sd) / sd) + 1);
        else n = d->next_num;
        if (tsbd > 0 && n < edge - (int64_t)(tsbd / sd)) n = edge - 2;
        if (n > edge) return 0;
    } else {
        n = d->started ? d->next_num : first;
        if (pdur > 0 && (double)(n - first) * sd >= pdur) return -1;
    }
    *num = n; *time = (int64_t)((double)(n - first) * sd * d->scale) + d->pto; *dur = sd;
    return 1;
}

static bool pick_set(const xnode *set, const char *kind)
{
    const char *ct = x_attr(set, "contentType"), *mt = x_attr(set, "mimeType");
    xnode *r = x_child(set, "Representation");
    if (!mt) mt = x_attr(r, "mimeType");
    return (ct && !strcmp(ct, kind)) || (mt && !strncmp(mt, kind, strlen(kind)));
}

void src_dash(source *s)
{
    char err[256] = "", *final = NULL;
    buf_t b = { 0 };
    http_client *c = client(s);
    merger m;
    dtrack tr[5];
    int nt = 0, fails = 0;
    xnode *mpd = NULL;
    char period_id[128] = "";
    int64_t reload = 0;
    bool run = false;
    memset(tr, 0, sizeof tr);
    merger_init(&m, s);
    source_state(s, SRC_CONNECTING, "loading the manifest");
    source_queue_disc(s);
    while (!at_load(&s->stop)) {
        if (!mpd || (reload && now_ms() >= reload)) {
            char *fu = NULL;
            if (!http_get(c, s->cfg->url, -1, -1, 16 << 20, &b, &fu, err, sizeof err)) { free(fu); if (!mpd || ++fails > 5) goto out; source_sleep(s, 1000); reload = now_ms() + 1000; continue; }
            xnode *x = x_parse((char *)b.p, b.len);
            free(final);
            final = fu;
            if (!x || strcmp(x->name, "MPD")) { x_node_free(x); snprintf(err, sizeof err, "not an MPD"); goto out; }
            x_node_free(mpd);
            mpd = x;
            fails = 0;
            double up = iso_dur(x_attr(mpd, "minimumUpdatePeriod"));
            reload = up >= 0 && x_attr(mpd, "type") && !strcmp(x_attr(mpd, "type"), "dynamic") ? now_ms() + (int64_t)(TSR_CLAMP(up, 1, 60) * 1000) : 0;
            /* the period: the last one that has begun when live, else the first */
            const char *ty = x_attr(mpd, "type");
            bool live = ty && !strcmp(ty, "dynamic");
            double ast = live ? (double)time_parse(x_attr(mpd, "availabilityStartTime")) : 0, now = (double)wall_ms() / 1000;
            xnode *per = NULL;
            for (xnode *p = x_child(mpd, "Period"); p; p = x_next(p, "Period")) {
                double st = iso_dur(x_attr(p, "start"));
                if (!per || (live && st >= 0 && ast + st <= now)) per = p;
            }
            if (!per) { snprintf(err, sizeof err, "the MPD has no period"); goto out; }
            const char *pid = x_attr(per, "id") ? x_attr(per, "id") : "";
            if (nt && strcmp(pid, period_id)) { snprintf(err, sizeof err, "a new period begins"); goto out; } /* starts anew at once */
            x_strlcpy(period_id, pid, sizeof period_id);
            /* tracks: the best video within the limit, and the first representation of each audio set */
            int k = 0;
            for (xnode *as = x_child(per, "AdaptationSet"); as && k < 5; as = x_next(as, "AdaptationSet")) {
                bool vid = pick_set(as, "video"), aud = pick_set(as, "audio");
                if (!vid && !aud) continue;
                if (vid && k && tr[0].set && pick_set(tr[0].set, "video")) continue;
                xnode *best = NULL;
                int64_t bb = -1;
                for (xnode *r = x_child(as, "Representation"); r; r = x_next(r, "Representation")) {
                    int64_t bw = x_attr(r, "bandwidth") ? strtoll(x_attr(r, "bandwidth"), NULL, 10) : 0;
                    if (nt > k) { if (!strcmp(x_attr(r, "id") ? x_attr(r, "id") : "", tr[k].id)) { best = r; bb = bw; break; } continue; }
                    bool fits = !s->cfg->max_bandwidth || bw <= s->cfg->max_bandwidth;
                    if (!best || (fits && bw > bb)) { best = r; bb = bw; }
                }
                if (!best) continue;
                dtrack *d = &tr[k++];
                d->set = as; d->rep = best; d->bw = bb;
                x_strlcpy(d->id, x_attr(best, "id") ? x_attr(best, "id") : "", sizeof d->id);
                d->tpl = x_child(best, "SegmentTemplate");
                if (!d->tpl) d->tpl = x_child(as, "SegmentTemplate");
                if (!d->tpl) d->tpl = x_child(per, "SegmentTemplate");
                if (!d->tpl) { snprintf(err, sizeof err, "only MPDs with SegmentTemplate can be used"); goto out; }
                if (x_child(as, "ContentProtection") || x_child(best, "ContentProtection")) { snprintf(err, sizeof err, "the stream is protected by DRM"); goto out; }
                const char *ts = x_attr(d->tpl, "timescale"), *po = x_attr(d->tpl, "presentationTimeOffset");
                d->scale = ts ? strtod(ts, NULL) : 1;
                if (d->scale <= 0) d->scale = 1;
                d->pto = po ? strtoll(po, NULL, 10) : 0;
                free(d->base);
                d->base = base_of(base_of(base_of(base_of(x_strdup(final), mpd), per), as), best);
                d->r.m = &m;
            }
            if (!k) { snprintf(err, sizeof err, "the MPD has no video or audio that can be used"); goto out; }
            nt = nt ? TSR_MIN(nt, k) : k;
        }
        const char *ty = x_attr(mpd, "type");
        bool live = ty && !strcmp(ty, "dynamic"), any = false, end = true;
        double ast = live ? (double)time_parse(x_attr(mpd, "availabilityStartTime")) : 0;
        xnode *per = tr[0].set ? tr[0].set->parent : NULL;
        double ps = iso_dur(x_attr(per, "start")), pd = iso_dur(x_attr(per, "duration"));
        if (ps < 0) ps = 0;
        if (pd < 0) pd = iso_dur(x_attr(mpd, "mediaPresentationDuration"));
        double tsbd = iso_dur(x_attr(mpd, "timeShiftBufferDepth")), delay = iso_dur(x_attr(mpd, "suggestedPresentationDelay"));
        for (int k = 0; k < nt && !at_load(&s->stop); k++) {
            dtrack *d = &tr[k];
            if (now_ms() < d->retry_at) { end = false; continue; }
            int64_t num, time;
            double dur;
            int r = next_seg(d, live, ast, ps, pd, tsbd, delay, &num, &time, &dur);
            if (r >= 0) end = false;
            if (r <= 0) continue;
            /* no track runs far ahead of the others */
            bool ahead = false;
            for (int i = 0; i < nt; i++) if (i != k && tr[i].started && d->started && d->last_end > tr[i].last_end + 1000) ahead = true;
            if (ahead) continue;
            const char *in = x_attr(d->tpl, "initialization"), *med = x_attr(d->tpl, "media");
            if (!med) { snprintf(err, sizeof err, "the template has no media address"); goto out; }
            if (in && !d->init) {
                char *t = expand(in, d, 0, 0), *u = url_resolve(d->base, t);
                bool ok = http_get(c, u, -1, -1, 8 << 20, &b, NULL, err, sizeof err) && rend_init(&d->r, b.p, b.len, err, sizeof err);
                free(t);
                d->init = u;
                if (!ok) goto out;
                d->r.shift = -(int64_t)((double)d->pto / d->scale * 90000);
            }
            char *t = expand(med, d, num, time), *u = url_resolve(d->base, t);
            bool ok = http_get(c, u, -1, -1, 256u << 20, &b, NULL, err, sizeof err) != 0;
            free(t); free(u);
            if (!ok) {
                if (at_load(&s->stop)) break;
                /* At the live edge a segment may come late, or the clocks differ: the same one
                 * is asked for again. Leaving it out at once would tear a hole. */
                int64_t t0 = now_ms();
                if (!d->try_since) d->try_since = t0;
                d->retry_at = t0 + 300;
                if (t0 - d->try_since < (live ? TSR_MAX(4000, (int64_t)(dur * 2000)) : 2000)) continue;
                engine_event(s->e, LOG_WARN, s->in->cfg.id, "segment %lld is left out: %s", (long long)num, err);
                if (++fails > 3) goto out;
            } else {
                fails = 0;
                if (!rend_segment(&d->r, b.p, b.len)) engine_event(s->e, LOG_WARN, s->in->cfg.id, "segment %lld has no frames that can be read", (long long)num);
                if (!run) { run = true; source_state(s, SRC_RUNNING, "receiving MPEG-DASH"); }
            }
            d->try_since = d->retry_at = 0;
            d->started = true;
            d->next_num = num + 1;
            d->next_time = time + (int64_t)(dur * d->scale * 0.5) + 1; /* within the segment just taken */
            d->last_end = (int64_t)(((double)(time - d->pto) / d->scale + dur) * 1000);
            any = true;
        }
        merger_run(&m, false);
        if (end) { merger_run(&m, true); snprintf(err, sizeof err, "end of the stream"); while (source_backlog(s) > 0 && source_sleep(s, 100)) {} goto out; }
        while (!live && source_backlog(s) > 8u << 20 && source_sleep(s, 100)) {}
        if (!any) source_sleep(s, 100);
    }
out:
    if (!at_load(&s->stop)) source_state(s, SRC_ERROR, "DASH: %s", err);
    for (int k = 0; k < 5; k++) { free(tr[k].base); free(tr[k].init); rend_free(&tr[k].r); }
    x_node_free(mpd);
    merger_free(&m);
    http_free(c);
    buf_free(&b);
    free(final);
}
