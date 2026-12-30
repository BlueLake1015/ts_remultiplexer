#include "mp4.h"
#include <stdlib.h>
#include <string.h>

/* --------------------------------------------------------------- writing */

static size_t box(buf_t *b, const char *type) { size_t at = b->len; buf_be32(b, 0); buf_put(b, type, 4); return at; }
static size_t fbox(buf_t *b, const char *type, int ver, unsigned flags) { size_t at = box(b, type); buf_u8(b, (unsigned)ver); buf_be24(b, flags); return at; }
static void end(buf_t *b, size_t at) { wr32(b->p + at, (uint32_t)(b->len - at)); }
static void zero(buf_t *b, size_t n) { memset(buf_reserve(b, n), 0, n); b->len += n; }
static void matrix(buf_t *b) { static const uint32_t m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 }; for (int i = 0; i < 9; i++) buf_be32(b, m[i]); }

static void esds(buf_t *b, const mp4_track *t)
{
    uint8_t asc[2];
    int sl = t->codec == CODEC_AAC ? 2 : 0;
    if (sl) aac_asc(&t->a, asc);
    size_t e = fbox(b, "esds", 0, 0);
    buf_u8(b, 3); buf_u8(b, (unsigned)(3 + 2 + 13 + (sl ? 2 + sl : 0) + 3)); buf_be16(b, 1); buf_u8(b, 0);
    buf_u8(b, 4); buf_u8(b, (unsigned)(13 + (sl ? 2 + sl : 0)));
    buf_u8(b, t->codec == CODEC_AAC ? 0x40 : t->a.rate < 32000 ? 0x69 : 0x6B);
    buf_u8(b, 0x15); buf_be24(b, 0); buf_be32(b, 0); buf_be32(b, 0);
    if (sl) { buf_u8(b, 5); buf_u8(b, (unsigned)sl); buf_put(b, asc, (size_t)sl); }
    buf_u8(b, 6); buf_u8(b, 1); buf_u8(b, 2);
    end(b, e);
}

void mp4_init(const mp4_track *t, buf_t *b)
{
    bool video = codec_is_video(t->codec);
    size_t a = box(b, "ftyp");
    buf_puts(b, "iso6"); buf_be32(b, 1); buf_puts(b, "iso6cmfcdashmp41");
    end(b, a);
    size_t moov = box(b, "moov");
    a = fbox(b, "mvhd", 0, 0);
    zero(b, 8); buf_be32(b, 90000); buf_be32(b, 0); buf_be32(b, 0x10000); buf_be16(b, 0x100); zero(b, 10); matrix(b); zero(b, 24); buf_be32(b, 2);
    end(b, a);
    size_t trak = box(b, "trak");
    a = fbox(b, "tkhd", 0, 7);
    zero(b, 8); buf_be32(b, 1); zero(b, 4); buf_be32(b, 0); zero(b, 8); buf_be16(b, 0); buf_be16(b, 0); buf_be16(b, video ? 0 : 0x100); buf_be16(b, 0);
    matrix(b);
    buf_be32(b, video ? (uint32_t)t->v->width << 16 : 0); buf_be32(b, video ? (uint32_t)t->v->height << 16 : 0);
    end(b, a);
    size_t mdia = box(b, "mdia");
    a = fbox(b, "mdhd", 0, 0);
    const char *l = strlen(t->lang) == 3 ? t->lang : "und";
    zero(b, 8); buf_be32(b, 90000); buf_be32(b, 0);
    buf_be16(b, (unsigned)((l[0] | 32) - 0x60) << 10 | (unsigned)((l[1] | 32) - 0x60) << 5 | (unsigned)((l[2] | 32) - 0x60));
    buf_be16(b, 0);
    end(b, a);
    a = fbox(b, "hdlr", 0, 0);
    zero(b, 4); buf_puts(b, video ? "vide" : "soun"); zero(b, 12); buf_puts(b, video ? "Video" : "Audio"); buf_u8(b, 0);
    end(b, a);
    size_t minf = box(b, "minf");
    if (video) { a = fbox(b, "vmhd", 0, 1); zero(b, 8); } else { a = fbox(b, "smhd", 0, 0); zero(b, 4); }
    end(b, a);
    size_t dinf = box(b, "dinf"), dref = fbox(b, "dref", 0, 0);
    buf_be32(b, 1); a = fbox(b, "url ", 0, 1); end(b, a); end(b, dref); end(b, dinf);
    size_t stbl = box(b, "stbl"), stsd = fbox(b, "stsd", 0, 0);
    buf_be32(b, 1);
    if (video) {
        a = box(b, t->codec == CODEC_HEVC ? "hvc1" : "avc1");
        zero(b, 6); buf_be16(b, 1); zero(b, 16);
        buf_be16(b, (unsigned)t->v->width); buf_be16(b, (unsigned)t->v->height);
        buf_be32(b, 0x480000); buf_be32(b, 0x480000); zero(b, 4); buf_be16(b, 1); zero(b, 32); buf_be16(b, 0x18); buf_be16(b, 0xFFFF);
        size_t c = box(b, t->codec == CODEC_HEVC ? "hvcC" : "avcC");
        vparam_config(t->v, b);
        end(b, c);
        end(b, a);
    } else {
        a = box(b, t->codec == CODEC_AC3 ? "ac-3" : t->codec == CODEC_EAC3 ? "ec-3" : "mp4a");
        zero(b, 6); buf_be16(b, 1); zero(b, 8);
        buf_be16(b, (unsigned)t->a.channels); buf_be16(b, 16); zero(b, 4); buf_be32(b, (uint32_t)t->a.rate << 16);
        if (t->codec == CODEC_AC3) {
            size_t c = box(b, "dac3");
            buf_be24(b, (unsigned)t->a.fscod << 22 | (unsigned)t->a.bsid << 17 | (unsigned)t->a.bsmod << 14 | (unsigned)t->a.acmod << 11 | (unsigned)t->a.lfe << 10 | (unsigned)t->a.brc << 5);
            end(b, c);
        } else if (t->codec == CODEC_EAC3) {
            size_t c = box(b, "dec3");
            int kbps = t->a.samples ? (int)((int64_t)t->a.size * 8 * t->a.rate / t->a.samples / 1000) : 0;
            buf_be16(b, (unsigned)(kbps & 0x1fff) << 3);
            buf_be24(b, (unsigned)t->a.fscod << 22 | (unsigned)t->a.bsid << 17 | (unsigned)t->a.acmod << 9 | (unsigned)t->a.lfe << 8);
            end(b, c);
        } else esds(b, t);
        end(b, a);
    }
    end(b, stsd);
    a = fbox(b, "stts", 0, 0); buf_be32(b, 0); end(b, a);
    a = fbox(b, "stsc", 0, 0); buf_be32(b, 0); end(b, a);
    a = fbox(b, "stsz", 0, 0); buf_be32(b, 0); buf_be32(b, 0); end(b, a);
    a = fbox(b, "stco", 0, 0); buf_be32(b, 0); end(b, a);
    end(b, stbl); end(b, minf); end(b, mdia); end(b, trak);
    size_t mvex = box(b, "mvex");
    a = fbox(b, "trex", 0, 0);
    buf_be32(b, 1); buf_be32(b, 1); buf_be32(b, 0); buf_be32(b, 0); buf_be32(b, 0);
    end(b, a);
    end(b, mvex);
    end(b, moov);
}

void mp4_fragment(uint32_t seq, int64_t base, const mp4_sample *s, int n, const uint8_t *data, size_t len, buf_t *b)
{
    size_t a = box(b, "styp");
    buf_puts(b, "msdh"); buf_be32(b, 0); buf_puts(b, "msdhmsixcmfc");
    end(b, a);
    size_t moof = box(b, "moof");
    a = fbox(b, "mfhd", 0, 0); buf_be32(b, seq); end(b, a);
    size_t traf = box(b, "traf");
    a = fbox(b, "tfhd", 0, 0x020000); buf_be32(b, 1); end(b, a);
    a = fbox(b, "tfdt", 1, 0); buf_be64(b, (uint64_t)base); end(b, a);
    a = fbox(b, "trun", 1, 0x000F01);
    buf_be32(b, (uint32_t)n);
    size_t off = b->len;
    buf_be32(b, 0);
    for (int i = 0; i < n; i++) {
        buf_be32(b, (uint32_t)s[i].dur);
        buf_be32(b, (uint32_t)s[i].size);
        buf_be32(b, s[i].key ? 0x02000000 : 0x01010000);
        buf_be32(b, (uint32_t)s[i].cts);
    }
    end(b, a);
    end(b, traf);
    end(b, moof);
    wr32(b->p + off, (uint32_t)(b->len - moof + 8));
    buf_be32(b, (uint32_t)(len + 8));
    buf_puts(b, "mdat");
    buf_put(b, data, len);
}

/* --------------------------------------------------------------- reading */

typedef struct { const uint8_t *d; size_t n; } span;

/* Iterates over boxes. Returns false at the end. */
static bool next_box(span *s, char type[5], span *body)
{
    if (s->n < 8) return false;
    uint64_t l = rd32(s->d);
    size_t h = 8;
    memcpy(type, s->d + 4, 4);
    type[4] = 0;
    if (l == 1) { if (s->n < 16) return false; l = rd64(s->d + 8); h = 16; }
    else if (l == 0) l = s->n;
    if (l < h || l > s->n) return false;
    body->d = s->d + h; body->n = (size_t)l - h;
    s->d += l; s->n -= (size_t)l;
    return true;
}

static bool find(span s, const char *type, span *body)
{
    char t[5];
    while (next_box(&s, t, body)) if (!strcmp(t, type)) return true;
    return false;
}

void mp4_in_free(mp4_in *m) { for (int i = 0; i < m->n; i++) vparam_free(&m->t[i].v); memset(m, 0, sizeof *m); }

static bool read_esds(span b, mp4_in_track *t)
{
    /* descriptors: tag, length in 7-bit groups */
    size_t o = 4;
    while (o + 2 < b.n) {
        int tag = b.d[o++];
        size_t l = 0;
        for (int i = 0; i < 4 && o < b.n; i++) { uint8_t c = b.d[o++]; l = l << 7 | (c & 127); if (!(c & 128)) break; }
        if (tag == 3) { if (o + 3 > b.n) return false; int fl = b.d[o + 2]; o += 3; if (fl & 0x80) o += 2; if (fl & 0x40) return false; if (fl & 0x20) o += 2; }
        else if (tag == 4) {
            if (o + 13 > b.n) return false;
            int oti = b.d[o];
            if (oti == 0x69 || oti == 0x6B) { t->codec = CODEC_MPA; return true; }
            if (oti == 0xA5) { t->codec = CODEC_AC3; return true; }
            if (oti == 0xA6) { t->codec = CODEC_EAC3; return true; }
            if (oti != 0x40 && (oti < 0x66 || oti > 0x68)) return false;
            o += 13;
        } else if (tag == 5) {
            if (o + l > b.n || !aac_parse_asc(b.d + o, (int)l, &t->a)) return false;
            t->codec = CODEC_AAC;
            return true;
        } else o += l;
    }
    return false;
}

static void read_entry(mp4_in *m, mp4_in_track *t, const char *type, span b)
{
    span c;
    char name[5];
    x_strlcpy(name, type, sizeof name);
    bool video = !strncmp(type, "avc", 3) || !strncmp(type, "hvc", 3) || !strncmp(type, "hev", 3) || !strcmp(type, "encv") || !strncmp(type, "dv", 2);
    if (!strncmp(type, "enc", 3)) m->encrypted = true;
    if (video) {
        if (b.n < 78) return;
        span k = { b.d + 78, b.n - 78 };
        if (find(k, "avcC", &c)) { if (vparam_from_config(&t->v, CODEC_H264, c.d, (int)c.n, &t->ls)) t->codec = CODEC_H264; }
        else if (find(k, "hvcC", &c)) { if (vparam_from_config(&t->v, CODEC_HEVC, c.d, (int)c.n, &t->ls)) t->codec = CODEC_HEVC; }
        return;
    }
    if (b.n < 28) return;
    int ver = (int)rd16(b.d + 8);
    size_t skip = ver == 1 ? 44 : ver == 2 ? 64 : 28;
    if (b.n < skip) return;
    span k = { b.d + skip, b.n - skip };
    if (!strcmp(name, "ac-3")) t->codec = CODEC_AC3;
    else if (!strcmp(name, "ec-3")) t->codec = CODEC_EAC3;
    else if (!strcmp(name, ".mp3")) t->codec = CODEC_MPA;
    else if (find(k, "esds", &c)) read_esds(c, t);
}

bool mp4_in_init(mp4_in *m, const uint8_t *d, size_t n)
{
    mp4_in_free(m);
    span f = { d, n }, moov, b, c, x;
    char ty[5];
    if (!find(f, "moov", &moov)) return false;
    span it = moov;
    while (next_box(&it, ty, &b)) {
        if (strcmp(ty, "trak") || m->n == ARRAY_LEN(m->t)) continue;
        mp4_in_track *t = &m->t[m->n];
        memset(t, 0, sizeof *t);
        if (!find(b, "tkhd", &c) || c.n < 24) continue;
        t->id = (int)rd32(c.d + (c.d[0] ? 20 : 12));
        if (!find(b, "mdia", &x) || !find(x, "mdhd", &c) || c.n < 24) continue;
        t->scale = rd32(c.d + (c.d[0] ? 20 : 12));
        size_t lo = c.d[0] ? 32 : 20;
        if (c.n >= lo + 2) {
            unsigned l = rd16(c.d + lo);
            for (int i = 0; i < 3; i++) t->lang[i] = (char)((l >> (10 - 5 * i) & 31) + 0x60);
            if (!strcmp(t->lang, "und")) t->lang[0] = 0;
        }
        if (!find(x, "minf", &c) || !find(c, "stbl", &x) || !find(x, "stsd", &c) || c.n < 8) continue;
        span e = { c.d + 8, c.n - 8 };
        if (!t->scale || !next_box(&e, ty, &x)) continue;
        read_entry(m, t, ty, x);
        if (t->codec) m->n++;
        else vparam_free(&t->v);
    }
    if (find(moov, "mvex", &b)) {
        it = b;
        while (next_box(&it, ty, &c)) {
            if (strcmp(ty, "trex") || c.n < 24) continue;
            for (int i = 0; i < m->n; i++) if (m->t[i].id == (int)rd32(c.d + 4)) {
                m->t[i].def_dur = rd32(c.d + 12); m->t[i].def_size = rd32(c.d + 16); m->t[i].def_flags = rd32(c.d + 20);
            }
        }
    }
    return m->n > 0;
}

void mp4_frames_free(mp4_frames *f) { free(f->f); buf_free(&f->data); memset(f, 0, sizeof *f); }

static void add_frame(mp4_frames *o, mp4_in_track *t, int idx, int64_t dts, int64_t cts, bool key, const uint8_t *d, size_t n)
{
    size_t at = o->data.len;
    if (codec_is_video(t->codec)) {
        if (key) vparam_annexb(&t->v, &o->data);
        if (!len_to_annexb(d, (int)n, t->ls, &o->data)) { o->data.len = at; return; }
        if (!key) key = nal_is_key(t->codec, o->data.p + at, (int)(o->data.len - at));
    } else {
        if (t->codec == CODEC_AAC) { uint8_t h[7]; aac_adts(&t->a, (int)n, h); buf_put(&o->data, h, 7); }
        buf_put(&o->data, d, n);
        key = true;
    }
    if (o->n == o->cap) { o->cap = o->cap ? o->cap * 2 : 256; o->f = x_realloc(o->f, (size_t)o->cap * sizeof *o->f); }
    mp4_frame *f = &o->f[o->n++];
    f->track = idx; f->key = key; f->off = at; f->len = (int)(o->data.len - at);
    f->dts = dts / t->scale * 90000 + dts % t->scale * 90000 / t->scale;
    f->pts = f->dts + cts * 90000 / (int64_t)t->scale;
}

bool mp4_in_segment(mp4_in *m, const uint8_t *d, size_t n, mp4_frames *out)
{
    span it = { d, n }, b, c;
    char ty[5];
    bool any = false;
    const uint8_t *at = d;
    while (next_box(&it, ty, &b)) {
        const uint8_t *moof = at;
        at = it.d;
        if (strcmp(ty, "moof")) continue;
        span k = b, traf;
        char t2[5];
        while (next_box(&k, t2, &traf)) {
            if (strcmp(t2, "traf") || !find(traf, "tfhd", &c) || c.n < 8) continue;
            unsigned fl = rd24(c.d + 1);
            int id = (int)rd32(c.d + 4), idx = -1;
            for (int i = 0; i < m->n; i++) if (m->t[i].id == id) idx = i;
            if (idx < 0) continue;
            mp4_in_track *t = &m->t[idx];
            const uint8_t *base = moof, *p = c.d + 8, *pe = c.d + c.n;
            uint32_t dur = t->def_dur, size = t->def_size, flags = t->def_flags;
            if (fl & 1) { if (pe - p < 8) continue; uint64_t o = rd64(p); p += 8; if (o > n) continue; base = d + o; }
            if (fl & 2) p += 4;
            if (fl & 8) { if (pe - p < 4) continue; dur = rd32(p); p += 4; }
            if (fl & 0x10) { if (pe - p < 4) continue; size = rd32(p); p += 4; }
            if (fl & 0x20) { if (pe - p < 4) continue; flags = rd32(p); }
            int64_t dts = 0;
            if (find(traf, "tfdt", &c) && c.n >= 8) dts = c.d[0] ? (c.n >= 12 ? (int64_t)rd64(c.d + 4) : 0) : (int64_t)rd32(c.d + 4);
            span q = traf, tr;
            char t3[5];
            const uint8_t *pos = NULL;
            while (next_box(&q, t3, &tr)) {
                if (strcmp(t3, "trun") || tr.n < 8) continue;
                unsigned tf = rd24(tr.d + 1);
                uint32_t cnt = rd32(tr.d + 4);
                const uint8_t *r = tr.d + 8, *re = tr.d + tr.n;
                if (tf & 1) { if (re - r < 4) break; int32_t o = (int32_t)rd32(r); r += 4; if (o > (int64_t)(d + n - base) || o < d - base) break; pos = base + o; }
                if (!pos) break;
                uint32_t first = flags;
                bool has_first = tf & 4;
                if (has_first) { if (re - r < 4) break; first = rd32(r); r += 4; }
                int per = ((tf >> 8 & 1) + (tf >> 9 & 1) + (tf >> 10 & 1) + (tf >> 11 & 1)) * 4;
                for (uint32_t i = 0; i < cnt; i++) {
                    if (re - r < per) break;
                    uint32_t sd = dur, sz = size, sf = has_first && !i ? first : flags;
                    int64_t cts = 0;
                    if (tf & 0x100) { sd = rd32(r); r += 4; }
                    if (tf & 0x200) { sz = rd32(r); r += 4; }
                    if (tf & 0x400) { sf = rd32(r); r += 4; }
                    if (tf & 0x800) { cts = tr.d[0] ? (int32_t)rd32(r) : (int64_t)rd32(r); r += 4; }
                    if (sz > (size_t)(d + n - pos)) break;
                    add_frame(out, t, idx, dts, cts, !(sf & 0x10000), pos, sz);
                    any = true;
                    pos += sz;
                    dts += sd;
                }
            }
        }
    }
    return any;
}
