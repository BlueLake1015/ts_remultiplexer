/* UDP and TCP sockets, and connections with or without TLS. */
#ifndef TSR_SOCK_H
#define TSR_SOCK_H
#include "../base/util.h"

typedef struct { struct sockaddr_storage a; int len; } addr_t;
bool addr_resolve(const char *host, int port, int socktype, addr_t *out);
bool addr_is_multicast(const addr_t *a);
void addr_text(const addr_t *a, char *out, size_t cap);
int addr_port(const addr_t *a);
void addr_set_port(addr_t *a, int port);

void sock_close(sock_t s);
void sock_shutdown(sock_t s);
const char *sock_error(char *buf, size_t cap);
bool sock_nonblock(sock_t s, bool on);
/* Waits until the socket can be read (or written). 1 ready, 0 time over, -1 error. */
int sock_wait(sock_t s, bool wr, int ms);

/* A receiving socket: joins the group when host is multicast. source: SSM or NULL. */
sock_t udp_rx_open(const char *host, int port, const char *iface, const char *source, int rcvbuf, char *err, size_t cap);
sock_t udp_tx_open(const addr_t *to, const char *iface, int ttl, int tos, int src_port, bool loop, char *err, size_t cap);
/* Receives up to max datagrams of up to 2048 bytes. Returns their number, 0 after
 * the time, -1 on error. times: arrival in 27 MHz ticks. */
#define UDP_BATCH 64
#define UDP_MTU 2048
typedef struct { uint8_t d[UDP_BATCH][UDP_MTU]; int len[UDP_BATCH]; int64_t t[UDP_BATCH]; } udp_batch;
int udp_recv_batch(sock_t s, udp_batch *b, int ms);
/* Sends count datagrams of equal or different length; returns how many left. */
typedef struct { const uint8_t *d; int len; } udp_msg;
int udp_send_batch(sock_t s, const addr_t *to, const udp_msg *m, int n);

sock_t tcp_listen(const char *bind, int port, char *err, size_t cap);
sock_t tcp_accept(sock_t l, addr_t *from);

/* ---- a connection ---- */
typedef struct conn conn;
typedef struct tls_server tls_server;
/* stop: polled while waiting; a value other than 0 ends every call with an error. */
conn *conn_open(const char *host, int port, bool tls, bool verify, int timeout_ms, const volatile int *stop, char *err, size_t cap);
conn *conn_from(sock_t s, tls_server *tls, const volatile int *stop);
void conn_close(conn *c);
void conn_set_timeout(conn *c, int ms);
int conn_read(conn *c, void *d, int n);            /* >0 bytes, 0 closed, -1 error or time over */
bool conn_read_full(conn *c, void *d, int n);
bool conn_write(conn *c, const void *d, size_t n);
/* 1 when data waits, 0 after ms, -1 on error */
int conn_poll(conn *c, int ms);
sock_t conn_sock(const conn *c);
bool conn_timed_out(const conn *c);

tls_server *tls_server_new(const char *cert_file, const char *key_file, char *err, size_t cap);
void tls_server_free(tls_server *t);

/* Network interfaces as JSON: name, addresses, multicast, up. */
json *net_interfaces(void);

/* ---- digests, through mbedTLS ---- */
void md5_hex(const char *s, char out[33]);
void sha256(const void *d, size_t n, uint8_t out[32]);
void pbkdf2_sha256(const char *pw, const uint8_t *salt, int salt_len, int iter, uint8_t out[32]);
#endif
