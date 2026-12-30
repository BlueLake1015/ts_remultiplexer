#include "core.h"
#include "../fmt/mp4.h"
#include <stdlib.h>
#include <string.h>

/* HLS and MPEG-DASH: segments in memory, served by the media server, and on
 * request written into a directory as well. */

/* --------------------------------------------------- files, without waiting */

typedef struct job { struct job *next; char *path; blk *b; } job; /* b NULL: delete */
typedef struct { mutex_t m; cond_t cv; job *head, *tail; thr_t th; volatile int stop; sink *s; bool on; int queued; } disk;

static void disk_main(void *arg)
{
    disk *d = arg;
    for (;;) {
        mtx_lock(&d->m);
        if (!d->head && !at_load(&d->stop)) cnd_wait_ms(&d->cv, &d->m, 500);
        job *j = d->head;
        if (j) { d->head = j->next; d->queued--; if (!d->head) d->tail = NULL; }
        mtx_unlock(&d->m);
        if (!j) { if (at_load(&d->stop)) return; continue; }
        if (!j->b) f_remove(j->path);
        else if (!f_write_atomic(j->path, j->b->d, (size_t)j->b->len, false)) { at_add64(&d->s->errors, 1); sink_state(d->s, false, "cannot write %s", j->path); }
        blk_unref(j->b);
        free(j->path);
        free(j);
    }
}
static void disk_start(disk *d, sink *s)
{
    d->s = s;
    if (!s->c->dir[0]) return;
    if (!f_mkdirs(s->c->dir)) { sink_state(s, false, "cannot create %s", s->c->dir); return; }
    mtx_init(&d->m); cnd_init(&d->cv);
    d->on = thr_start(&d->th, disk_main, d, "tsr-disk", 0);
}
static void disk_do(disk *d, const char *name, blk *b)
{
    if (!d->on) return;
    job *j = x_calloc(1, sizeof *j);
    j->path = x_sprintf("%s/%s", d->s->c->dir, name);
    j->b = b;
    if (b) at_add(&b->refs, 1);
    mtx_lock(&d->m);
    if (d->queued > 200) { mtx_unlock(&d->m); blk_unref(b); free(j->path); free(j); at_add64(&d->s->errors, 1); return; }
    if (d->tail) d->tail->next = j; else d->head = j;
    d->tail = j;
    d->queued++;
    cnd_signal(&d->cv);
    mtx_unlock(&d->m);
}
static void disk_end(disk *d) { if (!d->on) return; at_store(&d->stop, 1); cnd_signal(&d->cv); thr_join(d->th); mtx_free(&d->m); cnd_free(&d->cv); }

/* A file of the stream: into memory under kind/name/file, and to the disk. */
static void publish(sink *s, disk *d, const char *file, buf_t *b, const char *ctype, bool live)
{
    char p[400];
    blk *k = blk_new(0, 0, b->p, (int)b->len);
    snprintf(p, sizeof p, "%s/%s/%s", s->type == DT_HLS ? "hls" : "dash", s->u.host, file);
    at_add64(&s->bytes, k->len);
    disk_do(d, file, k);
    engine_file_put(s->e, p, k, ctype, live);
}
static void retire(sink *s, disk *d, const char *file)
{
    char p[400];
    snprintf(p, sizeof p, "%s/%s/%s", s->type == DT_HLS ? "hls" : "dash", s->u.host, file);
    disk_do(d, file, NULL);
    engine_file_del(s->e, p);
}

/* ------------------------------------------------------------------- HLS */

#define KEEP 128
typedef struct {
    disk dk;
    sect_asm pat, pmt;
    int sid, pmt_pid, vpid, vcodec; uint8_t want[1024]; bool known, scrambled;
    buf_t patpk, pmtpk; int cc_pat, cc_pmt;
    buf_t seg; int64_t t0, pts0, seq; bool open, disc;
    struct { int64_t seq; double dur; bool disc; } l[KEEP]; int n;
    int64_t dseq;
    int stamp;
} hls;

static void hls_pat(void *ctx, int pid, const uint8_t *s, int len)
{
    sink *k = ctx;
    hls *h = k->p;
    (void)pid;
    if (s[0] || !sec_crc_ok(s, len)) return;
    for (int o = 8; o + 4 <= len - 4; o += 4) {
        int sid = (int)rd16(s + o), p = (int)rd16(s + o + 2) & 0x1fff;
        if (!sid || (k->c->program && sid != k->c->program)) continue;
        if (sid != h->sid || p != h->pmt_pid) { h->sid = sid; h->pmt_pid = p; h->known = false; sect_reset(&h->pmt); }
        uint8_t b[4], o2[64]; /* a PAT with this service only */
        wr16(b, (unsigned)sid); wr16(b + 2, 0xE000u | (unsigned)p);
        h->patpk.len = 0;
        int n = sec_build(o2, 0, (int)rd16(s + 3), s[5] >> 1 & 31, 0, 0, b, 4, false);
        sec_packetize(&h->patpk, 0, o2, n);
        return;
    }
}

static void hls_pmt(void *ctx, int pid, const uint8_t *s, int len)
{
    sink *k = ctx;
    hls *h = k->p;
    if (s[0] != 2 || !sec_crc_ok(s, len) || (int)rd16(s + 3) != h->sid || len < 16) return;
    memset(h->want, 0, sizeof h->want);
    h->vpid = -1;
    int il = (int)rd16(s + 10) & 0xfff, pcr = (int)rd16(s + 8) & 0x1fff;
    h->want[pcr >> 3] |= (uint8_t)(1 << (pcr & 7));
    for (int o = 12 + il; o + 5 <= len - 4;) {
        int dl = (int)rd16(s + o + 3) & 0xfff, p = (int)rd16(s + o + 1) & 0x1fff;
        if (o + 5 + dl > len - 4) break;
        es_desc e = es_describe(s[o], s + o + 5, dl);
        h->want[p >> 3] |= (uint8_t)(1 << (p & 7));
        if (e.kind == ES_VIDEO && h->vpid < 0) { h->vpid = p; h->vcodec = e.codec; }
        o += 5 + dl;
    }
    h->pmtpk.len = 0;
    sec_packetize(&h->pmtpk, pid, s, len);
    h->known = true;
}

/* Does a picture that can be decoded on its own begin in this packet? */
static bool starts_key(const hls *h, const uint8_t *k)
{
    if (ts_random_access(k)) return true;
    if (ts_scr(k)) return false;
    int o = ts_payload_off(k), pos = 0, l;
    const uint8_t *n;
    if (h->vcodec == CODEC_MPEG2V || h->vcodec == CODEC_MPEG1V) { for (int i = o; i + 4 <= TS_SIZE; i++) if (!k[i] && !k[i + 1] && k[i + 2] == 1 && k[i + 3] == 0xB3) return true; return false; }
    while ((l = nal_next(k + o, TS_SIZE - o, &pos, &n)) >= 0) {
        if (!l) continue;
        int t = h->vcodec == CODEC_HEVC ? n[0] >> 1 & 63 : n[0] & 31;
        if (h->vcodec == CODEC_HEVC ? t == 32 || t == 33 || (t >= 16 && t <= 21) : t == 7 || t == 5) return true;
    }
    return false;
}

static void put_psi(hls *h)
{
    size_t at = h->seg.len;
    buf_put(&h->seg, h->patpk.p, h->patpk.len);
    for (; at < h->seg.len; at += TS_SIZE) ts_set_cc(h->seg.p + at, h->cc_pat++);
    buf_put(&h->seg, h->pmtpk.p, h->pmtpk.len);
    for (; at < h->seg.len; at += TS_SIZE) ts_set_cc(h->seg.p + at, h->cc_pmt++);
}

static void hls_list(sink *s)
{
    hls *h = s->p;
    buf_t b = { 0 };
    double max = 1;
    int from = TSR_MAX(0, h->n - s->c->segments);
    for (int i = from; i < h->n; i++) if (h->l[i].dur > max) max = h->l[i].dur;
    buf_printf(&b, "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:%lld\n", (int)(max + 0.5), (long long)(h->n ? h->l[from].seq : 0));
    if (h->dseq) buf_printf(&b, "#EXT-X-DISCONTINUITY-SEQUENCE:%lld\n", (long long)h->dseq);
    buf_puts(&b, "#EXT-X-INDEPENDENT-SEGMENTS\n");
    for (int i = from; i < h->n; i++) buf_printf(&b, "%s#EXTINF:%.3f,\ns%d-%lld.ts\n", h->l[i].disc ? "#EXT-X-DISCONTINUITY\n" : "", h->l[i].dur, h->stamp, (long long)h->l[i].seq);
    publish(s, &h->dk, "index.m3u8", &b, "application/vnd.apple.mpegurl", true);
    buf_free(&b);
}

static void hls_cut(sink *s, int64_t t, int64_t pts)
{
    hls *h = s->p;
    char f[64];
    if (h->open && h->seg.len) {
        double d = pts >= 0 && h->pts0 >= 0 ? (double)wrap_diff(pts, h->pts0, PTS_WRAP) / 90000 : (double)(t - h->t0) / CLK27;
        if (d <= 0 || d > 120) d = (double)(t - h->t0) / CLK27;
        snprintf(f, sizeof f, "s%d-%lld.ts", h->stamp, (long long)h->seq);
        publish(s, &h->dk, f, &h->seg, "video/mp2t", false);
        if (h->n >= TSR_MIN(KEEP, s->c->segments + 4)) {
            snprintf(f, sizeof f, "s%d-%lld.ts", h->stamp, (long long)h->l[0].seq);
            retire(s, &h->dk, f);
            memmove(h->l, h->l + 1, (size_t)(h->n - 1) * sizeof h->l[0]);
            h->n--;
        }
        int gone = h->n + 1 - s->c->segments;
        if (gone > 0 && h->l[gone - 1].disc) h->dseq++;
        h->l[h->n].seq = h->seq++; h->l[h->n].dur = d; h->l[h->n++].disc = h->disc;
        h->disc = false;
        hls_list(s);
        if (!s->ok) sink_state(s, true, "serving /hls/%s/index.m3u8 on port %d", s->u.host, s->e->sys.media_port);
    }
    h->seg.len = 0;
    h->open = true;
    h->t0 = t;
    h->pts0 = pts;
    put_psi(h);
}

static void hls_packets(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    hls *h = s->p;
    for (int i = 0; i < n; i++, d += TS_SIZE) {
        int pid = ts_pid(d);
        if (pid == PID_NULL) continue;
        if (pid == 0) { sect_push(&h->pat, d, hls_pat, s); continue; }
        if (pid == h->pmt_pid) { sect_push(&h->pmt, d, hls_pmt, s); continue; }
        if (!h->known || !(h->want[pid >> 3] >> (pid & 7) & 1)) continue;
        if (ts_pusi(d) && (pid == h->vpid || h->vpid < 0)) {
            int64_t len = t[i] - h->t0;
            bool due = !h->open || len >= MS27(s->c->segment_ms) - MS27(20);
            if (due && (h->vpid < 0 || starts_key(h, d))) {
                pes_hdr p;
                int o = ts_payload_off(d);
                bool ok = !ts_scr(d) && pes_parse(d + o, TS_SIZE - o, &p);
                hls_cut(s, t[i], ok ? p.pts : -1);
            } else if (h->open && len > MS27(s->c->segment_ms) * 4) sink_state(s, false, "no key frames: segments cannot be cut");
        }
        if (h->open) buf_put(&h->seg, d, TS_SIZE);
        if (h->seg.len > 256u << 20) { h->seg.len = 0; h->open = false; h->disc = true; }
    }
}

static void hls_close(sink *s)
{
    hls *h = s->p;
    char f[64];
    disk_end(&h->dk);
    h->dk.on = false;
    for (int i = 0; i < h->n; i++) { snprintf(f, sizeof f, "s%d-%lld.ts", h->stamp, (long long)h->l[i].seq); retire(s, &h->dk, f); }
    retire(s, &h->dk, "index.m3u8");
    buf_free(&h->patpk); buf_free(&h->pmtpk); buf_free(&h->seg);
    free(h);
}

bool sink_hls_init(sink *s)
{
    hls *h = x_calloc(1, sizeof *h);
    s->p = h;
    h->pmt_pid = h->vpid = -1;
    h->stamp = (int)(wall_ms() / 1000 % 1000000); /* names differ from those of an earlier run */
    sect_reset(&h->pat); sect_reset(&h->pmt);
    s->packets = hls_packets; s->close = hls_close;
    sink_state(s, false, "waiting for the first segment");
    disk_start(&h->dk, s);
    return true;
}

/* ------------------------------------------------------------------ DASH */

typedef struct { int64_t num, t, d; } seginfo;
typedef struct {
    int track, codec; bool video, ready; char lang[4], cstr[64];
    vparam v; aframe a;
    mp4_sample *s; int n, cap; buf_t data;
    int64_t *dts;                      /* of the samples */
    int64_t start; int64_t num;
    seginfo l[KEEP]; int nl;
    int64_t bytes, dur;
} dtr;
typedef struct {
    disk dk; tsdemux *d; int gen; dtr t[6]; int nt, vt;
    int64_t base, ast; bool started; int64_t cut; int stamp; uint32_t seq;
} dash;

static void dash_reset(sink *s)
{
    dash *h = s->p;
    char f[64];
    for (int i = 0; i < h->nt; i++) {
        dtr *t = &h->t[i];
        for (int k = 0; k < t->nl; k++) { snprintf(f, sizeof f, "%d-%d-%lld.m4s", h->stamp, i, (long long)t->l[k].num); retire(s, &h->dk, f); }
        if (t->ready) { snprintf(f, sizeof f, "%d-%d-init.mp4", h->stamp, i); retire(s, &h->dk, f); }
        vparam_free(&t->v); buf_free(&t->data); free(t->s); free(t->dts);
    }
    memset(h->t, 0, sizeof h->t);
    h->nt = 0; h->started = false; h->stamp++; h->cut = 0;
}

static void dash_mpd(sink *s)
{
    dash *h = s->p;
    char a[32], p[32];
    buf_t b = { 0 };
    double sd = s->c->segment_ms / 1000.0;
    for (int i = 0; i < h->nt; i++) if (!h->t[i].nl) return;
    time_format(h->ast / 1000, a, sizeof a);
    a[19] = 0;
    time_format(wall_ms() / 1000, p, sizeof p);
    buf_printf(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" type=\"dynamic\" "
        "availabilityStartTime=\"%s.%03dZ\" publishTime=\"%s\" minimumUpdatePeriod=\"PT%.1fS\" minBufferTime=\"PT%.1fS\" timeShiftBufferDepth=\"PT%.1fS\" suggestedPresentationDelay=\"PT%.1fS\">\n"
        "<Period id=\"%d\" start=\"PT0S\">\n", a, (int)(h->ast % 1000), p, sd, TSR_MIN(sd, 2.0), sd * s->c->segments, sd * 3, h->stamp);
    for (int i = 0; i < h->nt; i++) {
        dtr *t = &h->t[i];
        int64_t bw = t->dur > 0 ? t->bytes * 8 * 90000 / t->dur : 0;
        buf_printf(&b, "<AdaptationSet id=\"%d\" contentType=\"%s\" segmentAlignment=\"true\" startWithSAP=\"1\"", i, t->video ? "video" : "audio");
        if (t->lang[0]) buf_printf(&b, " lang=\"%.3s\"", t->lang);
        buf_printf(&b, ">\n<Representation id=\"%d\" mimeType=\"%s/mp4\" codecs=\"%s\" bandwidth=\"%lld\"", i, t->video ? "video" : "audio", t->cstr, (long long)TSR_MAX(bw, 1000));
        if (t->video) buf_printf(&b, " width=\"%d\" height=\"%d\"", t->v.width, t->v.height);
        else buf_printf(&b, " audioSamplingRate=\"%d\"", t->a.rate);
        buf_puts(&b, ">\n");
        if (!t->video) buf_printf(&b, "<AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:audio_channel_configuration:2011\" value=\"%d\"/>\n", t->a.channels);
        buf_printf(&b, "<SegmentTemplate timescale=\"90000\" initialization=\"%d-%d-init.mp4\" media=\"%d-%d-$Number$.m4s\" startNumber=\"%lld\"><SegmentTimeline>\n", h->stamp, i, h->stamp, i, (long long)t->l[TSR_MAX(0, t->nl - s->c->segments)].num);
        for (int k = TSR_MAX(0, t->nl - s->c->segments); k < t->nl; k++) buf_printf(&b, "<S t=\"%lld\" d=\"%lld\"/>\n", (long long)t->l[k].t, (long long)t->l[k].d);
        buf_puts(&b, "</SegmentTimeline></SegmentTemplate>\n</Representation></AdaptationSet>\n");
    }
    buf_puts(&b, "</Period>\n</MPD>\n");
    publish(s, &h->dk, "manifest.mpd", &b, "application/dash+xml", true);
    buf_free(&b);
    if (!s->ok) sink_state(s, true, "serving /dash/%s/manifest.mpd on port %d", s->u.host, s->e->sys.media_port);
}

/* Writes the first k samples of a track as a segment that ends at time end. */
static void dash_segment(sink *s, int idx, int k, int64_t end)
{
    dash *h = s->p;
    dtr *t = &h->t[idx];
    char f[64];
    if (!k) return;
    size_t len = 0;
    for (int i = 0; i < k; i++) { t->s[i].dur = (int)((i + 1 < t->n ? t->dts[i + 1] : end) - t->dts[i]); if (t->s[i].dur < 0) t->s[i].dur = 0; len += (size_t)t->s[i].size; }
    if (!t->ready) {
        mp4_track mt = { t->codec, &t->v, t->a, "" };
        buf_t in = { 0 };
        memcpy(mt.lang, t->lang, 4);
        mp4_init(&mt, &in);
        snprintf(f, sizeof f, "%d-%d-init.mp4", h->stamp, idx);
        publish(s, &h->dk, f, &in, t->video ? "video/mp4" : "audio/mp4", false);
        buf_free(&in);
        t->ready = true;
    }
    buf_t o = { 0 };
    mp4_fragment(++h->seq, t->dts[0], t->s, k, t->data.p, len, &o);
    snprintf(f, sizeof f, "%d-%d-%lld.m4s", h->stamp, idx, (long long)t->num);
    publish(s, &h->dk, f, &o, t->video ? "video/iso.segment" : "audio/iso.segment", false);
    if (t->nl >= TSR_MIN(KEEP, s->c->segments + 4)) {
        snprintf(f, sizeof f, "%d-%d-%lld.m4s", h->stamp, idx, (long long)t->l[0].num);
        retire(s, &h->dk, f);
        memmove(t->l, t->l + 1, (size_t)(t->nl - 1) * sizeof t->l[0]);
        t->nl--;
    }
    int64_t d = end - t->dts[0];
    t->l[t->nl++] = (seginfo){ t->num++, t->dts[0], d };
    t->bytes += (int64_t)o.len; t->dur += d;
    buf_free(&o);
    buf_drop(&t->data, len);
    t->n -= k;
    memmove(t->s, t->s + k, (size_t)t->n * sizeof *t->s);
    memmove(t->dts, t->dts + k, (size_t)t->n * sizeof *t->dts);
}

static void dash_audio(sink *s, int idx)
{
    dash *h = s->p;
    dtr *t = &h->t[idx];
    if (!h->cut || !t->n || t->dts[t->n - 1] < h->cut || (t->nl && t->l[t->nl - 1].t + t->l[t->nl - 1].d >= h->cut)) return;
    int k = 0;
    while (k < t->n && t->dts[k] < h->cut) k++;
    if (k) { dash_segment(s, idx, k, k < t->n ? t->dts[k] : h->cut); dash_mpd(s); }
}

static void dash_frame(void *ctx, const es_frame *e)
{
    sink *s = ctx;
    dash *h = s->p;
    if (tsdemux_generation(h->d) != h->gen) {
        const es_track *t;
        int n = tsdemux_tracks(h->d, &t);
        dash_reset(s);
        h->gen = tsdemux_generation(h->d);
        h->vt = -1;
        for (int i = 0; i < n && h->nt < ARRAY_LEN(h->t); i++) {
            bool v = t[i].codec == CODEC_H264 || t[i].codec == CODEC_HEVC, a = t[i].codec == CODEC_AAC || t[i].codec == CODEC_AC3 || t[i].codec == CODEC_EAC3 || t[i].codec == CODEC_MPA;
            if ((v && h->vt >= 0) || (!v && !a)) { if (!v) engine_event(s->e, LOG_WARN, s->owner, "%s: stream on PID %d has a format that MPEG-DASH does not carry here", s->c->url, t[i].pid); continue; }
            dtr *d = &h->t[h->nt];
            d->track = i; d->codec = d->v.codec = t[i].codec; d->video = v; d->num = 1;
            memcpy(d->lang, t[i].lang, 4);
            if (v) h->vt = h->nt;
            h->nt++;
        }
    }
    int idx = -1;
    for (int i = 0; i < h->nt; i++) if (h->t[i].track == e->track) idx = i;
    if (idx < 0) return;
    dtr *t = &h->t[idx];
    if (t->video) {
        vparam_scan(&t->v, e->data, e->len);
        if (!t->v.ready) return;
        if (t->v.changed && t->ready) { dash_reset(s); h->gen = -1; return; } /* another format: everything anew */
        t->v.changed = false;
        vparam_codec_string(&t->v, t->cstr, sizeof t->cstr);
    } else {
        if (t->ready && (e->af->rate != t->a.rate || e->af->channels != t->a.channels)) { dash_reset(s); h->gen = -1; return; }
        t->a = *e->af;
        aframe_codec_string(&t->a, t->cstr, sizeof t->cstr);
    }
    if (!h->started) {
        if (h->vt >= 0 ? idx != h->vt || !e->key : false) return;
        h->started = true;
        h->base = e->dts - 90000; /* leaves room for what lies a little before */
        h->ast = wall_ms() - 1000;
    }
    int64_t dts = e->dts - h->base;
    if (dts < 0 || (t->n && dts <= t->dts[t->n - 1])) return;
    if (t->n && dts - t->dts[t->n - 1] > 10 * 90000) { dash_reset(s); h->gen = -1; return; } /* a jump in time */
    int64_t segd = (int64_t)s->c->segment_ms * 90 - 1800;
    if (idx == h->vt && e->key && t->n && dts - t->dts[0] >= segd) {
        h->cut = dts;
        dash_segment(s, idx, t->n, dts);
        for (int i = 0; i < h->nt; i++) if (i != idx) dash_audio(s, i);
        dash_mpd(s);
    } else if (h->vt < 0 && t->n && dts - t->dts[0] >= segd) { dash_segment(s, idx, t->n, dts); dash_mpd(s); }
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 256;
        t->s = x_realloc(t->s, (size_t)t->cap * sizeof *t->s);
        t->dts = x_realloc(t->dts, (size_t)t->cap * sizeof *t->dts);
    }
    size_t at = t->data.len;
    if (t->video) annexb_to_len(e->data, e->len, true, t->codec, &t->data);
    else { int hd = t->codec == CODEC_AAC ? e->af->hdr : 0; buf_put(&t->data, e->data + hd, (size_t)(e->len - hd)); }
    t->s[t->n] = (mp4_sample){ dts, 0, (int)(e->pts - e->dts), (int)(t->data.len - at), e->key };
    t->dts[t->n++] = dts;
    if (h->vt >= 0 && idx != h->vt) dash_audio(s, idx);
    if (t->data.len > 256u << 20) { dash_reset(s); h->gen = -1; }
}

static void dash_packets(sink *s, const uint8_t *d, const int64_t *t, int n)
{
    dash *h = s->p;
    (void)t;
    for (int i = 0; i < n; i++) tsdemux_push(h->d, d + (size_t)i * TS_SIZE);
}

static void dash_close(sink *s)
{
    dash *h = s->p;
    disk_end(&h->dk);
    h->dk.on = false;
    dash_reset(s);
    retire(s, &h->dk, "manifest.mpd");
    tsdemux_free(h->d);
    free(h);
}

bool sink_dash_init(sink *s)
{
    dash *h = x_calloc(1, sizeof *h);
    s->p = h;
    h->vt = -1;
    h->stamp = (int)(wall_ms() / 1000 % 100000) * 10;
    h->d = tsdemux_new(s->c->program, dash_frame, s);
    s->packets = dash_packets; s->close = dash_close;
    sink_state(s, false, "waiting for the first segment");
    disk_start(&h->dk, s);
    return true;
}
