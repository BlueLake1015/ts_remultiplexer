/* RTMP: client (play and publish) and server (ingest and play). */
#ifndef TSR_RTMP_H
#define TSR_RTMP_H
#include "fan.h"
#include "sock.h"

typedef struct rtmp rtmp;
/* publish: send tags to the server; otherwise receive them. */
rtmp *rtmp_open(const char *url, bool publish, bool verify, const volatile int *stop, char *err, size_t cap);
void rtmp_close(rtmp *r);
bool rtmp_send(rtmp *r, int type, uint32_t ts, const uint8_t *d, int n);
/* Reads until an audio, video or script message comes. Returns its type, 0 at the end. */
int rtmp_recv(rtmp *r, uint32_t *ts, const uint8_t **d, int *n, char *err, size_t cap);

typedef struct {
    void *ctx;
    /* A publisher wants app/key: returns a handle or NULL to refuse. */
    void *(*publish)(void *ctx, const char *path, const char *peer);
    bool (*tag)(void *handle, int type, uint32_t ts, const uint8_t *d, int n);  /* false: disconnect */
    void (*unpublish)(void *handle);
    fan_sub *(*play)(void *ctx, const char *path);   /* blocks are FLV tag bodies */
} rtmp_server_cb;
typedef struct rtmp_server rtmp_server;
rtmp_server *rtmp_server_new(const char *bind, int port, const rtmp_server_cb *cb, char *err, size_t cap);
void rtmp_server_free(rtmp_server *s);
#endif
