/* RTP: reordering on reception, depacketising of elementary streams. */
#ifndef TSR_RTP_H
#define TSR_RTP_H
#include "../ts/es.h"

typedef struct { int64_t received, lost, reordered, duplicate; } rtp_stats;
typedef struct rtp_in rtp_in;
typedef void (*rtp_cb)(void *ctx, const uint8_t *payload, int n, uint32_t ts, bool marker, bool gap, int64_t arrival);
rtp_in *rtp_in_new(int wait_ms, rtp_cb cb, void *ctx);
void rtp_in_free(rtp_in *r);
bool rtp_in_push(rtp_in *r, const uint8_t *d, int n, int64_t arrival); /* false: not RTP */
void rtp_in_poll(rtp_in *r, int64_t now);   /* gives up on packets that are too late */
const rtp_stats *rtp_in_stats(const rtp_in *r);
bool rtp_header(const uint8_t *d, int n, int *off, int *len, int *pt); /* payload within the packet */
void rtp_put_header(uint8_t h[12], int pt, bool marker, uint16_t seq, uint32_t ts, uint32_t ssrc);

/* Payload formats: H.264 (RFC 6184), H.265 (RFC 7798), AAC (RFC 3640), MPEG audio (RFC 2250). */
typedef struct {
    int codec, rate;                 /* RTP clock */
    int size_len, index_len, index_delta;
    aframe aac;
    vparam ps;
    buf_t au; bool bad, open; uint32_t au_ts;
} depay;
/* The frame callback gets Annex B or whole audio frames and the RTP time stamp. */
typedef void (*depay_cb)(void *ctx, uint32_t ts, bool key, const uint8_t *d, int n);
void depay_push(depay *p, const uint8_t *d, int n, uint32_t ts, bool marker, bool gap, depay_cb cb, void *ctx);
void depay_free(depay *p);
#endif
