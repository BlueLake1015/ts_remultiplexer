/* RTSP 1.0: client for reception and publishing, server for viewers. */
#ifndef TSR_RTSP_H
#define TSR_RTSP_H
#include "fan.h"
#include "rtp.h"

enum { RTSP_AUTO, RTSP_TCP, RTSP_UDP };
typedef struct {
    void *ctx;
    void (*ts)(void *ctx, const uint8_t *d, int n, int64_t arrival);   /* transport stream bytes */
    void (*connected)(void *ctx, const char *what);
} rtsp_cb;
/* Receives until the stop flag is set or an error occurs. */
bool rtsp_receive(const char *url, int transport, bool verify, int jitter_ms, const char *iface, const rtsp_cb *cb,
                  rtp_stats *stats, const volatile int *stop, char *err, size_t cap);

/* Publishing (ANNOUNCE, RECORD) over the TCP connection. */
typedef struct rtsp_push rtsp_push;
rtsp_push *rtsp_push_open(const char *url, bool verify, const volatile int *stop, char *err, size_t cap);
bool rtsp_push_send(rtsp_push *p, const uint8_t *rtp, int n);
void rtsp_push_close(rtsp_push *p);

/* The server finds a stream by its path; blocks of the fan are RTP packets with TS. */
typedef struct rtsp_server rtsp_server;
typedef fan_sub *(*rtsp_find)(void *ctx, const char *path);
rtsp_server *rtsp_server_new(const char *bind, int port, rtsp_find find, void *ctx, char *err, size_t cap);
void rtsp_server_free(rtsp_server *s);
int rtsp_server_sessions(rtsp_server *s);
#endif
