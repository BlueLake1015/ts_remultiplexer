/* HTTP/1.1 client and server. */
#ifndef TSR_HTTP_H
#define TSR_HTTP_H
#include "sock.h"

typedef struct http_client http_client;
typedef struct { char user_agent[128]; char headers[1024]; bool verify; int timeout_ms; } http_opts;
http_client *http_new(const http_opts *o, const volatile int *stop);
void http_free(http_client *h);
/* Reads a whole resource. range_len -1: everything. Returns the status when it is one of
 * success (2xx), else 0 and a message.
 * final_url (optional, freed by the caller) is the address after redirections. */
int http_get(http_client *h, const char *url, int64_t range_from, int64_t range_len, size_t max, buf_t *body, char **final_url, char *err, size_t cap);
/* A stream without end: the callback returns false to stop. */
int http_stream(http_client *h, const char *url, bool (*cb)(void *ctx, const uint8_t *d, int n), void *ctx, char *err, size_t cap);

/* ---- server ---- */
typedef struct {
    char method[8];
    char path[1024], query[1024];
    char host[256], cookie[2048], auth[512], ctype[128], origin[256], peer[80];
    bool keep_alive, secure;
    const char *body; size_t body_len;
    char *all_headers;
} http_req;
typedef struct {
    int status;
    char ctype[64];
    char extra[1024];             /* further header lines, each with \r\n */
    const void *data; size_t len; /* not copied; owner released after sending */
    void (*release)(void *owner); void *owner;
    bool no_cache;
} http_res;
typedef void (*http_handler)(void *ctx, const http_req *rq, http_res *rs);
typedef struct http_server http_server;
http_server *http_server_new(const char *bind, int port, tls_server *tls, int max_conn, size_t max_body, http_handler fn, void *ctx, char *err, size_t cap);
void http_server_free(http_server *s);   /* waits for the requests in progress */
void http_res_copy(http_res *r, int status, const char *ctype, const void *d, size_t n);
void http_res_take(http_res *r, int status, const char *ctype, char *text); /* frees text later */
#endif
