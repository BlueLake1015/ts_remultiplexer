#include "ts.h"

#include <stdlib.h>
#include <string.h>

int ts_payload_off(const uint8_t *p)
{
    if (!ts_has_payload(p)) return TS_SIZE;
    if (!ts_has_af(p)) return 4;
    int o = 5 + p[4];
    return o > TS_SIZE ? TS_SIZE : o;
}

int64_t ts_pcr(const uint8_t *p)
{
    int64_t base = (int64_t)rd32(p + 6) << 1 | p[10] >> 7;
    return base * 300 + ((p[10] & 1) << 8 | p[11]);
}

void ts_set_pcr(uint8_t *p, int64_t pcr)
{
    pcr %= PCR_WRAP;
    if (pcr < 0) pcr += PCR_WRAP;
    int64_t base = pcr / 300;
    int ext = (int)(pcr % 300);
    wr32(p + 6, (uint32_t)(base >> 1));
    p[10] = (uint8_t)((base & 1) << 7 | 0x7e | ext >> 8);
    p[11] = (uint8_t)ext;
}

void ts_null(uint8_t *p)
{
    memset(p, 0xff, TS_SIZE);
    p[0] = 0x47; p[1] = 0x1f; p[2] = 0xff; p[3] = 0x10;
}

void ts_pcr_only(uint8_t *p, int pid, int cc, int64_t pcr, bool disc)
{
    memset(p, 0xff, TS_SIZE);
    p[0] = 0x47; p[1] = (uint8_t)(pid >> 8 & 0x1f); p[2] = (uint8_t)pid;
    p[3] = (uint8_t)(0x20 | (cc & 15));
    p[4] = 183;
    p[5] = disc ? 0x90 : 0x10;
    ts_set_pcr(p, pcr);
}

static int64_t pes_ts(const uint8_t *p)
{
    return (int64_t)(p[0] >> 1 & 7) << 30 | (int64_t)(rd16(p + 1) >> 1) << 15 | rd16(p + 3) >> 1;
}

void pes_put_ts(uint8_t *p, int marker, int64_t ts)
{
    ts &= PTS_WRAP - 1;
    p[0] = (uint8_t)(marker << 4 | (ts >> 30 & 7) << 1 | 1);
    wr16(p + 1, (unsigned)(ts >> 15 & 0x7fff) << 1 | 1);
    wr16(p + 3, (unsigned)(ts & 0x7fff) << 1 | 1);
}

bool pes_parse(const uint8_t *d, int n, pes_hdr *h)
{
    memset(h, 0, sizeof *h);
    h->pts = h->dts = -1;
    if (n < 6 || d[0] || d[1] || d[2] != 1) return false;
    h->stream_id = d[3];
    h->pes_len = (int)rd16(d + 4);
    h->hdr_len = 6;
    int s = d[3];
    if (s == 0xBC || s == 0xBE || s == 0xBF || s == 0xF0 || s == 0xF1 || s == 0xF2 || s == 0xF8 || s == 0xFF) return true;
    if (n < 9 || (d[6] & 0xC0) != 0x80) return false;
    h->aligned = d[6] & 4;
    h->hdr_len = 9 + d[8];
    if ((d[7] & 0x80) && d[8] >= 5 && n >= 14) h->pts = pes_ts(d + 9);
    if ((d[7] & 0xC0) == 0xC0 && d[8] >= 10 && n >= 19) h->dts = pes_ts(d + 14);
    return true;
}

/* -------------------------------------------------------------- sections */

void sect_reset(sect_asm *a) { a->len = 0; a->cc = -1; a->on = false; }

static void sect_data(sect_asm *a, int pid, const uint8_t *d, int n, sect_cb cb, void *ctx)
{
    while (n > 0) {
        if (!a->len && *d == 0xff) { a->on = false; return; } /* stuffing until the next unit start */
        int want = a->len < 3 ? 3 : sec_len(a->buf);
        if (want > SEC_MAX) { a->on = false; a->len = 0; return; }
        int k = TSR_MIN(want - a->len, n);
        memcpy(a->buf + a->len, d, (size_t)k);
        a->len += k; d += k; n -= k;
        if (a->len == 3 && want == 3 && sec_len(a->buf) > 3) continue;
        if (a->len >= 3 && a->len == sec_len(a->buf)) {
            cb(ctx, pid, a->buf, a->len);
            a->len = 0;
        }
    }
}

void sect_push(sect_asm *a, const uint8_t *p, sect_cb cb, void *ctx)
{
    if (!ts_has_payload(p) || ts_tei(p) || ts_scr(p)) return;
    int cc = ts_cc(p), pid = ts_pid(p);
    if (a->cc >= 0) {
        if (cc == a->cc) return; /* duplicate */
        if (cc != ((a->cc + 1) & 15) && !ts_discontinuity(p)) { a->on = false; a->len = 0; }
    }
    a->cc = cc;
    int o = ts_payload_off(p);
    if (o >= TS_SIZE) return;
    const uint8_t *d = p + o;
    int n = TS_SIZE - o;
    if (ts_pusi(p)) {
        int ptr = d[0];
        d++; n--;
        if (ptr > n) { a->on = false; a->len = 0; return; }
        if (a->on && a->len) sect_data(a, pid, d, ptr, cb, ctx);
        a->len = 0;
        a->on = true;
        sect_data(a, pid, d + ptr, n - ptr, cb, ctx);
    } else if (a->on) sect_data(a, pid, d, n, cb, ctx);
}

int sec_build(uint8_t *o, int tid, int ext, int ver, int num, int last, const uint8_t *body, int n, bool dvb)
{
    int len = 5 + n + 4;
    if (len + 3 > SEC_MAX) return -1;
    o[0] = (uint8_t)tid;
    o[1] = (uint8_t)((dvb ? 0xf0 : 0xb0) | len >> 8);
    o[2] = (uint8_t)len;
    wr16(o + 3, (unsigned)ext);
    o[5] = (uint8_t)(0xc1 | (ver & 31) << 1);
    o[6] = (uint8_t)num;
    o[7] = (uint8_t)last;
    if (n) memcpy(o + 8, body, (size_t)n);
    wr32(o + 8 + n, crc32_mpeg(o, (size_t)(8 + n)));
    return len + 3;
}

/* TDT, RST, ST and DIT have no CRC; TOT has one although it is a short section. */
bool sec_has_crc(const uint8_t *s) { return (s[1] & 0x80) || s[0] == 0x73; }
bool sec_crc_ok(const uint8_t *s, int len) { return !sec_has_crc(s) || (len >= 7 && crc32_mpeg(s, (size_t)len) == 0); }

void sec_packetize(buf_t *b, int pid, const uint8_t *s, int len)
{
    for (int off = 0; off < len;) {
        uint8_t *p = buf_reserve(b, TS_SIZE);
        int h = 4;
        p[0] = 0x47;
        p[1] = (uint8_t)((off ? 0 : 0x40) | (pid >> 8 & 0x1f));
        p[2] = (uint8_t)pid;
        p[3] = 0x10;
        if (!off) p[h++] = 0;
        int k = TSR_MIN(TS_SIZE - h, len - off);
        memcpy(p + h, s + off, (size_t)k);
        memset(p + h + k, 0xff, (size_t)(TS_SIZE - h - k));
        off += k;
        b->len += TS_SIZE;
    }
}

/* ----------------------------------------------------------- descriptors */

const uint8_t *desc_find(const uint8_t *d, int n, int tag, const uint8_t *after)
{
    DESC_EACH(p, d, n) if ((!after || p > after) && p[0] == tag) return p;
    return NULL;
}

/* ISO 6937: the letters above 0xA0 that differ from Latin-1. */
static const uint16_t iso6937[96] = {
    0xA0,0xA1,0xA2,0xA3,0x20AC,0xA5,0,0xA7,0xA4,0x2018,0x201C,0xAB,0x2190,0x2191,0x2192,0x2193,
    0xB0,0xB1,0xB2,0xB3,0xD7,0xB5,0xB6,0xB7,0xF7,0x2019,0x201D,0xBB,0xBC,0xBD,0xBE,0xBF,
    0,0x300,0x301,0x302,0x303,0x304,0x306,0x307,0x308,0,0x30A,0x327,0,0x30B,0x328,0x30C,
    0x2015,0xB9,0xAE,0xA9,0x2122,0x266A,0xAC,0xA6,0,0,0,0,0x215B,0x215C,0x215D,0x215E,
    0x2126,0xC6,0xD0,0xAA,0x126,0,0x132,0x13F,0x141,0xD8,0x152,0xBA,0xDE,0x166,0x14A,0x149,
    0x138,0xE6,0x111,0xF0,0x127,0x131,0x133,0x140,0x142,0xF8,0x153,0xDF,0xFE,0x167,0x14B,0xAD
};
static const uint16_t iso8859_2[96] = {
    0xA0,0x104,0x2D8,0x141,0xA4,0x13D,0x15A,0xA7,0xA8,0x160,0x15E,0x164,0x179,0xAD,0x17D,0x17B,
    0xB0,0x105,0x2DB,0x142,0xB4,0x13E,0x15B,0x2C7,0xB8,0x161,0x15F,0x165,0x17A,0x2DD,0x17E,0x17C,
    0x154,0xC1,0xC2,0x102,0xC4,0x139,0x106,0xC7,0x10C,0xC9,0x118,0xCB,0x11A,0xCD,0xCE,0x10E,
    0x110,0x143,0x147,0xD3,0xD4,0x150,0xD6,0xD7,0x158,0x16E,0xDA,0x170,0xDC,0xDD,0x162,0xDF,
    0x155,0xE1,0xE2,0x103,0xE4,0x13A,0x107,0xE7,0x10D,0xE9,0x119,0xEB,0x11B,0xED,0xEE,0x10F,
    0x111,0x144,0x148,0xF3,0xF4,0x151,0xF6,0xF7,0x159,0x16F,0xFA,0x171,0xFC,0xFD,0x163,0x2D9
};

/* Letters that ISO 6937 composes, as precomposed code points. */
static uint32_t compose(uint32_t mark, uint32_t c)
{
    static const struct { uint16_t mark; const char *base; uint16_t to[24]; } t[] = {
        { 0x300, "AEIOUaeiou", { 0xC0,0xC8,0xCC,0xD2,0xD9,0xE0,0xE8,0xEC,0xF2,0xF9 } },
        { 0x301, "AEIOUYaeiouyCcLlNnRrSsZz", { 0xC1,0xC9,0xCD,0xD3,0xDA,0xDD,0xE1,0xE9,0xED,0xF3,0xFA,0xFD,0x106,0x107,0x139,0x13A,0x143,0x144,0x154,0x155,0x15A,0x15B,0x179,0x17A } },
        { 0x302, "AEIOUaeiou", { 0xC2,0xCA,0xCE,0xD4,0xDB,0xE2,0xEA,0xEE,0xF4,0xFB } },
        { 0x303, "ANOano", { 0xC3,0xD1,0xD5,0xE3,0xF1,0xF5 } },
        { 0x306, "AaGgUu", { 0x102,0x103,0x11E,0x11F,0x16C,0x16D } },
        { 0x307, "ZzIEe", { 0x17B,0x17C,0x130,0x116,0x117 } },
        { 0x308, "AEIOUaeiouyY", { 0xC4,0xCB,0xCF,0xD6,0xDC,0xE4,0xEB,0xEF,0xF6,0xFC,0xFF,0x178 } },
        { 0x30A, "AaUu", { 0xC5,0xE5,0x16E,0x16F } },
        { 0x327, "CcSsTt", { 0xC7,0xE7,0x15E,0x15F,0x162,0x163 } },
        { 0x30B, "OoUu", { 0x150,0x151,0x170,0x171 } },
        { 0x328, "AaEeIiUu", { 0x104,0x105,0x118,0x119,0x12E,0x12F,0x172,0x173 } },
        { 0x30C, "CcDdEeNnRrSsTtZzLl", { 0x10C,0x10D,0x10E,0x10F,0x11A,0x11B,0x147,0x148,0x158,0x159,0x160,0x161,0x164,0x165,0x17D,0x17E,0x13D,0x13E } },
    };
    for (int i = 0; i < ARRAY_LEN(t); i++) {
        if (t[i].mark != mark) continue;
        const char *p = c < 128 ? strchr(t[i].base, (int)c) : NULL;
        if (p && *p) return t[i].to[p - t[i].base];
    }
    return 0;
}

static void put_u(buf_t *b, uint32_t u)
{
    if (u < 0x80) buf_u8(b, u);
    else if (u < 0x800) { buf_u8(b, 0xC0 | u >> 6); buf_u8(b, 0x80 | (u & 63)); }
    else { buf_u8(b, 0xE0 | (u >> 12 & 15)); buf_u8(b, 0x80 | (u >> 6 & 63)); buf_u8(b, 0x80 | (u & 63)); }
}

static uint32_t map8859(int part, int c)
{
    if (c < 0xA0) return (uint32_t)c;
    switch (part) {
    case 1: return (uint32_t)c;
    case 2: return iso8859_2[c - 0xA0];
    case 5: return c == 0xAD ? 0xAD : c == 0xF0 ? 0x2116 : c == 0xFD ? 0xA7 : (uint32_t)(c - 0xA0 + 0x400);
    case 6: return c >= 0xC1 && c <= 0xF2 ? (uint32_t)(c - 0xA0 + 0x600) : c == 0xAC ? 0x60C : c == 0xBB ? 0x61B : c == 0xBF ? 0x61F : (uint32_t)c;
    case 7: return c >= 0xB4 && c != 0xB7 && c != 0xBB && c != 0xBD ? (uint32_t)(c - 0xA0 + 0x370) : c == 0xA1 ? 0x2018 : c == 0xA2 ? 0x2019 : (uint32_t)c;
    case 8: return c >= 0xE0 && c <= 0xFA ? (uint32_t)(c - 0xE0 + 0x5D0) : (uint32_t)c;
    case 9: switch (c) { case 0xD0: return 0x11E; case 0xDD: return 0x130; case 0xDE: return 0x15E; case 0xF0: return 0x11F; case 0xFD: return 0x131; case 0xFE: return 0x15F; default: return (uint32_t)c; }
    case 11: return (uint32_t)(c - 0xA0 + 0xE00);
    case 15: switch (c) { case 0xA4: return 0x20AC; case 0xA6: return 0x160; case 0xA8: return 0x161; case 0xB4: return 0x17D; case 0xB8: return 0x17E; case 0xBC: return 0x152; case 0xBD: return 0x153; case 0xBE: return 0x178; default: return (uint32_t)c; }
    default: return '?';
    }
}

char *dvb_text(const uint8_t *d, int n)
{
    buf_t b = { 0 };
    int part = 0;
    if (n > 0 && d[0] < 0x20) {
        int s = d[0];
        if (s <= 0x0B) { part = s + 4; d++; n--; }
        else if (s == 0x10 && n >= 3) { part = d[2]; d += 3; n -= 3; }
        else if (s == 0x15) {
            for (int i = 1; i < n; i++) if (d[i] >= 0x20) buf_u8(&b, d[i]); else if (d[i] == 0x0A) buf_u8(&b, ' ');
            return buf_str(&b);
        } else if (s == 0x11) {
            for (int i = 1; i + 1 < n; i += 2) {
                uint32_t u = rd16(d + i);
                if (u == 0xE08A) u = ' ';
                if (u >= 0x20 && (u < 0xD800 || u > 0xF8FF)) put_u(&b, u);
            }
            return buf_str(&b);
        } else { d++; n--; part = 99; } /* Chinese and Korean sets: only ASCII is shown */
    }
    for (int i = 0; i < n; i++) {
        int c = d[i];
        if (c == 0x8A) { buf_u8(&b, ' '); continue; }
        if (c < 0x20 || (c >= 0x7f && c < 0xA0)) continue;
        if (c < 0x80) { buf_u8(&b, (unsigned)c); continue; }
        uint32_t u;
        if (!part) {
            u = iso6937[c - 0xA0];
            if (u >= 0x300 && u < 0x370) {
                if (i + 1 >= n) break;
                uint32_t l = d[++i], k = compose(u, l);
                if (k) put_u(&b, k);
                else { put_u(&b, l); put_u(&b, u); }
                continue;
            }
        } else u = map8859(part, c);
        if (u) put_u(&b, u);
    }
    return buf_str(&b);
}

int dvb_put_text(uint8_t *o, int cap, const char *s)
{
    int n = (int)strlen(s);
    bool ascii = true;
    for (const char *p = s; *p; p++) if ((unsigned char)*p >= 0x80) ascii = false;
    int k = 0;
    if (!ascii) { if (cap < 1) return 0; o[k++] = 0x15; }
    if (n > cap - k) {
        n = cap - k;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--; /* not within a character */
    }
    memcpy(o + k, s, (size_t)n);
    return k + n;
}

es_desc es_describe(int type, const uint8_t *d, int n)
{
    es_desc e = { ES_OTHER, CODEC_NONE, "Private data", "" };
    const uint8_t *x;
#define IS(k, c, s) do { e.kind = k; e.codec = c; e.name = s; } while (0)
    switch (type) {
    case 0x01: IS(ES_VIDEO, CODEC_MPEG1V, "MPEG-1 video"); break;
    case 0x02: IS(ES_VIDEO, CODEC_MPEG2V, "MPEG-2 video"); break;
    case 0x03: IS(ES_AUDIO, CODEC_MPA, "MPEG-1 audio"); break;
    case 0x04: IS(ES_AUDIO, CODEC_MPA, "MPEG-2 audio"); break;
    case 0x05: IS(ES_DATA, 0, "Private sections"); break;
    case 0x06:
        if (desc_find(d, n, 0x6A, NULL)) IS(ES_AUDIO, CODEC_AC3, "AC-3 audio");
        else if (desc_find(d, n, 0x7A, NULL)) IS(ES_AUDIO, CODEC_EAC3, "E-AC-3 audio");
        else if (desc_find(d, n, 0x7B, NULL)) IS(ES_AUDIO, CODEC_DTS, "DTS audio");
        else if (desc_find(d, n, 0x7C, NULL)) IS(ES_AUDIO, CODEC_AAC, "AAC audio");
        else if (desc_find(d, n, 0x56, NULL)) IS(ES_SUBTITLE, 0, "Teletext");
        else if (desc_find(d, n, 0x59, NULL)) IS(ES_SUBTITLE, 0, "DVB subtitles");
        else if ((x = desc_find(d, n, 0x05, NULL)) && x[1] >= 4 && !memcmp(x + 2, "HEVC", 4)) IS(ES_VIDEO, CODEC_HEVC, "HEVC video");
        else if (x && x[1] >= 4 && !memcmp(x + 2, "AC-3", 4)) IS(ES_AUDIO, CODEC_AC3, "AC-3 audio");
        else if (x && x[1] >= 4 && !memcmp(x + 2, "EAC3", 4)) IS(ES_AUDIO, CODEC_EAC3, "E-AC-3 audio");
        else if (x && x[1] >= 4 && !memcmp(x + 2, "Opus", 4)) IS(ES_AUDIO, CODEC_OPUS, "Opus audio");
        else if ((x = desc_find(d, n, 0x7F, NULL)) && x[1] >= 1 && x[2] == 0x15) IS(ES_AUDIO, CODEC_AC4, "AC-4 audio");
        else e.kind = ES_DATA;
        break;
    case 0x0B: IS(ES_DATA, 0, "DSM-CC sections"); break;
    case 0x0C: IS(ES_DATA, 0, "DSM-CC descriptors"); break;
    case 0x0D: IS(ES_DATA, 0, "DSM-CC sections"); break;
    case 0x0F: IS(ES_AUDIO, CODEC_AAC, "AAC audio"); break;
    case 0x10: IS(ES_VIDEO, 0, "MPEG-4 video"); break;
    case 0x11: IS(ES_AUDIO, CODEC_AAC_LATM, "AAC LATM audio"); break;
    case 0x15: IS(ES_DATA, 0, "Metadata"); break;
    case 0x1B: IS(ES_VIDEO, CODEC_H264, "H.264 video"); break;
    case 0x20: IS(ES_VIDEO, 0, "H.264 MVC video"); break;
    case 0x24: case 0x25: IS(ES_VIDEO, CODEC_HEVC, "HEVC video"); break;
    case 0x33: IS(ES_VIDEO, CODEC_VVC, "VVC video"); break;
    case 0x42: IS(ES_VIDEO, 0, "CAVS video"); break;
    case 0x81: IS(ES_AUDIO, CODEC_AC3, "AC-3 audio"); break;
    case 0x86: IS(ES_DATA, 0, "SCTE-35 cues"); break;
    case 0x87: IS(ES_AUDIO, CODEC_EAC3, "E-AC-3 audio"); break;
    default: break;
    }
#undef IS
    int off = 2;
    x = desc_find(d, n, 0x0A, NULL);
    if (!x && (x = desc_find(d, n, 0x56, NULL)) == NULL) x = desc_find(d, n, 0x59, NULL);
    if (x && x[1] >= 3) for (int i = 0; i < 3; i++) e.lang[i] = x[off + i] >= 'A' && x[off + i] <= 'z' ? (char)x[off + i] : '-';
    return e;
}

/* ----------------------------------------------------------------- times */

int bcd_dec(int v) { return (v >> 4) * 10 + (v & 15); }
int bcd_enc(int v) { return (v / 10 % 10) << 4 | v % 10; }

int64_t si_time_parse(const uint8_t *p)
{
    if (p[0] == 0xff && p[1] == 0xff && p[2] == 0xff && p[3] == 0xff && p[4] == 0xff) return -1;
    return ((int64_t)rd16(p) - 40587) * 86400 + bcd_dec(p[2]) * 3600 + bcd_dec(p[3]) * 60 + bcd_dec(p[4]);
}

void si_time_put(uint8_t *p, int64_t t)
{
    int s = (int)(t % 86400);
    wr16(p, (unsigned)(t / 86400 + 40587));
    p[2] = (uint8_t)bcd_enc(s / 3600);
    p[3] = (uint8_t)bcd_enc(s / 60 % 60);
    p[4] = (uint8_t)bcd_enc(s % 60);
}

/* ------------------------------------------------- Reed-Solomon (204,188)
 * The outer code of EN 300 421: field polynomial x^8+x^4+x^3+x^2+1, generator
 * roots a^0 ... a^15, shortened from (255,239). */

static uint8_t rs_mul[16][256];

void rs204_init(void)
{
    uint8_t ex[512], lg[256] = { 0 }, g[17] = { 1 };
    int x = 1;
    for (int i = 0; i < 255; i++) { ex[i] = ex[i + 255] = (uint8_t)x; lg[x] = (uint8_t)i; x <<= 1; if (x & 256) x ^= 0x11d; }
    for (int i = 0; i < 16; i++)
        for (int j = i + 1; j >= 0; j--) {
            uint8_t v = j ? g[j - 1] : 0;
            if (g[j] ) v ^= ex[lg[g[j]] + i];
            g[j] = v;
        }
    for (int j = 0; j < 16; j++)
        for (int v = 0; v < 256; v++) rs_mul[j][v] = v && g[j] ? ex[lg[v] + lg[g[j]]] : 0;
}

void rs204_parity(const uint8_t *d, uint8_t *out)
{
    uint8_t r[16] = { 0 }; /* r[15] is the highest power */
    for (int i = 0; i < TS_SIZE; i++) {
        uint8_t f = d[i] ^ r[15];
        for (int j = 15; j > 0; j--) r[j] = r[j - 1] ^ rs_mul[j][f];
        r[0] = rs_mul[0][f];
    }
    for (int j = 0; j < 16; j++) out[j] = r[15 - j];
}
