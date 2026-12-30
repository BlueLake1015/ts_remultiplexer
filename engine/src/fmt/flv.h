/* FLV tag bodies as RTMP carries them, including enhanced RTMP for HEVC. */
#ifndef TSR_FLV_H
#define TSR_FLV_H
#include "../ts/es.h"

enum { FLV_AUDIO = 8, FLV_VIDEO = 9, FLV_SCRIPT = 18 };

/* Tag bodies to a transport stream. */
typedef struct flv_in flv_in;
flv_in *flv_in_new(const char *name, ts_out_cb cb, void *ctx);
void flv_in_free(flv_in *f);
void flv_in_tag(flv_in *f, int type, uint32_t ts_ms, const uint8_t *d, int n);

/* A transport stream to tag bodies. */
typedef void (*flv_tag_cb)(void *ctx, int type, uint32_t ts_ms, bool header, bool key, const uint8_t *d, int n);
typedef struct flv_out flv_out;
flv_out *flv_out_new(int sid, flv_tag_cb cb, void *ctx);
void flv_out_free(flv_out *f);
void flv_out_ts(flv_out *f, const uint8_t *pkt);
/* Repeats the configuration tags, for a new viewer. */
void flv_out_headers(flv_out *f, flv_tag_cb cb, void *ctx);
const char *flv_out_problem(const flv_out *f); /* streams that RTMP cannot carry, or NULL */
#endif
