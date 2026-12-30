/* Fragmented MP4 (CMAF) as MPEG-DASH and HLS use it. */
#ifndef TSR_MP4_H
#define TSR_MP4_H
#include "../ts/es.h"

/* ---- writing: one track per file ---- */
typedef struct { int64_t dts; int dur, cts, size; bool key; } mp4_sample;
typedef struct {
    int codec;
    const vparam *v;           /* video */
    aframe a;                  /* audio */
    char lang[4];
} mp4_track;                   /* time scale: 90000 */
void mp4_init(const mp4_track *t, buf_t *out);
void mp4_fragment(uint32_t seq, int64_t base_dts, const mp4_sample *s, int n, const uint8_t *data, size_t len, buf_t *out);

/* ---- reading ---- */
typedef struct {
    int id, codec, ls;
    uint32_t scale;
    vparam v;
    aframe a;
    char lang[4];
    uint32_t def_dur, def_size, def_flags;
} mp4_in_track;
typedef struct { mp4_in_track t[8]; int n; bool encrypted; } mp4_in;
void mp4_in_free(mp4_in *m);
bool mp4_in_init(mp4_in *m, const uint8_t *d, size_t n);
/* Frames ready for esmux_write; times in 90 kHz. */
typedef struct { int track; int64_t pts, dts; bool key; size_t off; int len; } mp4_frame;
typedef struct { mp4_frame *f; int n, cap; buf_t data; } mp4_frames;
bool mp4_in_segment(mp4_in *m, const uint8_t *d, size_t n, mp4_frames *out);
void mp4_frames_free(mp4_frames *f);
#endif
