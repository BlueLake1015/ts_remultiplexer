/* Unit tests of the engine. Usage: tsr_unit [name] */
#include "core/core.h"
#include "crypto/csa2.h"
#include "fmt/flv.h"
#include "fmt/mp4.h"
#include "cissa_vectors.h"
#include "csa2_vectors.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("  %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static uint32_t seed = 1;
static unsigned rnd(void) { seed = seed * 1103515245u + 12345u; return seed >> 8 & 0xffffff; }
static void fill(uint8_t *d, int n) { while (n--) *d++ = (uint8_t)rnd(); }

static void t_json(void)
{
    char err[100];
    const char *s = "{\"a\":[1,2.5,-3e2,true,null],\"b\":{\"c\":\"x\\u00e4\\ud83d\\ude00\\n\"},\"d\":9007199254740993}";
    json *j = j_parse(s, strlen(s), err, sizeof err);
    CHECK(j && j_at(j_get(j, "a"), 1)->num == 2.5 && j_int(j, "d", 0) == 9007199254740993LL);
    CHECK(!strcmp(j_str(j_get(j, "b"), "c", ""), "x\xc3\xa4\xf0\x9f\x98\x80\n"));
    char *t = j_dump(j, true);
    json *k = j_parse(t, strlen(t), err, sizeof err);
    CHECK(j_equal(j, k));
    free(t); j_free(k); j_free(j);
    static const char *const bad[] = { "", "{", "{\"a\"}", "[1,]", "\"\\u12\"", "tru", "[1] 2", "{\"a\":1,}", "\"\x01\"", "[1e999]" };
    for (int i = 0; i < ARRAY_LEN(bad); i++) CHECK(!j_parse(bad[i], strlen(bad[i]), err, sizeof err));
    char deep[300];
    memset(deep, '[', sizeof deep);
    CHECK(!j_parse(deep, sizeof deep, err, sizeof err));
}

static void t_text(void)
{
    static const struct { const char *base, *ref, *want; } u[] = {
        { "http://h/a/b.m3u8?x=1", "c.ts", "http://h/a/c.ts" }, { "http://h/a/b", "/c", "http://h/c" }, { "http://h/a/b/c", "../d?e", "http://h/a/d?e" },
        { "https://h:1/a/", "//o/p", "https://o/p" }, { "http://h", "x", "http://h/x" }, { "http://h/a", "http://z/q", "http://z/q" }, { "http://h/a/b?c", "?d", "http://h/a/b?d" } };
    for (int i = 0; i < ARRAY_LEN(u); i++) { char *r = url_resolve(u[i].base, u[i].ref); CHECK(!strcmp(r, u[i].want)); free(r); }
    url_t x;
    CHECK(url_parse("rtsp://us%40er:p:w@[::1]:8554/a/b?c=d%20e", &x) && !strcmp(x.user, "us@er") && !strcmp(x.pass, "p:w") && !strcmp(x.host, "::1") && x.port == 8554 && !strcmp(x.path, "/a/b"));
    char v[20];
    CHECK(url_query(&x, "c", v, sizeof v) && !strcmp(v, "d e"));
    CHECK(!url_parse("udp://h:99999", &x) && !url_parse("nothing", &x));
    CHECK(time_parse("2026-12-30T01:02:03Z") == 1798592523 && time_parse("20261230010203 +0100") == 1798588923 && time_parse("2026-13-01") == -1);
    char t[32];
    time_format(1798592523, t, sizeof t);
    CHECK(!strcmp(t, "2026-12-30T01:02:03Z"));
    uint8_t b[8];
    si_time_put(b, 1798592523);
    CHECK(si_time_parse(b) == 1798592523);
    /* EN 300 468 annex C: 93/10/13 12:45:00 is 0xC079124500 */
    hex_decode("C079124500", b, 8);
    time_format(si_time_parse(b), t, sizeof t);
    CHECK(!strcmp(t, "1993-10-13T12:45:00Z"));
    char *s = dvb_text((const uint8_t *)"\xC8" "Arger \xC2" "e", 9);
    CHECK(!strcmp(s, "\xc3\x84rger \xc3\xa9"));
    free(s);
    s = dvb_text((const uint8_t *)"\x01\xBF\xE0\xD8", 4); /* ISO 8859-5 */
    CHECK(!strcmp(s, "\xd0\x9f\xd1\x80\xd0\xb8"));
    free(s);
    uint8_t d[20];
    int n = dvb_put_text(d, 6, "a\xc3\xa4\xc3\xa4\xc3\xa4");
    CHECK(n == 6 && d[0] == 0x15); /* cut between characters */
    uint8_t *raw = (uint8_t *)"light work.", o[20];
    char *e = b64_encode(raw, 11);
    CHECK(!strcmp(e, "bGlnaHQgd29yay4=") && b64_decode(e, strlen(e), o, 20) == 11 && !memcmp(o, raw, 11));
    free(e);
    const char *xml = "<?xml version='1.0'?><!-- c --><a:r x='1&amp;2'><b>t&#228;<![CDATA[<z>]]></b><b/></a:r>";
    xnode *r = x_parse(xml, strlen(xml));
    CHECK(r && !strcmp(r->name, "r") && !strcmp(x_attr(r, "x"), "1&2") && !strcmp(x_child(r, "b")->text, "t\xc3\xa4<z>") && x_next(x_child(r, "b"), "b"));
    x_node_free(r);
    CHECK(!x_parse("<a><b></a", 9));
}

static void t_crypto(void)
{
    csa2_key k[200];
    csa2_job j[200];
    static uint8_t a[200][184], b[200][184];
    uint8_t cw[8];
    /* made with libdvbcsa, an implementation that has nothing in common with this one */
    for (int i = 0; i < ARRAY_LEN(csa2_vectors); i++) {
        int n = (int)strlen(csa2_vectors[i][1]) / 2;
        hex_decode(csa2_vectors[i][0], cw, 8);
        hex_decode(csa2_vectors[i][1], a[i], 184);
        hex_decode(csa2_vectors[i][2], b[i], 184);
        csa2_key_set(&k[i], cw);
        j[i] = (csa2_job){ a[i], n, &k[i] };
    }
    csa2_encrypt(j, ARRAY_LEN(csa2_vectors));
    for (int i = 0; i < ARRAY_LEN(csa2_vectors); i++) CHECK(!memcmp(a[i], b[i], (size_t)j[i].len));
    for (int round = 0; round < 20; round++) {
        int n = 1 + (int)(rnd() % 200);
        for (int i = 0; i < n; i++) { fill(a[i], 184); memcpy(b[i], a[i], 184); fill(cw, 8); csa2_key_set(&k[i], cw); j[i] = (csa2_job){ a[i], (int)(rnd() % 185), &k[i] }; }
        csa2_encrypt(j, n);
        csa2_decrypt(j, n);
        CHECK(!memcmp(a, b, (size_t)n * 184));
    }
    char err[200];
    uint8_t key[16], p[188], q[188], iv[16] = { 0 };
    hex_decode("00112233445566778899aabbccddeeff", key, 16);
    scr_key *c = scr_key_new(ALG_CISSA, key, 16, NULL, 0, NULL, err, sizeof err);
    for (int i = 0; i < ARRAY_LEN(cissa_vectors); i++) {
        hex_decode(cissa_vectors[i][0], p, 188);
        hex_decode(cissa_vectors[i][1], q, 188);
        scr_job s = { p, c, false };
        scr_encrypt(&s, 1);
        CHECK(!memcmp(p, q, 188));
        scr_decrypt(&s, 1);
        hex_decode(cissa_vectors[i][0], q, 188);
        CHECK(!memcmp(p, q, 188));
    }
    scr_key_unref(c);
    c = scr_key_new(ALG_AES_CBC, key, 16, iv, RES_CTS, NULL, err, sizeof err);
    for (int af = 0; af < 184; af++) {
        fill(p, 188);
        p[0] = 0x47; p[3] = af ? 0x30 : 0x10; p[4] = af ? (uint8_t)(af - 1) : p[4];
        memcpy(q, p, 188);
        scr_job s = { p, c, true };
        scr_encrypt(&s, 1);
        CHECK((p[3] >> 6) == 3 && memcmp(p + 4 + af, q + 4 + af, (size_t)(184 - af)));
        scr_decrypt(&s, 1);
        CHECK(!memcmp(p, q, 188));
    }
    scr_key_unref(c);
    CHECK(!scr_key_new(ALG_CSA3, key, 16, NULL, 0, NULL, err, sizeof err) && strstr(err, "module"));
    CHECK(!scr_key_new(ALG_CSA2, key, 7, NULL, 0, NULL, err, sizeof err));
    uint8_t w[16];
    CHECK(biss_key(1, "112233445566", "", w, err, sizeof err) == 8 && w[3] == 0x66 && w[7] == 0xFF);
    CHECK(biss_key(1, "1122336644556600", "", w, err, sizeof err) < 0);
    /* the example of EBU Tech 3292, annex A */
    CHECK(biss_key(3, "69c4e0d86a7b0430d8cdb78070b4c55a", "000102030405060708090a0b0c0d0e0f", w, err, sizeof err) == 16 && !memcmp(w, key, 16));
}

static int secs; static uint8_t last_sec[SEC_MAX]; static int last_len;
static void on_sec(void *c, int pid, const uint8_t *s, int n) { (void)c; (void)pid; secs++; memcpy(last_sec, s, (size_t)n); last_len = n; }

static void t_sections(void)
{
    uint8_t body[4084], s[SEC_MAX];
    sect_asm *a = malloc(sizeof *a);
    for (int n = 0; n < 4080; n += 37) {
        buf_t b = { 0 };
        fill(body, n);
        int l = sec_build(s, 0x80, 1, 3, 0, 0, body, n, true);
        CHECK(l == n + 12 && sec_crc_ok(s, l));
        sec_packetize(&b, 100, s, l);
        sect_reset(a);
        secs = 0;
        for (size_t i = 0; i < b.len; i += 188) { ts_set_cc(b.p + i, (int)(i / 188)); sect_push(a, b.p + i, on_sec, NULL); }
        CHECK(secs == 1 && last_len == l && !memcmp(last_sec, s, (size_t)l));
        if (b.len > 3 * 188) { /* a packet is lost: no section comes out */
            sect_reset(a);
            secs = 0;
            for (size_t i = 0; i < b.len; i += 188) if (i != 188) sect_push(a, b.p + i, on_sec, NULL);
            CHECK(!secs);
        }
        buf_free(&b);
    }
    CHECK(sec_build(s, 1, 0, 0, 0, 0, body, 4085, false) < 0);
    free(a);
    uint8_t p[188];
    for (int i = 0; i < 1000; i++) { int64_t v = ((int64_t)rnd() << 24 | rnd()) % PCR_WRAP; ts_pcr_only(p, 5, 0, v, false); CHECK(ts_has_pcr(p) && ts_pcr(p) == v); }
    uint8_t h[24] = { 0, 0, 1, 0xE0, 0, 0, 0x80, 0xC0, 10 };
    pes_hdr ph;
    pes_put_ts(h + 9, 3, 0x1FFFFFFFFLL);
    pes_put_ts(h + 14, 1, 0x123456789LL);
    CHECK(pes_parse(h, 24, &ph) && ph.pts == 0x1FFFFFFFFLL && ph.dts == 0x123456789LL && ph.hdr_len == 19);
}

/* Arrival with random delays: the times given out must follow the clock of the sender. */
typedef struct { int64_t t[200000]; int n; double worst; int64_t p0, t0; int disc; } tl_out;
static tl_out to;
static void on_time(void *c, tpkt *p, int n)
{
    (void)c;
    for (int i = 0; i < n; i++) {
        if (p[i].flags & SF_DISC) to.disc++;
        if (to.n < ARRAY_LEN(to.t)) to.t[to.n++] = p[i].t;
        if (!(p[i].flags & SF_PCR)) continue;
        int64_t v = ts_pcr(p[i].d);
        if (to.n < 100000) { to.p0 = v; to.t0 = p[i].pcr_t; continue; } /* the first minute: locking in */
        double e = (double)((p[i].pcr_t - to.t0) - wrap_diff(v, to.p0, PCR_WRAP));
        if (fabs(e) > to.worst) to.worst = fabs(e);
        to.p0 = v; to.t0 = p[i].pcr_t;
    }
}
static void t_timeline(void)
{
    memset(&to, 0, sizeof to);
    timeline *t = timeline_new(false, on_time, NULL);
    uint8_t p[188];
    int64_t base = now27(), step = 27000000 / 1500, clock = PCR_WRAP - 20 * CLK27; /* wraps on the way */
    int64_t prev = 0;
    for (int i = 0; i < 180000; i++) {
        int64_t send = (int64_t)i * step;                 /* time of the sender */
        int64_t real = base + send + send * 30 / 1000000; /* whose clock is 30 ppm slow */
        int64_t arr = real + (int64_t)(rnd() % 81000);    /* up to 3 ms late */
        if (arr < prev) arr = prev;
        prev = arr;
        if (i % 60 == 0) ts_pcr_only(p, 100, 0, (clock + send) % PCR_WRAP, false);
        else { ts_null(p); ts_set_pid(p, 101); }
        timeline_push(t, p, arr);
    }
    bool mono = true;
    for (int i = 1; i < to.n; i++) mono = mono && to.t[i] >= to.t[i - 1];
    CHECK(mono);
    CHECK(to.disc <= 1);
    CHECK(to.worst < 80); /* from one PCR to the next, 40 ms: 30 ppm are 32 ticks, 500 ns would be 13.5 more */
    CHECK(fabs(timeline_drift_ppm(t) + 30) < 10);
    printf("  steps of the PCR time: %.1f ticks at most, sender %.1f ppm\n", to.worst, timeline_drift_ppm(t));
    timeline_free(t);
}

/* Three programmes with PCRs of their own in one stream. The first packets are late, the receiver
 * stands still now and then and packets get lost, as on a busy machine, and one programme has another clock: no PCR may
 * jump because of that. */
static struct { int64_t p, t; double worst, sum; int n, disc, silent; bool mono; int64_t last; } mc[3];
static void on_multi(void *c, tpkt *p, int n)
{
    (void)c;
    for (int i = 0; i < n; i++) {
        if (p[i].t < mc[0].last && !(p[i].flags & SF_DISC)) mc[0].mono = false;
        mc[0].last = p[i].t;
        if (!(p[i].flags & SF_PCR)) continue;
        int k = ts_pid(p[i].d) - 100;
        int64_t v = ts_pcr(p[i].d);
        if (p[i].flags & SF_DISC) mc[k].disc++;
        double e = (double)((p[i].pcr_t - mc[k].t) - wrap_diff(v, mc[k].p, PCR_WRAP));
        e /= TSR_MAX((double)wrap_diff(v, mc[k].p, PCR_WRAP) / 1080000, 1.0); /* for 40 ms, also when a PCR is lost */
        if (mc[k].n && fabs(e) > 1000 && !(p[i].flags & SF_DISC)) mc[k].silent++;
        if (++mc[k].n > 1500 && fabs(e) > mc[k].worst) mc[k].worst = fabs(e); /* the first minute: locking in */
        if (mc[k].n > 3000) mc[k].sum += e;
        mc[k].p = v; mc[k].t = p[i].pcr_t;
    }
}
static void t_clocks(void)
{
    for (int uneven = 0; uneven < 2; uneven++) {
        memset(mc, 0, sizeof mc);
        mc[0].mono = true;
        timeline *t = timeline_new(false, on_multi, NULL);
        uint8_t p[188];
        int64_t base = now27(), step = 27000000 / 1500, until = 0, prev = 0;
        double other = 0;
        for (int i = 0; i < 270000; i++) {
            int64_t send = (int64_t)i * step;
            if (uneven) send += (int64_t)(sin(i * 0.013) * 40000); /* a variable rate: position says less about time */
            if (!i) until = base + MS27(25);
            if (i % 7001 == 7000) until = base + send + MS27(150 + rnd() % 250); /* nothing gets through until then */
            int64_t arr = TSR_MAX(base + send + (int64_t)(rnd() % 27000), until);
            if (arr < prev) arr = prev;
            for (int64_t q = prev + MS27(20); prev && q < arr; q += MS27(20)) timeline_poll(t, q);
            prev = arr;
            other = (double)send * (1 + 40e-6); /* 40 ppm fast */
            if (i % 60 == 0) ts_pcr_only(p, 100, 0, send + CLK27, false);
            else if (i % 60 == 23) ts_pcr_only(p, 101, 0, send + 7 * CLK27, false);
            else if (i % 60 == 41) ts_pcr_only(p, 102, 0, (int64_t)other + 3 * CLK27, false);
            else { ts_null(p); ts_set_pid(p, 200); }
            if (i % 4001 < 40 && i > 4001) continue; /* lost: the position of what follows is wrong until the next PCR */
            timeline_push(t, p, arr);
        }
        printf("  %s rate: steps of the PCR time %.1f, %.1f and, with 40 ppm, %.1f ticks at most (mean %.1f)\n", uneven ? "variable" : "constant", mc[0].worst, mc[1].worst, mc[2].worst, mc[2].sum / (mc[2].n - 3000));
        CHECK(mc[0].mono);
        CHECK(mc[0].disc <= 2 && mc[1].disc <= 2 && mc[2].disc <= 2); /* the start, and once more when it is known how late that was */
        for (int k = 0; k < 3; k++) CHECK(!mc[k].silent && mc[k].n > 4400 && mc[k].worst < (k == 2 ? 80 : 27)); /* 27: 1 us; 40 ppm of 40 ms are 43 */
        CHECK(fabs(mc[2].sum / (mc[2].n - 3000) + 43.2) < 10); /* in the third minute the other clock is known */
        timeline_free(t);
    }
}

/* Twenty minutes from a sender with a slow or fast clock over a network with 20 ms of jitter, whose
 * way gets 25 ms longer in the middle. */
static struct { int64_t p, t, base; double worst, lo, hi, ppm; int n; } dr;
static void on_drift(void *c, tpkt *p, int n)
{
    (void)c;
    for (int i = 0; i < n; i++) if (p[i].flags & SF_PCR) {
        int64_t v = ts_pcr(p[i].d);
        double e = (double)((p[i].pcr_t - dr.t) - wrap_diff(v, dr.p, PCR_WRAP)) - 1.08 * dr.ppm;
        double lag = ((double)(p[i].pcr_t - dr.base) - (double)v * (1 + dr.ppm * 1e-6)) / 27000;
        if (++dr.n > 3000) { dr.worst = TSR_MAX(dr.worst, fabs(e)); dr.lo = TSR_MIN(dr.lo, lag); dr.hi = TSR_MAX(dr.hi, lag); }
        dr.p = v; dr.t = p[i].pcr_t;
    }
}
static void t_drift(void)
{
    for (int k = -1; k <= 1; k++) {
        memset(&dr, 0, sizeof dr);
        dr.ppm = 30 * k; dr.base = now27(); dr.lo = 1e9; dr.hi = -1e9;
        timeline *t = timeline_new(false, on_drift, NULL);
        uint8_t p[188];
        int64_t prev = 0;
        for (int i = 0; i < 300000; i++) {
            int64_t send = (int64_t)i * 108000;
            double u = (rnd() % 10000) / 1e4;
            int64_t arr = dr.base + send + (int64_t)((double)send * dr.ppm * 1e-6) + (int64_t)((20 * u * u + (i > 150000 ? 25 : 0)) * 27000);
            if (arr < prev) arr = prev;
            prev = arr;
            if (i % 10 == 0) ts_pcr_only(p, 100, 0, send, false);
            else { ts_null(p); ts_set_pid(p, 101); }
            timeline_push(t, p, arr);
        }
        printf("  sender %+.0f ppm: steps of the PCR time off by %.1f ticks at most, time line %.1f to %.1f ms after the earliest arrival\n", -dr.ppm, dr.worst, dr.lo, dr.hi);
        CHECK(dr.worst < 27 && dr.lo > -3 && dr.hi < 28); /* 27 are 1 us */
        timeline_free(t);
    }
}

/* Elementary streams through the multiplexer and back. */
static struct { int n; int64_t pts[600], dts[600]; int len[600]; uint32_t crc[600]; } got[2];
static void on_frame(void *c, const es_frame *f)
{
    (void)c;
    int k = f->codec == CODEC_AAC;
    if (got[k].n < 600) { got[k].pts[got[k].n] = f->pts; got[k].dts[got[k].n] = f->dts; got[k].len[got[k].n] = f->len; got[k].crc[got[k].n++] = crc32_mpeg(f->data, (size_t)f->len); }
}
static void to_demux(void *c, const uint8_t *d, int n) { for (int i = 0; i < n; i++) tsdemux_push(c, d + i * 188); }

static int h264_frame(uint8_t *d, bool key, int n)
{
    static const uint8_t head[] = { 0,0,0,1,0x09,0xF0, 0,0,0,1,0x67,0x4D,0x40,0x1E,0xEC,0xA0,0x5A,0x09,0x36,0x02,0x20,0x00,0x00,0x03,0x00,0x20,0x00,0x00,0x06,0x41,0xE2,0xC5,0xB2,0xC0, 0,0,0,1,0x68,0xCE,0x3C,0x80 };
    int o = key ? (int)sizeof head : 6;
    memcpy(d, head, (size_t)o);
    memcpy(d + o, "\0\0\0\1", 4);
    d[o + 4] = key ? 0x65 : 0x41;
    for (int i = o + 5; i < n; i++) d[i] = (uint8_t)(1 + rnd() % 255);
    return n;
}

static void t_es(void)
{
    static uint8_t v[100000];
    memset(got, 0, sizeof got);
    tsdemux *d = tsdemux_new(0, on_frame, NULL);
    esmux *m = esmux_new("x", to_demux, d);
    int a = esmux_add(m, CODEC_H264, NULL), b = esmux_add(m, CODEC_AAC, "eng");
    static uint32_t crc[600]; static int len[600];
    aframe af = { .codec = CODEC_AAC, .aot = 2, .rate = 48000, .rate_idx = 3, .channels = 2, .samples = 1024 };
    int64_t t0 = PTS_WRAP - 300 * 3600; /* the time stamps wrap */
    for (int i = 0; i < 500; i++) {
        int n = h264_frame(v, i % 25 == 0, 100 + (int)(rnd() % 60000));
        crc[i] = crc32_mpeg(v, (size_t)n); len[i] = n;
        esmux_write(m, a, t0 + i * 3600 + (i % 3) * 3600, t0 + i * 3600, i % 25 == 0, v, n);
        int l = 20 + (int)(rnd() % 500);
        aac_adts(&af, l, v);
        fill(v + 7, l);
        esmux_write(m, b, t0 + i * 1920, t0 + i * 1920, true, v, l + 7);
    }
    CHECK(got[0].n >= 499 && got[1].n == 500);
    for (int i = 0; i < 499; i++) CHECK(got[0].crc[i] == crc[i] && got[0].len[i] == len[i] && got[0].dts[i] - got[0].dts[0] == i * 3600 && got[0].pts[i] - got[0].dts[i] == (i % 3) * 3600);
    for (int i = 1; i < 500; i++) CHECK(got[1].pts[i] - got[1].pts[i - 1] == 1920);
    esmux_free(m);
    tsdemux_free(d);
}

static void t_mp4(void)
{
    static uint8_t v[5000];
    vparam vp = { .codec = CODEC_H264 };
    int n = h264_frame(v, true, 3000);
    vparam_scan(&vp, v, n);
    CHECK(vp.ready && vp.width == 720 && vp.height == 576);
    buf_t init = { 0 }, data = { 0 }, seg = { 0 };
    mp4_track t = { CODEC_H264, &vp, { 0 }, "eng" };
    mp4_init(&t, &init);
    mp4_sample s[10];
    for (int i = 0; i < 10; i++) {
        size_t at = data.len;
        n = h264_frame(v, i == 0, 500 + i);
        annexb_to_len(v, n, true, CODEC_H264, &data);
        s[i] = (mp4_sample){ i * 3600, 3600, i * 10, (int)(data.len - at), i == 0 };
    }
    mp4_fragment(1, 1LL << 40, s, 10, data.p, data.len, &seg);
    mp4_in in;
    mp4_frames fr;
    memset(&in, 0, sizeof in); memset(&fr, 0, sizeof fr);
    CHECK(mp4_in_init(&in, init.p, init.len) && in.n == 1 && in.t[0].codec == CODEC_H264 && in.t[0].v.width == 720 && !strcmp(in.t[0].lang, "eng"));
    CHECK(mp4_in_segment(&in, seg.p, seg.len, &fr) && fr.n == 10);
    for (int i = 0; i < fr.n; i++) CHECK(fr.f[i].dts == (1LL << 40) + i * 3600 && fr.f[i].pts - fr.f[i].dts == i * 10 && fr.f[i].key == (i == 0));
    /* damaged boxes must be refused, not followed */
    for (int i = 0; i < 20000; i++) {
        buf_t *b = i & 1 ? &seg : &init;
        size_t at = rnd() % TSR_MIN(b->len, 900);
        uint8_t was = b->p[at];
        b->p[at] = (uint8_t)rnd();
        mp4_in x;
        memset(&x, 0, sizeof x);
        if (mp4_in_init(&x, init.p, init.len)) { fr.n = 0; fr.data.len = 0; mp4_in_segment(&x, seg.p, i % 7 ? seg.len : rnd() % seg.len, &fr); }
        mp4_in_free(&x);
        b->p[at] = was;
    }
    mp4_in_free(&in); mp4_frames_free(&fr); vparam_free(&vp);
    buf_free(&init); buf_free(&data); buf_free(&seg);
}

/* Noise into everything that reads data from the network. */
static void nothing(void *c, const uint8_t *d, int n) { (void)c; (void)d; (void)n; }
static void rtp_nothing(void *c, const uint8_t *d, int n, uint32_t t, bool m, bool g, int64_t a) { (void)c; (void)d; (void)n; (void)t; (void)m; (void)g; (void)a; }
static void au_nothing(void *c, uint32_t t, bool k, const uint8_t *d, int n) { (void)c; (void)t; (void)k; (void)d; (void)n; }
static void t_noise(void)
{
    uint8_t p[2048];
    probe *pr = probe_new(NULL);
    tsdemux *d = tsdemux_new(0, on_frame, NULL);
    static uint8_t good[60][188];
    /* valid tables and streams as the starting point */
    buf_t b = { 0 };
    uint8_t s[SEC_MAX], body[64] = { 0, 1, 0xE1, 0 };
    sec_packetize(&b, 0, s, sec_build(s, 0, 1, 0, 0, 0, body, 4, false));
    hex_decode("E100F0001BE100F0000FE101F006" "0A04656E6700", body, 64);
    sec_packetize(&b, 256, s, sec_build(s, 2, 1, 0, 0, 0, body, 20, false));
    hex_decode("0001FF0001FC8014481201084C6F6E67204E616D6507416C7068612054", body, 64);
    sec_packetize(&b, 17, s, sec_build(s, 0x42, 1, 0, 0, 0, body, 29, true));
    int ng = (int)(b.len / 188);
    memcpy(good, b.p, b.len);
    int64_t t = now27();
    for (int i = 0; i < 300000; i++) {
        if (i % 4) { memcpy(p, good[rnd() % (unsigned)ng], 188); for (int k = (int)(rnd() % 3); k > 0; k--) p[rnd() % 188] = (uint8_t)rnd(); }
        else { fill(p, 188); if (i % 8) { p[1] &= 0x41; p[2] &= 0x13; } }
        p[0] = 0x47;
        probe_packet(pr, p, t += 1000);
        tsdemux_push(d, p);
        if (i % 1000 == 0) { probe_tick(pr, t); json *o = j_new(J_OBJ); probe_json_programs(pr, o); probe_json_pids(pr, o); probe_json_tr(pr, o); probe_json_tables(pr, o); j_free(o); }
    }
    probe_free(pr);
    tsdemux_free(d);
    buf_free(&b);
    for (int i = 0; i < 100000; i++) {
        int n = 1 + (int)(rnd() % 300);
        uint8_t *q = malloc((size_t)n); /* exact size: the sanitizer sees every step beyond */
        fill(q, n);
        aframe f;
        for (int c = CODEC_MPA; c <= CODEC_EAC3; c++) { if (n > 2) { q[0] = i & 1 ? 0xFF : 0x0B; q[1] = i & 1 ? (uint8_t)(q[1] | 0xF0) : 0x77; } aframe_parse(c, q, n, &f); }
        aac_parse_asc(q, n, &f);
        vparam v = { 0 };
        int ls;
        vparam_from_config(&v, i & 1 ? CODEC_H264 : CODEC_HEVC, q, n, &ls);
        vparam_free(&v);
        if (n > 8) { memcpy(q, "\0\0\1\x67", 4); v.codec = CODEC_H264; vparam_scan(&v, q, n); vparam_free(&v); memcpy(q, "\0\0\1\x42\1", 5); v.codec = CODEC_HEVC; vparam_scan(&v, q, n); vparam_free(&v); }
        json *j;
        if (n >= 3) { j = psi_section_json(0, q, 3); j_free(j); }
        if (n > 12) { q[1] = (uint8_t)(0xB0 | (n - 3) >> 8); q[2] = (uint8_t)(n - 3); static const uint8_t tid[] = { 0,1,2,0x40,0x42,0x4A,0x4E,0x50,0x70,0x73,0x80 }; q[0] = tid[i % 11]; j = psi_section_json(17, q, n); j_free(j); }
        free(q);
    }
    rtp_in *r = rtp_in_new(50, rtp_nothing, NULL);
    depay dp[4] = { { .codec = CODEC_H264, .rate = 90000 }, { .codec = CODEC_HEVC, .rate = 90000 }, { .codec = CODEC_AAC, .rate = 48000, .size_len = 13, .index_len = 3, .index_delta = 3 }, { .codec = CODEC_MPA, .rate = 90000 } };
    dp[2].aac = (aframe){ .codec = CODEC_AAC, .aot = 2, .rate = 48000, .rate_idx = 3, .channels = 2, .samples = 1024 };
    flv_in *fl = flv_in_new("x", nothing, NULL);
    for (int i = 0; i < 100000; i++) {
        int n = 1 + (int)(rnd() % 200);
        uint8_t *q = malloc((size_t)n);
        fill(q, n);
        depay_push(&dp[i & 3], q, n, rnd() % 5, i % 5 == 0, i % 31 == 0, au_nothing, NULL);
        flv_in_tag(fl, i & 1 ? 8 : 9, (uint32_t)i, q, n);
        if (n > 1) { q[0] = i & 1 ? 0xAF : i & 2 ? 0x17 : 0x90; q[1] &= 1; flv_in_tag(fl, i & 1 ? 8 : 9, (uint32_t)i, q, n); }
        q[0] = (uint8_t)(0x80 | (q[0] & 0x3f));
        rtp_in_push(r, q, n, (int64_t)i * 1000);
        rtp_in_poll(r, (int64_t)i * 1000);
        free(q);
    }
    for (int i = 0; i < 4; i++) depay_free(&dp[i]);
    flv_in_free(fl);
    rtp_in_free(r);
    checks++;
}

static int order[2000], norder;
static void on_rtp(void *c, const uint8_t *d, int n, uint32_t t, bool m, bool g, int64_t a) { (void)c; (void)n; (void)t; (void)m; (void)g; (void)a; if (norder < 2000) order[norder++] = (int)rd16(d); }
static void t_rtp(void)
{
    rtp_in *r = rtp_in_new(50, on_rtp, NULL);
    uint8_t p[14];
    int64_t t = 0;
    static int seq[1000];
    for (int i = 0; i < 1000; i++) seq[i] = i;
    for (int i = 0; i < 990; i += 10) { int k = seq[i]; seq[i] = seq[i + 7]; seq[i + 7] = k; } /* out of order */
    for (int i = 0; i < 1000; i++) {
        if (seq[i] == 500 || seq[i] == 501) continue; /* lost */
        rtp_put_header(p, 33, false, (uint16_t)(65000 + seq[i]), 0, 7);
        wr16(p + 12, (unsigned)seq[i]);
        rtp_in_push(r, p, 14, t += MS27(1));
        if (i % 100 == 5) rtp_in_push(r, p, 14, t); /* twice */
        rtp_in_poll(r, t);
    }
    rtp_in_poll(r, t + CLK27);
    bool ok = true;
    for (int i = 1; i < norder; i++) ok = ok && order[i] > order[i - 1];
    CHECK(ok && norder == 1000 - 7 - 2);
    CHECK(rtp_in_stats(r)->lost == 2 && rtp_in_stats(r)->duplicate >= 10);
    rtp_in_free(r);
}

static void t_config(void)
{
    char err[300];
    output_cfg c;
    const char *s = "{\"id\":\"x\",\"services\":[{\"input\":\"a\",\"streams\":[{\"pid\":5,\"out\":[100,200]}]}],\"psi\":{\"nit\":\"off\"}}";
    json *j = j_parse(s, strlen(s), err, sizeof err);
    CHECK(cf_parse(&output_schema, j, &c, err, sizeof err) && c.nsvc == 1 && c.svc[0].streams[0].nout == 2 && c.svc[0].streams[0].out[1] == 200 && c.psi.nit == TB_OFF && c.psi.pat_ms == 100 && c.svc[0].others);
    json *d = cf_dump(&output_schema, &c);
    output_cfg c2;
    CHECK(cf_parse(&output_schema, d, &c2, err, sizeof err));
    json *d2 = cf_dump(&output_schema, &c2);
    CHECK(j_equal(d, d2));
    cf_free(&output_schema, &c); cf_free(&output_schema, &c2);
    j_free(j); j_free(d); j_free(d2);
    static const char *const bad[][2] = { { "{\"bitrate\":\"x\"}", "bitrate" }, { "{\"bitrate\":1.5}", "bitrate" }, { "{\"rate_mode\":\"abr\"}", "rate_mode" }, { "{\"nothing\":1}", "nothing" },
        { "{\"services\":[{\"streams\":[{\"out\":[9000]}]}]}", "services[0].streams[0].out[0]" }, { "{\"services\":{}}", "services" }, { "[]", "object" } };
    for (int i = 0; i < ARRAY_LEN(bad); i++) {
        j = j_parse(bad[i][0], strlen(bad[i][0]), err, sizeof err);
        CHECK(!cf_parse(&output_schema, j, &c, err, sizeof err) && strstr(err, bad[i][1]));
        j_free(j);
    }
}

int main(int argc, char **argv)
{
    static const struct { const char *n; void (*f)(void); } t[] = { { "json", t_json }, { "text", t_text }, { "crypto", t_crypto }, { "sections", t_sections }, { "timeline", t_timeline }, { "clocks", t_clocks }, { "drift", t_drift },
        { "es", t_es }, { "mp4", t_mp4 }, { "rtp", t_rtp }, { "config", t_config }, { "noise", t_noise } };
    plat_init();
    for (int i = 0; i < ARRAY_LEN(t); i++) {
        if (argc > 1 && strcmp(argv[1], t[i].n)) continue;
        int f = failed;
        t[i].f();
        printf("%-10s %s\n", t[i].n, f == failed ? "ok" : "FAILED");
    }
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
