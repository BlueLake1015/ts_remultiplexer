/* MPEG-2 transport stream packets, PES headers, sections and descriptors. */
#ifndef TSR_TS_H
#define TSR_TS_H

#include "../base/util.h"

#define TS_SIZE 188
#define PID_PAT 0x0000
#define PID_CAT 0x0001
#define PID_NIT 0x0010
#define PID_SDT 0x0011   /* and BAT */
#define PID_EIT 0x0012
#define PID_RST 0x0013
#define PID_TDT 0x0014   /* and TOT */
#define PID_NULL 0x1FFF
#define PCR_WRAP (((int64_t)1 << 33) * 300)
#define PTS_WRAP ((int64_t)1 << 33)

static inline int ts_pid(const uint8_t *p) { return (p[1] & 0x1f) << 8 | p[2]; }
static inline void ts_set_pid(uint8_t *p, int pid) { p[1] = (uint8_t)((p[1] & 0xe0) | (pid >> 8 & 0x1f)); p[2] = (uint8_t)pid; }
static inline bool ts_tei(const uint8_t *p) { return p[1] & 0x80; }
static inline bool ts_pusi(const uint8_t *p) { return p[1] & 0x40; }
static inline int ts_scr(const uint8_t *p) { return p[3] >> 6; }
static inline bool ts_has_af(const uint8_t *p) { return p[3] & 0x20; }
static inline bool ts_has_payload(const uint8_t *p) { return p[3] & 0x10; }
static inline int ts_cc(const uint8_t *p) { return p[3] & 0x0f; }
static inline void ts_set_cc(uint8_t *p, int cc) { p[3] = (uint8_t)((p[3] & 0xf0) | (cc & 0x0f)); }
/* Offset of the payload, 188 when there is none. */
int ts_payload_off(const uint8_t *p);
static inline bool ts_discontinuity(const uint8_t *p) { return ts_has_af(p) && p[4] > 0 && (p[5] & 0x80); }
static inline bool ts_random_access(const uint8_t *p) { return ts_has_af(p) && p[4] > 0 && (p[5] & 0x40); }
static inline bool ts_has_pcr(const uint8_t *p) { return ts_has_af(p) && p[4] >= 7 && p[4] <= 183 && (p[5] & 0x10); }
int64_t ts_pcr(const uint8_t *p);                 /* 27 MHz, only when ts_has_pcr */
void ts_set_pcr(uint8_t *p, int64_t pcr);
void ts_null(uint8_t *p);
void ts_pcr_only(uint8_t *p, int pid, int cc, int64_t pcr, bool disc);
/* The shortest signed way from b to a on a counter of the given wrap. */
static inline int64_t wrap_diff(int64_t a, int64_t b, int64_t wrap)
{
    int64_t d = (a - b) % wrap;
    if (d < 0) d += wrap;
    return d >= wrap / 2 ? d - wrap : d;
}

/* PES header at the start of a payload; -1 for a missing PTS or DTS. */
typedef struct { int stream_id, hdr_len, pes_len; int64_t pts, dts; bool aligned; } pes_hdr;
bool pes_parse(const uint8_t *d, int n, pes_hdr *h);
void pes_put_ts(uint8_t *p, int marker, int64_t ts);

/* ---- sections ---- */
#define SEC_MAX 4096
typedef struct { uint8_t buf[SEC_MAX]; int len; int cc; bool on; } sect_asm;
typedef void (*sect_cb)(void *ctx, int pid, const uint8_t *sec, int len);
void sect_reset(sect_asm *a);
void sect_push(sect_asm *a, const uint8_t *pkt, sect_cb cb, void *ctx);
static inline int sec_len(const uint8_t *s) { return ((s[1] & 0x0f) << 8 | s[2]) + 3; }
/* Long-form section with CRC. Returns the length or -1 when it is too long. */
int sec_build(uint8_t *out, int table_id, int ext, int version, int num, int last, const uint8_t *body, int n, bool dvb_private);
bool sec_crc_ok(const uint8_t *s, int len);
bool sec_has_crc(const uint8_t *s);
/* Appends the packets of a section to b; the counters are set on sending. */
void sec_packetize(buf_t *b, int pid, const uint8_t *sec, int len);

/* ---- descriptors ---- */
/* Finds a tag in a descriptor loop; returns the descriptor or NULL. */
const uint8_t *desc_find(const uint8_t *d, int n, int tag, const uint8_t *after);
#define DESC_EACH(p, d, n) \
    for (const uint8_t *p = (d), *p##_e = (d) + (n); p##_e - p >= 2 && p##_e - p >= 2 + p[1]; p += 2 + p[1])
/* DVB text to UTF-8 (caller frees) and back. */
char *dvb_text(const uint8_t *d, int n);
int dvb_put_text(uint8_t *out, int cap, const char *utf8);

/* What a stream of a programme is. */
enum { ES_OTHER, ES_VIDEO, ES_AUDIO, ES_SUBTITLE, ES_DATA };
enum { CODEC_NONE, CODEC_MPEG1V, CODEC_MPEG2V, CODEC_H264, CODEC_HEVC, CODEC_MPA, CODEC_AAC, CODEC_AAC_LATM, CODEC_AC3, CODEC_EAC3, CODEC_DTS, CODEC_AC4, CODEC_VVC, CODEC_OPUS };
typedef struct { int kind, codec; const char *name; char lang[4]; } es_desc;
es_desc es_describe(int stream_type, const uint8_t *desc, int n);
static inline bool codec_is_video(int c) { return c == CODEC_MPEG1V || c == CODEC_MPEG2V || c == CODEC_H264 || c == CODEC_HEVC || c == CODEC_VVC; }

/* ---- BCD and MJD times of SI ---- */
int64_t si_time_parse(const uint8_t *p);   /* 5 bytes, -1 when undefined */
void si_time_put(uint8_t *p, int64_t utc);
int bcd_dec(int v);
int bcd_enc(int v);

/* ---- 204-byte packets ---- */
void rs204_init(void);
void rs204_parity(const uint8_t *pkt188, uint8_t *parity16);

#endif
