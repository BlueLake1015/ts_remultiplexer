#include "rtp.h"
#include <stdlib.h>
#include <string.h>

#define SLOTS 512
typedef struct { uint8_t *d; int n; int64_t t; bool used; } slot;
struct rtp_in {
    rtp_cb cb; void *ctx; int64_t wait;
    slot s[SLOTS]; int held;
    bool started; uint16_t next; uint32_t ssrc; bool gap; int bad;
    rtp_stats st;
};

rtp_in *rtp_in_new(int ms, rtp_cb cb, void *ctx) { rtp_in *r = x_calloc(1, sizeof *r); r->wait = MS27(ms); r->cb = cb; r->ctx = ctx; return r; }
void rtp_in_free(rtp_in *r) { if (!r) return; for (int i = 0; i < SLOTS; i++) free(r->s[i].d); free(r); }
const rtp_stats *rtp_in_stats(const rtp_in *r) { return &r->st; }

bool rtp_header(const uint8_t *d, int n, int *off, int *len, int *pt)
{
    if (n < 12 || d[0] >> 6 != 2) return false;
    int o = 12 + (d[0] & 15) * 4, e = n;
    if (d[0] & 0x10) { if (o + 4 > n) return false; o += 4 + (int)rd16(d + o + 2) * 4; }
    if (d[0] & 0x20) e -= d[n - 1];
    if (o > e) return false;
    *off = o; *len = e - o; *pt = d[1] & 127;
    return true;
}

void rtp_put_header(uint8_t h[12], int pt, bool m, uint16_t seq, uint32_t ts, uint32_t ssrc)
{
    h[0] = 0x80; h[1] = (uint8_t)((m ? 0x80 : 0) | pt);
    wr16(h + 2, seq); wr32(h + 4, ts); wr32(h + 8, ssrc);
}

static void deliver(rtp_in *r, const uint8_t *d, int n, int64_t t)
{
    int o, l, pt;
    if (rtp_header(d, n, &o, &l, &pt)) r->cb(r->ctx, d + o, l, rd32(d + 4), d[1] & 0x80, r->gap, t);
    r->gap = false;
    r->next++;
}

static void drain(rtp_in *r)
{
    while (r->held) {
        slot *s = &r->s[r->next % SLOTS];
        if (!s->used || (uint16_t)rd16(s->d + 2) != r->next) return;
        s->used = false; r->held--;
        deliver(r, s->d, s->n, s->t);
    }
}

/* Moves to the oldest packet held; what lies before it is lost. */
static void skip(rtp_in *r)
{
    int best = 65536;
    for (int i = 0; i < SLOTS; i++) if (r->s[i].used) { int k = (uint16_t)(rd16(r->s[i].d + 2) - r->next); if (k < best) best = k; }
    if (best == 65536) return;
    r->st.lost += best;
    r->next = (uint16_t)(r->next + best);
    r->gap = true;
    drain(r);
}

void rtp_in_poll(rtp_in *r, int64_t now)
{
    while (r->held) {
        int64_t oldest = INT64_MAX;
        for (int i = 0; i < SLOTS; i++) if (r->s[i].used && r->s[i].t < oldest) oldest = r->s[i].t;
        if (now - oldest < r->wait) return;
        skip(r);
    }
}

bool rtp_in_push(rtp_in *r, const uint8_t *d, int n, int64_t t)
{
    int o, l, pt;
    if (!rtp_header(d, n, &o, &l, &pt)) return false;
    uint16_t seq = (uint16_t)rd16(d + 2);
    uint32_t ssrc = rd32(d + 8);
    r->st.received++;
    if (!r->started || ssrc != r->ssrc) {
        for (int i = 0; i < SLOTS; i++) r->s[i].used = false;
        r->held = 0; r->gap = r->started; r->started = true; r->ssrc = ssrc; r->next = seq;
    }
    int ahead = (int16_t)(seq - r->next);
    if (ahead < 0) {
        if (ahead > -SLOTS) { r->st.duplicate++; if (++r->bad < 50) return true; }
        for (int i = 0; i < SLOTS; i++) r->s[i].used = false; /* the sender started anew */
        r->held = 0; r->gap = true; r->next = seq; ahead = 0;
    }
    r->bad = 0;
    if (ahead == 0) { deliver(r, d, n, t); drain(r); return true; }
    while (ahead >= SLOTS && r->held) { skip(r); ahead = (int16_t)(seq - r->next); }
    if (ahead >= SLOTS || ahead < 0) { r->st.lost += TSR_MAX(ahead, 0); r->gap = true; r->next = seq; deliver(r, d, n, t); return true; }
    if (ahead == 0) { deliver(r, d, n, t); drain(r); return true; }
    slot *s = &r->s[seq % SLOTS];
    if (s->used) { r->st.duplicate++; return true; }
    r->st.reordered++;
    s->d = x_realloc(s->d, (size_t)n);
    memcpy(s->d, d, (size_t)n);
    s->n = n; s->t = t; s->used = true;
    r->held++;
    return true;
}

/* -------------------------------------------------------- payload formats */

void depay_free(depay *p) { buf_free(&p->au); vparam_free(&p->ps); }

static const uint8_t sc[4] = { 0, 0, 0, 1 };
static void nal(depay *p, const uint8_t *d, int n) { if (n > 0) { buf_put(&p->au, sc, 4); buf_put(&p->au, d, (size_t)n); } }

static void flush(depay *p, depay_cb cb, void *ctx)
{
    if (p->au.len && !p->bad) {
        bool key = nal_is_key(p->codec, p->au.p, (int)p->au.len);
        if (key) { /* parameter sets from the SDP when the stream has none */
            vparam v = { .codec = p->codec };
            vparam_scan(&v, p->au.p, (int)p->au.len);
            if (!v.ready && p->ps.sps.len) {
                buf_t b = { 0 };
                vparam_annexb(&p->ps, &b);
                buf_put(&b, p->au.p, p->au.len);
                buf_free(&p->au);
                p->au = b;
            }
            vparam_free(&v);
        }
        cb(ctx, p->au_ts, key, p->au.p, (int)p->au.len);
    }
    p->au.len = 0;
    p->bad = p->open = false;
}

static unsigned bitsat(const uint8_t *d, int *pos, int n)
{
    unsigned v = 0;
    while (n--) { v = v << 1 | (d[*pos >> 3] >> (7 - (*pos & 7)) & 1); (*pos)++; }
    return v;
}

void depay_push(depay *p, const uint8_t *d, int n, uint32_t ts, bool marker, bool gap, depay_cb cb, void *ctx)
{
    if (n < 2) return;
    if (p->codec == CODEC_MPA) { if (n > 4) cb(ctx, ts, true, d + 4, n - 4); return; }
    if (p->codec == CODEC_AAC) {
        if (gap) { p->au.len = 0; p->open = false; }
        int hb = (int)rd16(d), hl = 2 + (hb + 7) / 8, per = p->size_len + p->index_len;
        if (hl > n || per <= 0) return;
        int cnt = 1 + (hb - per) / (p->size_len + p->index_delta), pos = 16;
        const uint8_t *q = d + hl;
        int left = n - hl;
        for (int i = 0; i < cnt && pos + p->size_len <= hl * 8; i++) {
            int sz = (int)bitsat(d, &pos, p->size_len);
            bitsat(d, &pos, i ? p->index_delta : p->index_len);
            uint8_t h[7];
            aac_adts(&p->aac, sz, h);
            if (cnt == 1 && sz > left) { /* a frame over several packets */
                if (!p->open) { p->au.len = 0; buf_put(&p->au, h, 7); p->au_ts = ts; p->open = true; }
                buf_put(&p->au, q, (size_t)left);
                if ((int)p->au.len >= sz + 7) { cb(ctx, p->au_ts, true, p->au.p, sz + 7); p->au.len = 0; p->open = false; }
                return;
            }
            if (sz > left) return;
            p->au.len = 0;
            buf_put(&p->au, h, 7);
            buf_put(&p->au, q, (size_t)sz);
            cb(ctx, ts + (uint32_t)(i * p->aac.samples), true, p->au.p, sz + 7);
            q += sz; left -= sz;
        }
        p->au.len = 0;
        return;
    }
    if (p->au.len && ts != p->au_ts) flush(p, cb, ctx);
    if (gap) { p->bad = true; p->open = false; }
    p->au_ts = ts;
    if (p->codec == CODEC_H264) {
        int t = d[0] & 31;
        if (t >= 1 && t <= 23) nal(p, d, n);
        else if (t == 24) for (int o = 1; o + 2 <= n;) { int l = (int)rd16(d + o); o += 2; if (o + l > n) break; nal(p, d + o, l); o += l; }
        else if (t == 28) {
            if (d[1] & 0x80) { uint8_t h = (uint8_t)((d[0] & 0xE0) | (d[1] & 31)); nal(p, &h, 1); p->open = true; }
            if (p->open) buf_put(&p->au, d + 2, (size_t)(n - 2)); else p->bad = true;
            if (d[1] & 0x40) p->open = false;
        }
    } else if (n > 2) {
        int t = d[0] >> 1 & 63;
        if (t < 48) nal(p, d, n);
        else if (t == 48) for (int o = 2; o + 2 <= n;) { int l = (int)rd16(d + o); o += 2; if (o + l > n) break; nal(p, d + o, l); o += l; }
        else if (t == 49 && n > 3) {
            if (d[2] & 0x80) { uint8_t h[2] = { (uint8_t)((d[0] & 0x81) | (d[2] & 63) << 1), d[1] }; nal(p, h, 2); p->open = true; }
            if (p->open) buf_put(&p->au, d + 3, (size_t)(n - 3)); else p->bad = true;
            if (d[2] & 0x40) p->open = false;
        }
    }
    if (marker) flush(p, cb, ctx);
}
