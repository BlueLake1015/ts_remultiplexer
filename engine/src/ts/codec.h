/* Elementary stream formats: parameter sets, frame headers, configuration records. */
#ifndef TSR_CODEC_H
#define TSR_CODEC_H

#include "ts.h"

/* ---- NAL units ---- */
/* Next NAL unit of an Annex B stream: sets *nal and returns its length, -1 at the end. */
int nal_next(const uint8_t *d, int n, int *pos, const uint8_t **nal);
void annexb_to_len(const uint8_t *d, int n, bool skip_ps, int codec, buf_t *out);  /* 4-byte lengths */
bool len_to_annexb(const uint8_t *d, int n, int len_size, buf_t *out);
bool nal_is_key(int codec, const uint8_t *d, int n);     /* access unit in Annex B */
bool nal_has_aud(int codec, const uint8_t *d, int n);
extern const uint8_t aud_h264[6], aud_hevc[7];

typedef struct {
    int codec;
    buf_t vps, sps, pps;                 /* the first of each kind, without start code */
    int width, height;
    uint8_t ptl[12];                     /* HEVC profile, tier, level */
    int chroma, depth_l, depth_c, sublayers;
    bool ready, changed;
} vparam;
void vparam_free(vparam *v);
/* Collects parameter sets from an access unit. Sets changed when they are new. */
void vparam_scan(vparam *v, const uint8_t *annexb, int n);
void vparam_config(const vparam *v, buf_t *out);          /* avcC or hvcC body */
bool vparam_from_config(vparam *v, int codec, const uint8_t *cfg, int n, int *len_size);
void vparam_annexb(const vparam *v, buf_t *out);          /* parameter sets with start codes */
void vparam_codec_string(const vparam *v, char *out, size_t cap); /* RFC 6381 */

/* ---- audio ---- */
typedef struct {
    int codec, rate, channels, samples, size;   /* size of the frame in bytes */
    int aot, rate_idx, hdr;                     /* AAC */
    int fscod, bsid, bsmod, acmod, lfe, brc;    /* AC-3 */
} aframe;
/* Parses the frame header at d. Returns false when there is none. */
bool aframe_parse(int codec, const uint8_t *d, int n, aframe *f);
void aac_asc(const aframe *f, uint8_t out[2]);
bool aac_parse_asc(const uint8_t *d, int n, aframe *f);
void aac_adts(const aframe *f, int payload, uint8_t out[7]);
void aframe_codec_string(const aframe *f, char *out, size_t cap);

#endif
