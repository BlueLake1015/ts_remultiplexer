#include "csa2.h"
#include <string.h>

/* The cipher has two layers: a block cipher of 56 rounds on 8 bytes, chained
 * from the end of the payload to its start, and a stream cipher that is
 * initialised with the first block and covers the rest. The stream layer is
 * bitsliced: one bit of every payload in each word. */

static const uint8_t sbox[256] = {
    0x3A,0xEA,0x68,0xFE,0x33,0xE9,0x88,0x1A,0x83,0xCF,0xE1,0x7F,0xBA,0xE2,0x38,0x12,
    0xE8,0x27,0x61,0x95,0x0C,0x36,0xE5,0x70,0xA2,0x06,0x82,0x7C,0x17,0xA3,0x26,0x49,
    0xBE,0x7A,0x6D,0x47,0xC1,0x51,0x8F,0xF3,0xCC,0x5B,0x67,0xBD,0xCD,0x18,0x08,0xC9,
    0xFF,0x69,0xEF,0x03,0x4E,0x48,0x4A,0x84,0x3F,0xB4,0x10,0x04,0xDC,0xF5,0x5C,0xC6,
    0x16,0xAB,0xAC,0x4C,0xF1,0x6A,0x2F,0x3C,0x3B,0xD4,0xD5,0x94,0xD0,0xC4,0x63,0x62,
    0x71,0xA1,0xF9,0x4F,0x2E,0xAA,0xC5,0x56,0xE3,0x39,0x93,0xCE,0x65,0x64,0xE4,0x58,
    0x6C,0x19,0x42,0x79,0xDD,0xEE,0x96,0xF6,0x8A,0xEC,0x1E,0x85,0x53,0x45,0xDE,0xBB,
    0x7E,0x0A,0x9A,0x13,0x2A,0x9D,0xC2,0x5E,0x5A,0x1F,0x32,0x35,0x9C,0xA8,0x73,0x30,
    0x29,0x3D,0xE7,0x92,0x87,0x1B,0x2B,0x4B,0xA5,0x57,0x97,0x40,0x15,0xE6,0xBC,0x0E,
    0xEB,0xC3,0x34,0x2D,0xB8,0x44,0x25,0xA4,0x1C,0xC7,0x23,0xED,0x90,0x6E,0x50,0x00,
    0x99,0x9E,0x4D,0xD9,0xDA,0x8D,0x6F,0x5F,0x3E,0xD7,0x21,0x74,0x86,0xDF,0x6B,0x05,
    0x8E,0x5D,0x37,0x11,0xD2,0x28,0x75,0xD6,0xA7,0x77,0x24,0xBF,0xF0,0xB0,0x02,0xB7,
    0xF8,0xFC,0x81,0x09,0xB1,0x01,0x76,0x91,0x7D,0x0F,0xC8,0xA0,0xF2,0xCB,0x78,0x60,
    0xD1,0xF7,0xE0,0xB5,0x98,0x22,0xB3,0x20,0x1D,0xA6,0xDB,0x7B,0x59,0x9F,0xAE,0x31,
    0xFB,0xD3,0xB6,0xCA,0x43,0x72,0x07,0xF4,0xD8,0x41,0x14,0x55,0x0D,0x54,0x8B,0xB9,
    0xAD,0x46,0x0B,0xAF,0x80,0x52,0x2C,0xFA,0x8C,0x89,0x66,0xFD,0xB2,0xA9,0x9B,0xC0
};
static const uint8_t kperm[64] = {
    0x12,0x24,0x09,0x07,0x2A,0x31,0x1D,0x15,0x1C,0x36,0x3E,0x32,0x13,0x21,0x3B,0x40,
    0x18,0x14,0x25,0x27,0x02,0x35,0x1B,0x01,0x22,0x04,0x0D,0x0E,0x39,0x28,0x1A,0x29,
    0x33,0x23,0x34,0x0C,0x16,0x30,0x1E,0x3A,0x2D,0x1F,0x08,0x19,0x17,0x2F,0x3D,0x11,
    0x3C,0x05,0x38,0x2B,0x0B,0x06,0x0A,0x2C,0x20,0x3F,0x2E,0x0F,0x03,0x26,0x10,0x37
};

/* Bit permutation behind the S-box: bit i goes to pbit[i]. */
static const uint8_t pbit[8] = { 1, 7, 5, 4, 2, 6, 0, 3 };
/* What a round adds to the state: the S-box at byte 0, its permutation at byte 6. */
static uint64_t sp[256];

static void init(void)
{
    if (sp[0]) return;
    for (int i = 255; i >= 0; i--) { /* entry 0 last: it marks the table as complete */
        uint64_t s = sbox[i], p = 0;
        for (int b = 0; b < 8; b++) p |= (s >> b & 1) << pbit[b];
        sp[i] = p << 48 | s;
    }
}

void csa2_key_set(csa2_key *k, const uint8_t cw[8])
{
    uint8_t kb[8];
    init();
    memcpy(k->cw, cw, 8);
    memcpy(kb, cw, 8);
    for (int i = 6; i >= 0; i--) {
        for (int j = 0; j < 8; j++) k->kk[i * 8 + j] = (uint8_t)(kb[j] ^ i);
        uint8_t n[8] = { 0 };
        for (int j = 0; j < 64; j++) {
            int to = kperm[j] - 1;
            n[to >> 3] |= (uint8_t)((kb[j >> 3] >> (7 - (j & 7)) & 1) << (7 - (to & 7)));
        }
        memcpy(kb, n, 8);
    }
}

/* ----------------------------------------------------------- block layer */

/* The 8 registers of the block cipher lie in one word, the first in the lowest
 * byte. A round is a table lookup, a multiplication that adds register 1 to the
 * registers 3, 4 and 5, and a rotation. Four payloads at a time keep the
 * processor busy while each waits for its lookup. */
#define SPREAD 0x0000000101010000ULL
#define ROR8(x) ((x) >> 8 | (x) << 56)
#define ROL8(x) ((x) << 8 | (x) >> 56)
#define ENC(x, k) x ^= (uint8_t)x * SPREAD ^ sp[(k) ^ (x >> 56)]; x = ROR8(x)
#define DEC(x, k) x = ROL8(x); x ^= sp[(k) ^ (x >> 56)]; x ^= (uint8_t)x * SPREAD

static void block_enc(uint64_t *s, csa2_job *const *j, int n)
{
    int l = 0;
    for (; l + 4 <= n; l += 4) {
        const uint8_t *k0 = j[l]->k->kk, *k1 = j[l + 1]->k->kk, *k2 = j[l + 2]->k->kk, *k3 = j[l + 3]->k->kk;
        uint64_t a = s[l], b = s[l + 1], c = s[l + 2], d = s[l + 3];
        for (int i = 0; i < 56; i++) { ENC(a, k0[i]); ENC(b, k1[i]); ENC(c, k2[i]); ENC(d, k3[i]); }
        s[l] = a; s[l + 1] = b; s[l + 2] = c; s[l + 3] = d;
    }
    for (; l < n; l++) { uint64_t a = s[l]; for (int i = 0; i < 56; i++) { ENC(a, j[l]->k->kk[i]); } s[l] = a; }
}

static void block_dec(uint64_t *s, csa2_job *const *j, int n)
{
    int l = 0;
    for (; l + 4 <= n; l += 4) {
        const uint8_t *k0 = j[l]->k->kk, *k1 = j[l + 1]->k->kk, *k2 = j[l + 2]->k->kk, *k3 = j[l + 3]->k->kk;
        uint64_t a = s[l], b = s[l + 1], c = s[l + 2], d = s[l + 3];
        for (int i = 55; i >= 0; i--) { DEC(a, k0[i]); DEC(b, k1[i]); DEC(c, k2[i]); DEC(d, k3[i]); }
        s[l] = a; s[l + 1] = b; s[l + 2] = c; s[l + 3] = d;
    }
    for (; l < n; l++) { uint64_t a = s[l]; for (int i = 55; i >= 0; i--) { DEC(a, j[l]->k->kk[i]); } s[l] = a; }
}

static uint64_t load(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static void store(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/* ---------------------------------------------------------- stream layer */

typedef uint64_t w;
#define SLIDE 40
typedef struct { w a[SLIDE + 10][4], b[SLIDE + 10][4], x[4], y[4], z[4], d[4], e[4], f[4], p, q, r; int o; } stream;

#define M(s, a, b) ((b) ^ ((s) & ((a) ^ (b))))
#include "csa2_sbox.h"

/* Two bits of key stream. Registers a[1..10] of the literature are A(1)..A(10). */
static inline void step(stream *s, const w *ia, const w *ib, w *hi, w *lo)
{
    int o = s->o;
#define A(i) s->a[o + (i) - 1]
#define B(i) s->b[o + (i) - 1]
    w s1l, s1h, s2l, s2h, s3l, s3h, s4l, s4h, s5l, s5h, s6l, s6h, s7l, s7h;
    sbox1(A(4)[0], A(1)[2], A(6)[1], A(7)[3], A(9)[0], &s1h, &s1l);
    sbox2(A(2)[1], A(3)[2], A(6)[3], A(7)[0], A(9)[1], &s2h, &s2l);
    sbox3(A(1)[3], A(2)[0], A(5)[1], A(5)[3], A(6)[2], &s3h, &s3l);
    sbox4(A(3)[3], A(1)[1], A(2)[3], A(4)[2], A(8)[0], &s4h, &s4l);
    sbox5(A(5)[2], A(4)[3], A(6)[0], A(8)[1], A(9)[2], &s5h, &s5l);
    sbox6(A(3)[1], A(4)[1], A(5)[0], A(7)[2], A(9)[3], &s6h, &s6l);
    sbox7(A(2)[2], A(3)[0], A(7)[1], A(8)[2], A(8)[3], &s7h, &s7l);

    w xb[4];
    xb[3] = B(3)[0] ^ B(6)[1] ^ B(7)[2] ^ B(9)[3];
    xb[2] = B(6)[0] ^ B(8)[1] ^ B(3)[3] ^ B(4)[2];
    xb[1] = B(5)[3] ^ B(8)[2] ^ B(4)[0] ^ B(5)[1];
    xb[0] = B(9)[2] ^ B(6)[3] ^ B(3)[1] ^ B(8)[0];

    w na[4], nb[4], t[4];
    for (int i = 0; i < 4; i++) {
        na[i] = A(10)[i] ^ s->x[i];
        t[i] = B(7)[i] ^ B(10)[i] ^ s->y[i];
        if (ia) { na[i] ^= s->d[i] ^ ia[i]; t[i] ^= ib[i]; }
    }
    for (int i = 0; i < 4; i++) nb[i] = M(s->p, t[(i + 3) & 3], t[i]);

    /* F becomes E, or Z + E + r with carry where q is set */
    w c = s->r;
    for (int i = 0; i < 4; i++) {
        w e = s->e[i], z = s->z[i], x = e ^ z, nf;
        s->d[i] = x ^ xb[i];
        nf = M(s->q, x ^ c, e);
        c = (e & z) | (c & x);
        s->e[i] = s->f[i];
        s->f[i] = nf;
    }
    s->r = M(s->q, c, s->r);

    if (!o) { /* the registers slide down through the array, then start at its end again */
        memmove(s->a[SLIDE + 1], s->a[0], 9 * sizeof s->a[0]);
        memmove(s->b[SLIDE + 1], s->b[0], 9 * sizeof s->b[0]);
        o = SLIDE + 1;
    }
    s->o = --o;
    for (int i = 0; i < 4; i++) { s->a[o][i] = na[i]; s->b[o][i] = nb[i]; }
    s->x[3] = s4l; s->x[2] = s3l; s->x[1] = s2h; s->x[0] = s1h;
    s->y[3] = s6l; s->y[2] = s5l; s->y[1] = s4h; s->y[0] = s3h;
    s->z[3] = s2l; s->z[2] = s1l; s->z[1] = s6h; s->z[0] = s5h;
    s->p = s7h; s->q = s7l;
    *hi = s->d[2] ^ s->d[3];
    *lo = s->d[0] ^ s->d[1];
#undef A
#undef B
}

/* 64 bytes, one per lane, to 8 words (word 7: the highest bits) and back. */
static uint64_t flip(uint64_t x) /* transposes an 8x8 bit matrix */
{
    uint64_t t;
    t = (x ^ x >> 7) & 0x00AA00AA00AA00AAULL; x ^= t ^ t << 7;
    t = (x ^ x >> 14) & 0x0000CCCC0000CCCCULL; x ^= t ^ t << 14;
    t = (x ^ x >> 28) & 0x00000000F0F0F0F0ULL; x ^= t ^ t << 28;
    return x;
}
static void to_bits(const uint8_t *by, w *bits)
{
    memset(bits, 0, 8 * sizeof *bits);
    for (int g = 0; g < 8; g++) {
        uint64_t x = 0;
        for (int i = 0; i < 8; i++) x |= (uint64_t)by[g * 8 + i] << (8 * i);
        x = flip(x);
        for (int i = 0; i < 8; i++) bits[i] |= (x >> (8 * i) & 0xff) << (8 * g);
    }
}
static void to_bytes(const w *bits, uint8_t *by)
{
    for (int g = 0; g < 8; g++) {
        uint64_t x = 0;
        for (int i = 0; i < 8; i++) x |= (bits[i] >> (8 * g) & 0xff) << (8 * i);
        x = flip(x);
        for (int i = 0; i < 8; i++) by[g * 8 + i] = (uint8_t)(x >> (8 * i));
    }
}

/* Initialises the stream cipher from the keys and the first encrypted blocks. */
static void stream_init(stream *s, csa2_job *const *j, int n, const uint64_t *sb)
{
    memset(s, 0, sizeof *s);
    s->o = SLIDE;
    uint8_t by[CSA2_LANES] = { 0 };
    w bits[8];
    for (int i = 0; i < 8; i++) {
        for (int l = 0; l < n; l++) by[l] = j[l]->k->cw[i];
        to_bits(by, bits);
        w (*reg)[4] = i < 4 ? s->a + SLIDE : s->b + SLIDE;
        for (int b = 0; b < 4; b++) { reg[(i & 3) * 2][b] = bits[4 + b]; reg[(i & 3) * 2 + 1][b] = bits[b]; }
    }
    for (int i = 0; i < 8; i++) {
        w hi, lo;
        for (int l = 0; l < n; l++) by[l] = (uint8_t)(sb[l] >> (8 * i));
        to_bits(by, bits);
        for (int k = 0; k < 4; k++) {
            const w *in1 = bits + 4, *in2 = bits;
            step(s, k & 1 ? in2 : in1, k & 1 ? in1 : in2, &hi, &lo);
        }
    }
}

static void stream_byte(stream *s, uint8_t out[CSA2_LANES])
{
    w b[8];
    for (int k = 3; k >= 0; k--) step(s, 0, 0, &b[k * 2 + 1], &b[k * 2]);
    to_bytes(b, out);
}

/* ------------------------------------------------------------- payloads */

/* The jobs of one round in descending order of their number of blocks. */
static int sort(csa2_job *j, int n, csa2_job **v)
{
    int cnt = 0;
    for (int b = 23; b > 0; b--) for (int i = 0; i < n; i++) if (j[i].len >> 3 == b) v[cnt++] = &j[i];
    return cnt; /* payloads of less than a block stay clear */
}

static void apply_stream(csa2_job *const *v, int n, const uint64_t *first)
{
    int max = 0;
    for (int l = 0; l < n; l++) if (v[l]->len > max) max = v[l]->len;
    if (max <= 8) return;
    stream st;
    uint8_t ks[24][CSA2_LANES]; /* key stream, turned to run along the payloads */
    stream_init(&st, v, n, first);
    for (int o = 8; o < max; o += 24) {
        int k = max - o < 24 ? max - o : 24;
        for (int i = 0; i < k; i++) stream_byte(&st, ks[i]);
        for (int l = 0; l < n; l++) {
            uint8_t *d = v[l]->d + o;
            int m = v[l]->len - o < k ? v[l]->len - o : k;
            for (int i = 0; i < m; i++) d[i] ^= ks[i][l];
        }
    }
}

static void enc64(csa2_job *j, int cnt)
{
    csa2_job *v[CSA2_LANES];
    uint64_t s[CSA2_LANES] = { 0 };
    int n = sort(j, cnt, v), act = 0;
    if (!n) return;
    for (int b = (v[0]->len >> 3) - 1; b >= 0; b--) { /* chained from the last block to the first */
        while (act < n && (v[act]->len >> 3) > b) act++;
        for (int l = 0; l < act; l++) s[l] ^= load(v[l]->d + b * 8);
        block_enc(s, v, act);
        for (int l = 0; l < act; l++) store(v[l]->d + b * 8, s[l]);
    }
    apply_stream(v, n, s); /* s holds the encrypted first blocks */
}

static void dec64(csa2_job *j, int cnt)
{
    csa2_job *v[CSA2_LANES];
    uint64_t s[CSA2_LANES];
    int n = sort(j, cnt, v), act = n;
    if (!n) return;
    for (int l = 0; l < n; l++) s[l] = load(v[l]->d);
    apply_stream(v, n, s);
    for (int b = 0; b < v[0]->len >> 3; b++) {
        while (act && (v[act - 1]->len >> 3) <= b) act--;
        for (int l = 0; l < act; l++) s[l] = load(v[l]->d + b * 8);
        block_dec(s, v, act);
        for (int l = 0; l < act; l++)
            store(v[l]->d + b * 8, s[l] ^ ((v[l]->len >> 3) - 1 == b ? 0 : load(v[l]->d + b * 8 + 8)));
    }
}

void csa2_encrypt(csa2_job *j, int n) { for (; n > 0; j += CSA2_LANES, n -= CSA2_LANES) enc64(j, n < CSA2_LANES ? n : CSA2_LANES); }
void csa2_decrypt(csa2_job *j, int n) { for (; n > 0; j += CSA2_LANES, n -= CSA2_LANES) dec64(j, n < CSA2_LANES ? n : CSA2_LANES); }
