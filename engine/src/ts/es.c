#include "es.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- demux */

#define MAX_TRACKS 24

typedef struct {
    es_track t;
    buf_t pes;
    bool on;
    int cc;
    int64_t last;     /* unwrapped reference */
    bool have_last;
    buf_t rest;       /* audio: the beginning of a frame that continues in the next PES */
    int64_t apts;
} trk;

struct tsdemux {
    int want, sid, pmt_pid, ver, gen;
    es_frame_cb cb; void *ctx;
    sect_asm pat, pmt;
    trk tr[MAX_TRACKS]; int n;
    es_track pub[MAX_TRACKS];
    int64_t ref; bool have_ref;   /* one time line for all tracks */
};

tsdemux *tsdemux_new(int sid, es_frame_cb cb, void *ctx)
{
    tsdemux *d = x_calloc(1, sizeof *d);
    d->want = sid; d->cb = cb; d->ctx = ctx; d->pmt_pid = -1; d->ver = -1;
    sect_reset(&d->pat); sect_reset(&d->pmt);
    return d;
}

static void drop_tracks(tsdemux *d)
{
    for (int i = 0; i < d->n; i++) { buf_free(&d->tr[i].pes); buf_free(&d->tr[i].rest); }
    memset(d->tr, 0, sizeof d->tr);
    d->n = 0;
}

void tsdemux_free(tsdemux *d) { if (!d) return; drop_tracks(d); free(d); }

int tsdemux_tracks(const tsdemux *d, const es_track **t) { *t = d->pub; return d->n; }
int tsdemux_generation(const tsdemux *d) { return d->gen; }

static void on_pat(void *ctx, int pid, const uint8_t *s, int len)
{
    tsdemux *d = ctx;
    (void)pid;
    if (s[0] || !sec_crc_ok(s, len) || len < 12) return;
    for (int o = 8; o + 4 <= len - 4; o += 4) {
        int sid = (int)rd16(s + o), p = (int)rd16(s + o + 2) & 0x1fff;
        if (!sid || (d->want && sid != d->want)) continue;
        if (p != d->pmt_pid || sid != d->sid) { d->pmt_pid = p; d->sid = sid; d->ver = -1; sect_reset(&d->pmt); }
        return;
    }
}

static void on_pmt(void *ctx, int pid, const uint8_t *s, int len)
{
    tsdemux *d = ctx;
    (void)pid;
    if (s[0] != 2 || !sec_crc_ok(s, len) || len < 16 || (int)rd16(s + 3) != d->sid || (s[5] >> 1 & 31) == d->ver) return;
    trk nt[MAX_TRACKS];
    int n = 0, il = (int)rd16(s + 10) & 0xfff;
    memset(nt, 0, sizeof nt);
    for (int o = 12 + il; o + 5 <= len - 4 && n < MAX_TRACKS;) {
        int dl = (int)rd16(s + o + 3) & 0xfff;
        if (o + 5 + dl > len - 4) break;
        es_desc e = es_describe(s[o], s + o + 5, dl);
        if (e.codec) {
            es_track *t = &nt[n++].t;
            t->pid = (int)rd16(s + o + 1) & 0x1fff;
            t->codec = e.codec; t->kind = e.kind;
            memcpy(t->lang, e.lang, 4);
        }
        o += 5 + dl;
    }
    d->ver = s[5] >> 1 & 31;
    bool same = n == d->n;
    for (int i = 0; same && i < n; i++) same = nt[i].t.pid == d->tr[i].t.pid && nt[i].t.codec == d->tr[i].t.codec;
    if (same) return;
    drop_tracks(d);
    for (int i = 0; i < n; i++) { d->tr[i] = nt[i]; d->tr[i].cc = -1; d->pub[i] = nt[i].t; }
    d->n = n;
    d->gen++;
}

static int64_t unwrap(tsdemux *d, trk *t, int64_t v)
{
    int64_t ref = t->have_last ? t->last : d->have_ref ? d->ref : v;
    v = ref + wrap_diff(v, ((ref % PTS_WRAP) + PTS_WRAP) % PTS_WRAP, PTS_WRAP);
    d->ref = v; d->have_ref = true;
    return v;
}

static void emit_audio(tsdemux *d, int idx, int64_t pts, const uint8_t *p, int n)
{
    trk *t = &d->tr[idx];
    int from_rest = (int)t->rest.len;
    int64_t cur = from_rest || pts < 0 ? t->apts : pts;
    buf_put(&t->rest, p, (size_t)n);
    p = t->rest.p;
    n = (int)t->rest.len;
    int o = 0;
    while (o < n) {
        aframe f;
        if (!aframe_parse(t->t.codec, p + o, n - o, &f)) {
            if (n - o < 9) break;
            o++;
            continue;
        }
        if (o + f.size > n) break;
        /* the PTS of a PES belongs to the first frame that begins in it */
        if (from_rest && o >= from_rest) { if (pts >= 0) cur = pts; from_rest = 0; }
        es_frame e = { idx, t->t.codec, cur, cur, true, p + o, f.size, &f };
        if (cur >= 0) d->cb(d->ctx, &e);
        if (cur >= 0) cur += (int64_t)f.samples * 90000 / f.rate;
        o += f.size;
    }
    t->apts = cur;
    if (from_rest && o >= from_rest && pts >= 0) t->apts = pts;
    buf_drop(&t->rest, (size_t)o);
    if (t->rest.len > 65536) t->rest.len = 0;
}

static void finish(tsdemux *d, int idx)
{
    trk *t = &d->tr[idx];
    pes_hdr h;
    if (t->pes.len && pes_parse(t->pes.p, (int)t->pes.len, &h) && h.hdr_len < (int)t->pes.len) {
        const uint8_t *p = t->pes.p + h.hdr_len;
        int n = (int)t->pes.len - h.hdr_len;
        if (h.pes_len && h.pes_len + 6 - h.hdr_len < n) n = h.pes_len + 6 - h.hdr_len;
        int64_t pts = -1, dts = -1;
        if (h.pts >= 0) {
            dts = unwrap(d, t, h.dts >= 0 ? h.dts : h.pts);
            pts = dts + wrap_diff(h.pts, h.dts >= 0 ? h.dts : h.pts, PTS_WRAP);
            t->last = dts;
            t->have_last = true;
        }
        if (n > 0) {
            if (t->t.kind == ES_AUDIO && t->t.codec != CODEC_AAC_LATM) emit_audio(d, idx, pts, p, n);
            else if (pts >= 0) {
                es_frame e = { idx, t->t.codec, pts, dts, t->t.kind != ES_VIDEO || nal_is_key(t->t.codec, p, n), p, n, NULL };
                d->cb(d->ctx, &e);
            }
        }
    }
    t->pes.len = 0;
}

void tsdemux_push(tsdemux *d, const uint8_t *k)
{
    int pid = ts_pid(k);
    if (pid == PID_NULL) return;
    if (pid == PID_PAT) { sect_push(&d->pat, k, on_pat, d); return; }
    if (pid == d->pmt_pid) { sect_push(&d->pmt, k, on_pmt, d); return; }
    if (!ts_has_payload(k) || ts_scr(k) || ts_tei(k)) return;
    for (int i = 0; i < d->n; i++) {
        trk *t = &d->tr[i];
        if (t->t.pid != pid) continue;
        int cc = ts_cc(k), o = ts_payload_off(k);
        if (t->cc == cc) return;
        if (t->cc >= 0 && cc != ((t->cc + 1) & 15) && !ts_discontinuity(k)) { t->on = false; t->pes.len = 0; t->rest.len = 0; }
        t->cc = cc;
        if (ts_pusi(k)) { if (t->on) finish(d, i); t->pes.len = 0; t->on = true; }
        if (t->on) buf_put(&t->pes, k + o, (size_t)(TS_SIZE - o));
        if (t->pes.len > (32u << 20)) { t->on = false; t->pes.len = 0; }
        /* a bounded PES is complete without waiting for the next one */
        if (t->on && t->pes.len >= 6) {
            unsigned l = rd16(t->pes.p + 4);
            if (l && t->pes.len >= l + 6) { finish(d, i); t->on = false; }
        }
        return;
    }
}

/* ------------------------------------------------------------------ mux */

#define ESM_PMT 0x1000
#define ESM_ES 0x100
#define ESM_DELAY 63000   /* DTS - PCR: 0.7 s in 90 kHz */

typedef struct { int codec, cc; char lang[4]; int64_t last_dts; } mtrk;

struct esmux {
    ts_out_cb cb; void *ctx;
    char name[64];
    mtrk t[8]; int n;
    int cc_pat, cc_pmt, cc_sdt, ver;
    int64_t psi_t, pcr_t;
    bool have_psi, disc;
    buf_t out;
};

esmux *esmux_new(const char *name, ts_out_cb cb, void *ctx)
{
    esmux *m = x_calloc(1, sizeof *m);
    m->cb = cb; m->ctx = ctx;
    x_strlcpy(m->name, name, sizeof m->name);
    return m;
}
void esmux_free(esmux *m) { if (!m) return; buf_free(&m->out); free(m); }
void esmux_discontinuity(esmux *m) { m->disc = true; m->have_psi = false; }

int esmux_add(esmux *m, int codec, const char *lang)
{
    if (m->n == ARRAY_LEN(m->t)) return -1;
    mtrk *t = &m->t[m->n];
    memset(t, 0, sizeof *t);
    t->codec = codec;
    x_strlcpy(t->lang, lang ? lang : "", sizeof t->lang);
    m->ver = (m->ver + 1) & 31;
    m->have_psi = false;
    return m->n++;
}

static int pcr_track(const esmux *m)
{
    for (int i = 0; i < m->n; i++) if (codec_is_video(m->t[i].codec)) return i;
    return 0;
}

static void put_sec(esmux *m, int pid, int *cc, const uint8_t *s, int n)
{
    size_t from = m->out.len;
    sec_packetize(&m->out, pid, s, n);
    for (; from < m->out.len; from += TS_SIZE) ts_set_cc(m->out.p + from, (*cc)++);
}

static void put_psi(esmux *m)
{
    uint8_t s[SEC_MAX], b[1024];
    wr16(b, 1);
    wr16(b + 2, 0xE000 | ESM_PMT);
    put_sec(m, PID_PAT, &m->cc_pat, s, sec_build(s, 0, 1, m->ver, 0, 0, b, 4, false));
    int n = 0;
    wr16(b, 0xE000u | (unsigned)(ESM_ES + pcr_track(m)));
    wr16(b + 2, 0xF000);
    n = 4;
    for (int i = 0; i < m->n; i++) {
        uint8_t d[32];
        int dl = 0, st;
        switch (m->t[i].codec) {
        case CODEC_H264: st = 0x1B; break;
        case CODEC_HEVC: st = 0x24; memcpy(d, "\x05\x04HEVC", 6); dl = 6; break;
        case CODEC_MPEG2V: st = 0x02; break;
        case CODEC_AAC: st = 0x0F; break;
        case CODEC_MPA: st = 0x03; break;
        case CODEC_AC3: st = 0x06; memcpy(d, "\x6A\x01\x00", 3); dl = 3; break;
        case CODEC_EAC3: st = 0x06; memcpy(d, "\x7A\x01\x00", 3); dl = 3; break;
        default: st = 0x06; break;
        }
        if (strlen(m->t[i].lang) == 3) { d[dl] = 0x0A; d[dl + 1] = 4; memcpy(d + dl + 2, m->t[i].lang, 3); d[dl + 5] = 0; dl += 6; }
        b[n] = (uint8_t)st;
        wr16(b + n + 1, 0xE000u | (unsigned)(ESM_ES + i));
        wr16(b + n + 3, 0xF000u | (unsigned)dl);
        memcpy(b + n + 5, d, (size_t)dl);
        n += 5 + dl;
    }
    put_sec(m, ESM_PMT, &m->cc_pmt, s, sec_build(s, 2, 1, m->ver, 0, 0, b, n, false));
    uint8_t nm[80];
    int nl = dvb_put_text(nm, 64, m->name);
    wr16(b, 1); b[2] = 0xFF;
    wr16(b + 3, 1); b[5] = 0xFC;
    wr16(b + 6, 0x8000u | (unsigned)(5 + nl));
    b[8] = 0x48; b[9] = (uint8_t)(3 + nl); b[10] = 1; b[11] = 0; b[12] = (uint8_t)nl;
    memcpy(b + 13, nm, (size_t)nl);
    put_sec(m, PID_SDT, &m->cc_sdt, s, sec_build(s, 0x42, 1, m->ver, 0, 0, b, 13 + nl, true));
}

void esmux_write(esmux *m, int ti, int64_t pts, int64_t dts, bool key, const uint8_t *d, int n)
{
    if (ti < 0 || ti >= m->n || n <= 0) return;
    mtrk *t = &m->t[ti];
    bool video = codec_is_video(t->codec), lead = ti == pcr_track(m);
    m->out.len = 0;
    if (!m->have_psi || dts - m->psi_t >= 9000 || dts < m->psi_t) { put_psi(m); m->psi_t = dts; m->have_psi = true; }
    bool pcr = lead && (video || dts - m->pcr_t >= 2700 || dts < m->pcr_t);
    if (pcr) m->pcr_t = dts;

    uint8_t h[32];
    int hl = 9;
    h[0] = 0; h[1] = 0; h[2] = 1;
    h[3] = video ? 0xE0 : t->codec == CODEC_AC3 || t->codec == CODEC_EAC3 ? 0xBD : 0xC0;
    h[6] = 0x84;
    if (pts != dts) { h[7] = 0xC0; h[8] = 10; pes_put_ts(h + 9, 3, pts); pes_put_ts(h + 14, 1, dts); hl = 19; }
    else { h[7] = 0x80; h[8] = 5; pes_put_ts(h + 9, 2, pts); hl = 14; }
    if (video && (t->codec == CODEC_H264 || t->codec == CODEC_HEVC) && !nal_has_aud(t->codec, d, n)) {
        if (t->codec == CODEC_H264) { memcpy(h + hl, aud_h264, 6); hl += 6; }
        else { memcpy(h + hl, aud_hevc, 7); hl += 7; }
    }
    int plen = hl - 6 + n;
    wr16(h + 4, video || plen > 65535 ? 0 : (unsigned)plen);

    int off = -hl, pid = ESM_ES + ti; /* negative offsets lie in the header */
    bool first = true;
    while (off < n) {
        uint8_t *p = buf_reserve(&m->out, TS_SIZE);
        int left = n - off, af = 0;
        p[0] = 0x47;
        p[1] = (uint8_t)((first ? 0x40 : 0) | pid >> 8);
        p[2] = (uint8_t)pid;
        if (first && (pcr || (key && video) || m->disc)) {
            af = pcr ? 8 : 2;
            p[4] = (uint8_t)(af - 1);
            p[5] = (uint8_t)((m->disc ? 0x80 : 0) | (key ? 0x40 : 0) | (pcr ? 0x10 : 0));
            if (pcr) ts_set_pcr(p, (dts - ESM_DELAY) * 300);
            m->disc = m->disc && !lead;
        }
        if (184 - af > left) { /* stuffing through the adaptation field */
            int want = 184 - left;
            if (!af) { p[4] = (uint8_t)(want - 1); if (want > 1) { p[5] = 0; memset(p + 6, 0xff, (size_t)(want - 2)); } }
            else { memset(p + 4 + af, 0xff, (size_t)(want - af)); p[4] = (uint8_t)(want - 1); }
            af = want;
        }
        p[3] = (uint8_t)((af ? 0x30 : 0x10) | (t->cc++ & 15));
        int room = 184 - af;
        uint8_t *q = p + 4 + af;
        while (room > 0) {
            int k = off < 0 ? TSR_MIN(room, -off) : TSR_MIN(room, n - off);
            memcpy(q, off < 0 ? h + hl + off : d + off, (size_t)k);
            q += k; off += k; room -= k;
        }
        m->out.len += TS_SIZE;
        first = false;
    }
    t->last_dts = dts;
    m->cb(m->ctx, m->out.p, (int)(m->out.len / TS_SIZE));
}
