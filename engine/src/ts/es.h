/* Elementary streams in and out of a transport stream. */
#ifndef TSR_ES_H
#define TSR_ES_H

#include "codec.h"

/* ---- transport stream to frames ---- */
typedef struct {
    int track, codec;          /* track: index into tsdemux_tracks */
    int64_t pts, dts;          /* 90 kHz, continuous over the wrap of 33 bits */
    bool key;
    const uint8_t *data; int len;
    const aframe *af;          /* audio */
} es_frame;
typedef struct { int pid, codec, kind; char lang[4]; } es_track;
typedef struct tsdemux tsdemux;
typedef void (*es_frame_cb)(void *ctx, const es_frame *f);
/* Only the streams of service sid, or of the first service when 0. */
tsdemux *tsdemux_new(int sid, es_frame_cb cb, void *ctx);
void tsdemux_free(tsdemux *d);
void tsdemux_push(tsdemux *d, const uint8_t *pkt);
int tsdemux_tracks(const tsdemux *d, const es_track **t);
int tsdemux_generation(const tsdemux *d);  /* changes with the list of tracks */

/* ---- frames to transport stream ---- */
typedef struct esmux esmux;
typedef void (*ts_out_cb)(void *ctx, const uint8_t *pkts, int count);
esmux *esmux_new(const char *service_name, ts_out_cb cb, void *ctx);
void esmux_free(esmux *m);
int esmux_add(esmux *m, int codec, const char *lang);   /* returns the track */
/* Video in Annex B, AAC with ADTS headers. Times in 90 kHz. */
void esmux_write(esmux *m, int track, int64_t pts, int64_t dts, bool key, const uint8_t *d, int n);
void esmux_discontinuity(esmux *m);

#endif
