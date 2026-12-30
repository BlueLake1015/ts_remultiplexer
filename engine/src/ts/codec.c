#include "codec.h"

#include <stdlib.h>
#include <string.h>

const uint8_t aud_h264[6] = { 0, 0, 0, 1, 0x09, 0xF0 };
const uint8_t aud_hevc[7] = { 0, 0, 0, 1, 0x46, 0x01, 0x50 };

/* ------------------------------------------------------------ NAL units */

static int find_sc(const uint8_t *d, int n, int from)
{
    for (int i = from; i + 3 <= n;) {
        if (d[i + 2] > 1) i += 3;
        else if (d[i + 2] == 0) i++;
        else if (d[i] == 0 && d[i + 1] == 0) return i;
        else i += 3;
    }
    return -1;
}

int nal_next(const uint8_t *d, int n, int *pos, const uint8_t **nal)
{
    int s = find_sc(d, n, *pos);
    if (s < 0) { *pos = n; return -1; }
    s += 3;
    int e = find_sc(d, n, s);
    *pos = e < 0 ? n : e;
    if (e < 0) e = n;
    while (e > s && d[e - 1] == 0) e--;
    *nal = d + s;
    return e - s;
}

static int nal_type(int codec, const uint8_t *p) { return codec == CODEC_HEVC ? p[0] >> 1 & 63 : p[0] & 31; }

static bool is_ps(int codec, int t) { return codec == CODEC_HEVC ? t >= 32 && t <= 34 : t == 7 || t == 8; }
static bool is_aud(int codec, int t) { return codec == CODEC_HEVC ? t == 35 : t == 9; }

void annexb_to_len(const uint8_t *d, int n, bool skip_ps, int codec, buf_t *out)
{
    int pos = 0, l;
    const uint8_t *p;
    while ((l = nal_next(d, n, &pos, &p)) >= 0) {
        if (!l) continue;
        int t = nal_type(codec, p);
        if (is_aud(codec, t) || (skip_ps && is_ps(codec, t))) continue;
        buf_be32(out, (uint32_t)l);
        buf_put(out, p, (size_t)l);
    }
}

bool len_to_annexb(const uint8_t *d, int n, int ls, buf_t *out)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    while (n > 0) {
        if (n < ls) return false;
        uint32_t l = 0;
        for (int i = 0; i < ls; i++) l = l << 8 | d[i];
        d += ls; n -= ls;
        if (l > (uint32_t)n) return false;
        buf_put(out, sc, 4);
        buf_put(out, d, l);
        d += l; n -= (int)l;
    }
    return true;
}

bool nal_is_key(int codec, const uint8_t *d, int n)
{
    if (codec == CODEC_MPEG2V || codec == CODEC_MPEG1V) {
        /* an I picture: picture_start_code, 10 bits of reference, 3 bits of type */
        for (int i = find_sc(d, n, 0); i >= 0 && i + 6 <= n; i = find_sc(d, n, i + 3))
            if (d[i + 3] == 0) return (d[i + 5] >> 3 & 7) == 1;
        return false;
    }
    int pos = 0, l;
    const uint8_t *p;
    while ((l = nal_next(d, n, &pos, &p)) >= 0) {
        if (!l) continue;
        int t = nal_type(codec, p);
        if (codec == CODEC_HEVC) { if (t >= 16 && t <= 21) return true; if (t < 16) return false; }
        else { if (t == 5) return true; if (t == 1) return false; }
    }
    return false;
}

bool nal_has_aud(int codec, const uint8_t *d, int n)
{
    int pos = 0;
    const uint8_t *p;
    int l = nal_next(d, n, &pos, &p);
    return l > 0 && is_aud(codec, nal_type(codec, p));
}

/* bit reader over a NAL unit without the emulation prevention bytes */
typedef struct { uint8_t d[512]; int n, pos; } bits;

static void br_init(bits *b, const uint8_t *p, int l)
{
    int z = 0;
    b->n = b->pos = 0;
    for (int i = 0; i < l && b->n < (int)sizeof b->d; i++) {
        if (z >= 2 && p[i] == 3) { z = 0; continue; }
        z = p[i] ? 0 : z + 1;
        b->d[b->n++] = p[i];
    }
}
static uint32_t br(bits *b, int k)
{
    uint32_t v = 0;
    while (k--) {
        int i = b->pos >> 3;
        v = v << 1 | (i < b->n ? (uint32_t)(b->d[i] >> (7 - (b->pos & 7)) & 1) : 0);
        b->pos++;
    }
    return v;
}
/* A picture size that no standard allows comes from damaged data. */
static int size_of(int64_t v) { return v > 0 && v <= 16384 ? (int)v : 0; }

static uint32_t ue(bits *b)
{
    int z = 0;
    while (z < 32 && b->pos < b->n * 8 && !br(b, 1)) z++;
    return z ? (1u << (z & 31)) - 1 + br(b, z) : 0;
}
static int se(bits *b) { uint32_t v = ue(b); return v & 1 ? (int)(v / 2 + 1) : -(int)(v / 2); }
static int64_t uel(bits *b) { return (int64_t)ue(b); }

static void sps_h264(vparam *v)
{
    bits b;
    br_init(&b, v->sps.p, (int)v->sps.len);
    br(&b, 8);
    int prof = (int)br(&b, 8);
    br(&b, 16);
    ue(&b);
    v->chroma = 1; v->depth_l = v->depth_c = 8;
    int sep = 0;
    if (prof == 100 || prof == 110 || prof == 122 || prof == 244 || prof == 44 || prof == 83 || prof == 86 || prof == 118 || prof == 128) {
        v->chroma = (int)(ue(&b) & 3);
        if (v->chroma == 3) sep = (int)br(&b, 1);
        v->depth_l = (int)(ue(&b) & 7) + 8;
        v->depth_c = (int)(ue(&b) & 7) + 8;
        br(&b, 1);
        if (br(&b, 1))
            for (int i = 0; i < (v->chroma == 3 ? 12 : 8); i++) {
                if (!br(&b, 1)) continue;
                int last = 8, next = 8;
                for (int k = 0; k < (i < 6 ? 16 : 64); k++) {
                    if (next) next = (int)(((int64_t)last + se(&b) + 256) & 255);
                    if (next) last = next;
                }
            }
    }
    ue(&b);
    uint32_t poc = ue(&b);
    if (poc == 0) ue(&b);
    else if (poc == 1) {
        br(&b, 1); se(&b); se(&b);
        uint32_t k = ue(&b);
        for (uint32_t i = 0; i < k && i < 256; i++) se(&b);
    }
    ue(&b);
    br(&b, 1);
    int64_t w = (uel(&b) + 1) * 16, h = (uel(&b) + 1) * 16;
    int frame = (int)br(&b, 1);
    if (!frame) { br(&b, 1); h *= 2; }
    br(&b, 1);
    if (br(&b, 1)) {
        int cx = v->chroma == 1 || v->chroma == 2 ? 2 : 1, cy = (v->chroma == 1 ? 2 : 1) * (2 - frame);
        if (sep || !v->chroma) { cx = 1; cy = 2 - frame; }
        int64_t l = uel(&b), r = uel(&b), t = uel(&b), o = uel(&b);
        w -= (l + r) * cx;
        h -= (t + o) * cy;
    }
    v->width = size_of(w);
    v->height = size_of(h);
}

static void sps_hevc(vparam *v)
{
    bits b;
    br_init(&b, v->sps.p, (int)v->sps.len);
    br(&b, 16);
    br(&b, 4);
    int sub = (int)br(&b, 3);
    br(&b, 1);
    v->sublayers = sub + 1;
    for (int i = 0; i < 12; i++) v->ptl[i] = (uint8_t)br(&b, 8);
    int pp[8] = { 0 }, lp[8] = { 0 };
    for (int i = 0; i < sub; i++) { pp[i] = (int)br(&b, 1); lp[i] = (int)br(&b, 1); }
    if (sub) for (int i = sub; i < 8; i++) br(&b, 2);
    for (int i = 0; i < sub; i++) { if (pp[i]) for (int k = 0; k < 11; k++) br(&b, 8); if (lp[i]) br(&b, 8); }
    ue(&b);
    v->chroma = (int)(ue(&b) & 3);
    if (v->chroma == 3) br(&b, 1);
    int64_t w = uel(&b), h = uel(&b);
    if (br(&b, 1)) {
        int cx = v->chroma == 1 || v->chroma == 2 ? 2 : 1, cy = v->chroma == 1 ? 2 : 1;
        int64_t l = uel(&b), r = uel(&b), t = uel(&b), o = uel(&b);
        w -= (l + r) * cx;
        h -= (t + o) * cy;
    }
    v->depth_l = (int)(ue(&b) & 7) + 8;
    v->depth_c = (int)(ue(&b) & 7) + 8;
    v->width = size_of(w);
    v->height = size_of(h);
}

void vparam_free(vparam *v) { buf_free(&v->vps); buf_free(&v->sps); buf_free(&v->pps); memset(v, 0, sizeof *v); }

static void ps_set(vparam *v, buf_t *b, const uint8_t *p, int l)
{
    if (l && (int)b->len == l && !memcmp(b->p, p, (size_t)l)) return;
    b->len = 0;
    buf_put(b, p, (size_t)l);
    v->changed = true;
}

static void vparam_done(vparam *v)
{
    bool had = v->ready;
    v->ready = v->sps.len > 3 && v->pps.len && (v->codec != CODEC_HEVC || v->vps.len);
    if (v->ready && (v->changed || !had)) { if (v->codec == CODEC_HEVC) sps_hevc(v); else sps_h264(v); }
}

void vparam_scan(vparam *v, const uint8_t *d, int n)
{
    int pos = 0, l;
    const uint8_t *p;
    bool sps = false, pps = false, vps = false;
    while ((l = nal_next(d, n, &pos, &p)) >= 0) {
        if (l < 2) continue;
        int t = nal_type(v->codec, p);
        if (v->codec == CODEC_HEVC) {
            if (t == 32 && !vps) { ps_set(v, &v->vps, p, l); vps = true; }
            else if (t == 33 && !sps) { ps_set(v, &v->sps, p, l); sps = true; }
            else if (t == 34 && !pps) { ps_set(v, &v->pps, p, l); pps = true; }
            else if (t < 32) break;
        } else {
            if (t == 7 && !sps) { ps_set(v, &v->sps, p, l); sps = true; }
            else if (t == 8 && !pps) { ps_set(v, &v->pps, p, l); pps = true; }
            else if (t >= 1 && t <= 5) break;
        }
    }
    vparam_done(v);
}

void vparam_config(const vparam *v, buf_t *o)
{
    if (v->codec == CODEC_HEVC) {
        buf_u8(o, 1);
        buf_put(o, v->ptl, 12);
        buf_be16(o, 0xF000);
        buf_u8(o, 0xFC);
        buf_u8(o, 0xFC | (unsigned)(v->chroma & 3));
        buf_u8(o, 0xF8 | (unsigned)((v->depth_l - 8) & 7));
        buf_u8(o, 0xF8 | (unsigned)((v->depth_c - 8) & 7));
        buf_be16(o, 0);
        buf_u8(o, (unsigned)(v->sublayers & 7) << 3 | 4 | 3);
        buf_u8(o, 3);
        const buf_t *b[3] = { &v->vps, &v->sps, &v->pps };
        for (int i = 0; i < 3; i++) {
            buf_u8(o, 0x80 | (unsigned)(32 + i));
            buf_be16(o, 1);
            buf_be16(o, (unsigned)b[i]->len);
            buf_put(o, b[i]->p, b[i]->len);
        }
        return;
    }
    buf_u8(o, 1);
    buf_put(o, v->sps.p + 1, 3);
    buf_u8(o, 0xFF);
    buf_u8(o, 0xE1);
    buf_be16(o, (unsigned)v->sps.len);
    buf_put(o, v->sps.p, v->sps.len);
    buf_u8(o, 1);
    buf_be16(o, (unsigned)v->pps.len);
    buf_put(o, v->pps.p, v->pps.len);
    int prof = v->sps.p[1];
    if (prof == 100 || prof == 110 || prof == 122 || prof == 144) {
        buf_u8(o, 0xFC | (unsigned)(v->chroma & 3));
        buf_u8(o, 0xF8 | (unsigned)((v->depth_l - 8) & 7));
        buf_u8(o, 0xF8 | (unsigned)((v->depth_c - 8) & 7));
        buf_u8(o, 0);
    }
}

bool vparam_from_config(vparam *v, int codec, const uint8_t *c, int n, int *ls)
{
    v->codec = codec;
    if (codec == CODEC_HEVC) {
        if (n < 23) return false;
        *ls = (c[21] & 3) + 1;
        int o = 23;
        for (int i = 0; i < c[22]; i++) {
            if (o + 3 > n) return false;
            int t = c[o] & 63, k = (int)rd16(c + o + 1);
            o += 3;
            for (int j = 0; j < k; j++) {
                if (o + 2 > n) return false;
                int l = (int)rd16(c + o);
                o += 2;
                if (o + l > n) return false;
                buf_t *b = t == 32 ? &v->vps : t == 33 ? &v->sps : t == 34 ? &v->pps : NULL;
                if (b && !j) ps_set(v, b, c + o, l);
                o += l;
            }
        }
    } else {
        if (n < 7) return false;
        *ls = (c[4] & 3) + 1;
        int o = 6;
        for (int k = 0; k < 2; k++) {
            int cnt;
            if (!k) cnt = c[5] & 31;
            else { if (o >= n) break; cnt = c[o++]; }
            for (int i = 0; i < cnt; i++) {
                if (o + 2 > n) return false;
                int l = (int)rd16(c + o);
                o += 2;
                if (o + l > n) return false;
                if (!i) ps_set(v, k ? &v->pps : &v->sps, c + o, l);
                o += l;
            }
        }
    }
    vparam_done(v);
    return v->ready;
}

void vparam_annexb(const vparam *v, buf_t *o)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    const buf_t *b[3] = { &v->vps, &v->sps, &v->pps };
    for (int i = 0; i < 3; i++) if (b[i]->len) { buf_put(o, sc, 4); buf_put(o, b[i]->p, b[i]->len); }
}

void vparam_codec_string(const vparam *v, char *out, size_t cap)
{
    if (v->codec == CODEC_HEVC) {
        uint32_t c = rd32(v->ptl + 1), r = 0;
        for (int i = 0; i < 32; i++) r |= (c >> i & 1) << (31 - i);
        int n = snprintf(out, cap, "hvc1.%s%d.%X.%c%d", (v->ptl[0] >> 6) == 1 ? "A" : (v->ptl[0] >> 6) == 2 ? "B" : (v->ptl[0] >> 6) == 3 ? "C" : "",
                         v->ptl[0] & 31, r, v->ptl[0] & 0x20 ? 'H' : 'L', v->ptl[11]);
        int last = 5;
        while (last >= 0 && !v->ptl[5 + last]) last--;
        for (int i = 0; i <= last && n > 0 && (size_t)n < cap; i++) n += snprintf(out + n, cap - (size_t)n, ".%X", v->ptl[5 + i]);
        return;
    }
    snprintf(out, cap, "avc1.%02X%02X%02X", v->sps.p[1], v->sps.p[2], v->sps.p[3]);
}

/* ----------------------------------------------------------------- audio */

static const int aac_rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };

static bool mpa_parse(const uint8_t *d, int n, aframe *f)
{
    static const uint16_t br1[2][3][15] = {
        { { 0,32,64,96,128,160,192,224,256,288,320,352,384,416,448 }, { 0,32,48,56,64,80,96,112,128,160,192,224,256,320,384 }, { 0,32,40,48,56,64,80,96,112,128,160,192,224,256,320 } },
        { { 0,32,48,56,64,80,96,112,128,144,160,176,192,224,256 }, { 0,8,16,24,32,40,48,56,64,80,96,112,128,144,160 }, { 0,8,16,24,32,40,48,56,64,80,96,112,128,144,160 } } };
    static const int sr[3] = { 44100, 48000, 32000 };
    if (n < 4 || d[0] != 0xFF || (d[1] & 0xE0) != 0xE0) return false;
    int ver = d[1] >> 3 & 3, layer = 4 - (d[1] >> 1 & 3), bi = d[2] >> 4, si = d[2] >> 2 & 3, pad = d[2] >> 1 & 1;
    if (ver == 1 || layer == 4 || bi == 0 || bi == 15 || si == 3) return false;
    int lsf = ver != 3, rate = sr[si] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2), kb = br1[lsf][layer - 1][bi];
    f->rate = rate;
    f->channels = d[3] >> 6 == 3 ? 1 : 2;
    f->aot = layer;
    f->samples = layer == 1 ? 384 : layer == 3 && lsf ? 576 : 1152;
    f->size = layer == 1 ? (12 * kb * 1000 / rate + pad) * 4 : (layer == 3 && lsf ? 72 : 144) * kb * 1000 / rate + pad;
    return true;
}

static bool ac3_parse(const uint8_t *d, int n, aframe *f)
{
    static const uint16_t kbps[19] = { 32,40,48,56,64,80,96,112,128,160,192,224,256,320,384,448,512,576,640 };
    static const int sr[3] = { 48000, 44100, 32000 };
    static const uint8_t ch[8] = { 2, 1, 2, 3, 3, 4, 4, 5 }, blk[4] = { 1, 2, 3, 6 };
    if (n < 8 || d[0] != 0x0B || d[1] != 0x77) return false;
    f->bsid = d[5] >> 3;
    if (f->bsid <= 10) {
        int c = d[4] >> 6, fc = d[4] & 63;
        if (c == 3 || fc > 37) return false;
        f->codec = CODEC_AC3;
        f->fscod = c;
        f->brc = fc >> 1;
        f->bsmod = d[5] & 7;
        f->acmod = d[6] >> 5;
        int sh = 4;
        if ((f->acmod & 1) && f->acmod != 1) sh -= 2;
        if (f->acmod & 4) sh -= 2;
        if (f->acmod == 2) sh -= 2;
        f->lfe = sh >= 0 ? d[6] >> sh & 1 : 0;
        f->rate = sr[c];
        int kb = kbps[fc >> 1];
        f->size = c == 0 ? kb * 4 : c == 2 ? kb * 6 : 2 * (kb * 1000 * 96 / 44100 + (fc & 1));
        f->samples = 1536;
    } else if (f->bsid <= 16) {
        f->codec = CODEC_EAC3;
        f->size = (((d[2] & 7) << 8 | d[3]) + 1) * 2;
        int c = d[4] >> 6;
        if (c == 3) { if ((d[4] >> 4 & 3) == 3) return false; f->rate = sr[d[4] >> 4 & 3] / 2; f->samples = 1536; }
        else { f->rate = sr[c]; f->samples = 256 * blk[d[4] >> 4 & 3]; }
        f->fscod = c;
        f->acmod = d[4] >> 1 & 7;
        f->lfe = d[4] & 1;
        if ((d[2] >> 6) == 1) f->samples = 0; /* a dependent substream extends the frame before it */
    } else return false;
    f->channels = ch[f->acmod] + f->lfe;
    return true;
}

bool aframe_parse(int codec, const uint8_t *d, int n, aframe *f)
{
    memset(f, 0, sizeof *f);
    f->codec = codec;
    switch (codec) {
    case CODEC_AAC:
        if (n < 7 || d[0] != 0xFF || (d[1] & 0xF6) != 0xF0) return false;
        f->hdr = d[1] & 1 ? 7 : 9;
        f->aot = (d[2] >> 6) + 1;
        f->rate_idx = d[2] >> 2 & 15;
        if (f->rate_idx > 12) return false;
        f->rate = aac_rates[f->rate_idx];
        f->channels = (d[2] & 1) << 2 | d[3] >> 6;
        f->size = (d[3] & 3) << 11 | d[4] << 3 | d[5] >> 5;
        f->samples = 1024 * ((d[6] & 3) + 1);
        return f->size > f->hdr;
    case CODEC_MPA: return mpa_parse(d, n, f);
    case CODEC_AC3: case CODEC_EAC3: return ac3_parse(d, n, f);
    default: return false;
    }
}

void aac_asc(const aframe *f, uint8_t o[2])
{
    int c = f->channels == 8 ? 7 : f->channels;
    wr16(o, (unsigned)f->aot << 11 | (unsigned)f->rate_idx << 7 | (unsigned)c << 3);
}

bool aac_parse_asc(const uint8_t *d, int n, aframe *f)
{
    memset(f, 0, sizeof *f);
    f->codec = CODEC_AAC;
    if (n < 2) return false;
    bits b;
    br_init(&b, d, 0);
    memcpy(b.d, d, (size_t)TSR_MIN(n, 64));
    b.n = TSR_MIN(n, 64);
    f->aot = (int)br(&b, 5);
    if (f->aot == 31) f->aot = 32 + (int)br(&b, 6);
    f->rate_idx = (int)br(&b, 4);
    f->rate = f->rate_idx == 15 ? (int)br(&b, 24) : f->rate_idx < 13 ? aac_rates[f->rate_idx] : 0;
    f->channels = (int)br(&b, 4);
    if (f->aot == 5 || f->aot == 29) { /* explicit SBR: ADTS carries the core codec */
        int x = (int)br(&b, 4);
        if (x == 15) br(&b, 24);
        f->aot = (int)br(&b, 5);
    }
    if (f->rate_idx == 15) for (int i = 0; i < 13; i++) if (aac_rates[i] == f->rate) f->rate_idx = i;
    f->samples = 1024;
    f->hdr = 7;
    return f->rate_idx < 13 && f->rate > 0 && f->aot >= 1 && f->aot <= 4;
}

void aac_adts(const aframe *f, int payload, uint8_t o[7])
{
    int l = payload + 7, c = f->channels == 8 ? 7 : f->channels;
    o[0] = 0xFF; o[1] = 0xF1;
    o[2] = (uint8_t)((f->aot - 1) << 6 | f->rate_idx << 2 | c >> 2);
    o[3] = (uint8_t)((c & 3) << 6 | l >> 11);
    o[4] = (uint8_t)(l >> 3);
    o[5] = (uint8_t)((l & 7) << 5 | 0x1F);
    o[6] = 0xFC;
}

void aframe_codec_string(const aframe *f, char *out, size_t cap)
{
    switch (f->codec) {
    case CODEC_AAC: snprintf(out, cap, "mp4a.40.%d", f->aot); break;
    case CODEC_MPA: snprintf(out, cap, "mp4a.%s", f->rate < 32000 ? "69" : "6B"); break;
    case CODEC_AC3: snprintf(out, cap, "ac-3"); break;
    case CODEC_EAC3: snprintf(out, cap, "ec-3"); break;
    default: if (cap) *out = 0;
    }
}
