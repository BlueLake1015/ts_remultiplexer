#include "sock.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <iphlpapi.h>
#include <wincrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/md5.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/threading.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

/* ------------------------------------------------------------- addresses */

bool addr_resolve(const char *host, int port, int type, addr_t *out)
{
    struct addrinfo h, *r = NULL;
    char p[8];
    memset(&h, 0, sizeof h);
    h.ai_family = AF_UNSPEC;
    h.ai_socktype = type;
    h.ai_flags = AI_NUMERICSERV | (str_empty(host) ? AI_PASSIVE : 0);
    snprintf(p, sizeof p, "%d", port);
    if (str_empty(host)) h.ai_family = AF_INET;
    if (getaddrinfo(str_empty(host) ? NULL : host, p, &h, &r) || !r) return false;
    struct addrinfo *use = r;
    for (struct addrinfo *i = r; i; i = i->ai_next) if (i->ai_family == AF_INET) { use = i; break; }
    memset(out, 0, sizeof *out);
    memcpy(&out->a, use->ai_addr, use->ai_addrlen);
    out->len = (int)use->ai_addrlen;
    freeaddrinfo(r);
    return true;
}

bool addr_is_multicast(const addr_t *a)
{
    if (a->a.ss_family == AF_INET) return (ntohl(((const struct sockaddr_in *)&a->a)->sin_addr.s_addr) >> 28) == 14;
    if (a->a.ss_family == AF_INET6) return ((const struct sockaddr_in6 *)&a->a)->sin6_addr.s6_addr[0] == 0xff;
    return false;
}

int addr_port(const addr_t *a)
{
    return ntohs(a->a.ss_family == AF_INET6 ? ((const struct sockaddr_in6 *)&a->a)->sin6_port : ((const struct sockaddr_in *)&a->a)->sin_port);
}
void addr_set_port(addr_t *a, int port)
{
    if (a->a.ss_family == AF_INET6) ((struct sockaddr_in6 *)&a->a)->sin6_port = htons((uint16_t)port);
    else ((struct sockaddr_in *)&a->a)->sin_port = htons((uint16_t)port);
}

void addr_text(const addr_t *a, char *out, size_t cap)
{
    char h[64] = "?";
    if (a->a.ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&a->a)->sin6_addr, h, sizeof h);
        snprintf(out, cap, "[%s]:%d", h, addr_port(a));
    } else {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)&a->a)->sin_addr, h, sizeof h);
        snprintf(out, cap, "%s:%d", h, addr_port(a));
    }
}

/* --------------------------------------------------------------- sockets */

#ifdef _WIN32
#define SOCK_ERRNO WSAGetLastError()
#define E_AGAIN(e) ((e) == WSAEWOULDBLOCK)
#define E_INPROGRESS(e) ((e) == WSAEWOULDBLOCK || (e) == WSAEINPROGRESS)
void sock_close(sock_t s) { if (s != SOCK_BAD) closesocket(s); }
void sock_shutdown(sock_t s) { if (s != SOCK_BAD) shutdown(s, SD_BOTH); }
const char *sock_error(char *b, size_t cap)
{
    DWORD e = (DWORD)WSAGetLastError();
    if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0x409, b, (DWORD)cap, NULL)) snprintf(b, cap, "error %lu", e);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r' || b[n - 1] == '.')) b[--n] = 0;
    return b;
}
bool sock_nonblock(sock_t s, bool on) { u_long v = on; return ioctlsocket(s, FIONBIO, &v) == 0; }
int sock_wait(sock_t s, bool wr, int ms)
{
    WSAPOLLFD p = { s, (SHORT)(wr ? POLLOUT : POLLIN), 0 };
    int r = WSAPoll(&p, 1, ms);
    return r > 0 ? 1 : r;
}
#else
#define SOCK_ERRNO errno
#define E_AGAIN(e) ((e) == EAGAIN || (e) == EWOULDBLOCK || (e) == EINTR)
#define E_INPROGRESS(e) ((e) == EINPROGRESS)
void sock_close(sock_t s) { if (s >= 0) close(s); }
void sock_shutdown(sock_t s) { if (s >= 0) shutdown(s, SHUT_RDWR); }
const char *sock_error(char *b, size_t cap) { x_strlcpy(b, strerror(errno), cap); return b; }
bool sock_nonblock(sock_t s, bool on)
{
    int f = fcntl(s, F_GETFL, 0);
    return f >= 0 && fcntl(s, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK) == 0;
}
int sock_wait(sock_t s, bool wr, int ms)
{
    struct pollfd p = { s, (short)(wr ? POLLOUT : POLLIN), 0 };
    int r = poll(&p, 1, ms);
    if (r < 0 && errno == EINTR) return 0;
    return r > 0 ? 1 : r;
}
#endif

static void opt(sock_t s, int lvl, int name, int v) { setsockopt(s, lvl, name, (const char *)&v, sizeof v); }

static sock_t new_sock(int af, int type)
{
#ifdef _WIN32
    return WSASocketW(af, type, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    return socket(af, type | SOCK_CLOEXEC, 0);
#endif
}

/* An interface is given by name or by one of its addresses. */
static unsigned iface_index(const char *n, struct in_addr *v4)
{
    v4->s_addr = htonl(INADDR_ANY);
    if (str_empty(n)) return 0;
#ifdef _WIN32
    if (inet_pton(AF_INET, n, v4) == 1) return 0;
    ULONG sz = 32768;
    IP_ADAPTER_ADDRESSES *l = x_malloc(sz);
    unsigned idx = 0;
    ULONG r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, l, &sz);
    if (r == ERROR_BUFFER_OVERFLOW) { l = x_realloc(l, sz); r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, l, &sz); }
    for (IP_ADAPTER_ADDRESSES *a = r ? NULL : l; a; a = a->Next) {
        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name, sizeof name, NULL, NULL);
        if (strcmp(name, n)) continue;
        idx = a->IfIndex ? a->IfIndex : a->Ipv6IfIndex;
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next)
            if (u->Address.lpSockaddr->sa_family == AF_INET) { *v4 = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr; break; }
    }
    free(l);
    return idx;
#else
    struct ifaddrs *l, *i;
    bool byaddr = inet_pton(AF_INET, n, v4) == 1;
    unsigned idx = byaddr ? 0 : if_nametoindex(n);
    if (getifaddrs(&l)) return idx;
    for (i = l; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        struct in_addr a = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if (byaddr ? a.s_addr == v4->s_addr : !strcmp(i->ifa_name, n)) { *v4 = a; idx = if_nametoindex(i->ifa_name); break; }
    }
    freeifaddrs(l);
    return idx;
#endif
}

static bool set_iface_err(const char *iface, unsigned idx, const struct in_addr *v4, char *err, size_t cap)
{
    if (str_empty(iface) || idx || v4->s_addr != htonl(INADDR_ANY)) return false;
    snprintf(err, cap, "no interface \"%s\"", iface);
    return true;
}

sock_t udp_rx_open(const char *host, int port, const char *iface, const char *source, int rcvbuf, char *err, size_t cap)
{
    addr_t a;
    char e[128];
    struct in_addr v4;
    unsigned idx = iface_index(iface, &v4);
    if (set_iface_err(iface, idx, &v4, err, cap)) return SOCK_BAD;
    if (!addr_resolve(host, port, SOCK_DGRAM, &a)) { snprintf(err, cap, "cannot resolve \"%s\"", host); return SOCK_BAD; }
    bool mc = addr_is_multicast(&a);
    sock_t s = new_sock(a.a.ss_family, SOCK_DGRAM);
    if (s == SOCK_BAD) { snprintf(err, cap, "socket: %s", sock_error(e, sizeof e)); return s; }
    if (mc) opt(s, SOL_SOCKET, SO_REUSEADDR, 1);
#ifdef _WIN32
    else opt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    opt(s, SOL_SOCKET, SO_RCVBUFFORCE, rcvbuf);
    opt(s, SOL_SOCKET, SO_TIMESTAMPNS, 1);
#endif
    opt(s, SOL_SOCKET, SO_RCVBUF, rcvbuf);
    addr_t b = a;
#ifdef _WIN32
    if (mc) { /* Windows cannot bind to a group */
        if (a.a.ss_family == AF_INET) ((struct sockaddr_in *)&b.a)->sin_addr.s_addr = htonl(INADDR_ANY);
        else memset(&((struct sockaddr_in6 *)&b.a)->sin6_addr, 0, 16);
    }
#else
    if (mc && a.a.ss_family == AF_INET) opt(s, IPPROTO_IP, IP_MULTICAST_ALL, 0);
#endif
    if (bind(s, (struct sockaddr *)&b.a, (socklen_t)b.len)) {
        char t[80];
        addr_text(&b, t, sizeof t);
        snprintf(err, cap, "cannot bind to %s: %s", t, sock_error(e, sizeof e));
        sock_close(s);
        return SOCK_BAD;
    }
    if (mc) {
        int r;
        if (a.a.ss_family == AF_INET) {
            struct in_addr g = ((struct sockaddr_in *)&a.a)->sin_addr, src;
            if (!str_empty(source) && inet_pton(AF_INET, source, &src) == 1) {
                struct ip_mreq_source m;
                memset(&m, 0, sizeof m);
                m.imr_multiaddr = g; m.imr_sourceaddr = src; m.imr_interface = v4;
                r = setsockopt(s, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, (const char *)&m, sizeof m);
            } else {
#ifdef _WIN32
                struct ip_mreq m;
                m.imr_multiaddr = g; m.imr_interface = v4;
#else
                struct ip_mreqn m;
                m.imr_multiaddr = g; m.imr_address = v4; m.imr_ifindex = (int)idx;
#endif
                r = setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&m, sizeof m);
            }
        } else {
            struct ipv6_mreq m;
            m.ipv6mr_multiaddr = ((struct sockaddr_in6 *)&a.a)->sin6_addr;
            m.ipv6mr_interface = idx;
            r = setsockopt(s, IPPROTO_IPV6, IPV6_JOIN_GROUP, (const char *)&m, sizeof m);
        }
        if (r) { snprintf(err, cap, "cannot join %s: %s", host, sock_error(e, sizeof e)); sock_close(s); return SOCK_BAD; }
    }
    return s;
}

sock_t udp_tx_open(const addr_t *to, const char *iface, int ttl, int tos, int src_port, bool loop, char *err, size_t cap)
{
    char e[128];
    struct in_addr v4;
    unsigned idx = iface_index(iface, &v4);
    if (set_iface_err(iface, idx, &v4, err, cap)) return SOCK_BAD;
    bool v6 = to->a.ss_family == AF_INET6;
    sock_t s = new_sock(to->a.ss_family, SOCK_DGRAM);
    if (s == SOCK_BAD) { snprintf(err, cap, "socket: %s", sock_error(e, sizeof e)); return s; }
    opt(s, SOL_SOCKET, SO_SNDBUF, 4 << 20);
#ifndef _WIN32
    opt(s, SOL_SOCKET, SO_SNDBUFFORCE, 4 << 20);
#endif
    if (v6) {
        opt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl);
        opt(s, IPPROTO_IPV6, IPV6_UNICAST_HOPS, TSR_MAX(ttl, 64));
        opt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, loop);
        if (idx) opt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, (int)idx);
    } else {
        opt(s, IPPROTO_IP, IP_MULTICAST_TTL, ttl);
        opt(s, IPPROTO_IP, IP_MULTICAST_LOOP, loop);
        if (tos) opt(s, IPPROTO_IP, IP_TOS, tos);
        if (v4.s_addr != htonl(INADDR_ANY)) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&v4, sizeof v4);
    }
    if (src_port || (!v6 && v4.s_addr != htonl(INADDR_ANY))) {
        addr_t b;
        memset(&b, 0, sizeof b);
        b.a.ss_family = to->a.ss_family;
        b.len = v6 ? (int)sizeof(struct sockaddr_in6) : (int)sizeof(struct sockaddr_in);
        if (!v6) ((struct sockaddr_in *)&b.a)->sin_addr = v4;
        addr_set_port(&b, src_port);
        if (bind(s, (struct sockaddr *)&b.a, (socklen_t)b.len)) {
            snprintf(err, cap, "cannot bind to port %d: %s", src_port, sock_error(e, sizeof e));
            sock_close(s);
            return SOCK_BAD;
        }
    }
    sock_nonblock(s, true);
    return s;
}

int udp_recv_batch(sock_t s, udp_batch *b, int ms)
{
    int r = sock_wait(s, false, ms);
    if (r <= 0) return r;
#ifdef _WIN32
    int n = 0;
    while (n < UDP_BATCH) {
        int l = recv(s, (char *)b->d[n], UDP_MTU, 0);
        if (l < 0) {
            int e = WSAGetLastError();
            if (e == WSAEMSGSIZE) l = UDP_MTU;
            else if (e == WSAECONNRESET) continue; /* an ICMP message about something we sent */
            else return n ? n : e == WSAEWOULDBLOCK ? 0 : -1;
        }
        b->len[n] = l;
        b->t[n++] = now27();
        u_long more = 0;
        if (ioctlsocket(s, FIONREAD, &more) || !more) break;
    }
    return n;
#else
    struct mmsghdr m[UDP_BATCH];
    struct iovec io[UDP_BATCH];
    char ctl[UDP_BATCH][64];
    memset(m, 0, sizeof m);
    for (int i = 0; i < UDP_BATCH; i++) {
        io[i].iov_base = b->d[i]; io[i].iov_len = UDP_MTU;
        m[i].msg_hdr.msg_iov = &io[i]; m[i].msg_hdr.msg_iovlen = 1;
        m[i].msg_hdr.msg_control = ctl[i]; m[i].msg_hdr.msg_controllen = sizeof ctl[i];
    }
    r = recvmmsg(s, m, UDP_BATCH, MSG_DONTWAIT, NULL);
    if (r < 0) return E_AGAIN(errno) ? 0 : -1;
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    int64_t now = now27();
    for (int i = 0; i < r; i++) {
        b->len[i] = (int)m[i].msg_len;
        b->t[i] = now;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m[i].msg_hdr); c; c = CMSG_NXTHDR(&m[i].msg_hdr, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
                struct timespec ts;
                memcpy(&ts, CMSG_DATA(c), sizeof ts);
                int64_t age = ((int64_t)rt.tv_sec - ts.tv_sec) * CLK27 + ((int64_t)rt.tv_nsec - ts.tv_nsec) * 27 / 1000;
                if (age > 0 && age < CLK27) b->t[i] = now - age;
            }
    }
    return r;
#endif
}

int udp_send_batch(sock_t s, const addr_t *to, const udp_msg *v, int n)
{
    int sent = 0;
#ifdef _WIN32
    for (; sent < n; sent++)
        if (sendto(s, (const char *)v[sent].d, v[sent].len, 0, (const struct sockaddr *)&to->a, to->len) < 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK || sock_wait(s, true, 2) != 1) break;
            if (sendto(s, (const char *)v[sent].d, v[sent].len, 0, (const struct sockaddr *)&to->a, to->len) < 0) break;
        }
#else
    while (sent < n) {
        struct mmsghdr m[64];
        struct iovec io[64];
        int k = TSR_MIN(n - sent, 64);
        memset(m, 0, sizeof m[0] * (size_t)k);
        for (int i = 0; i < k; i++) {
            io[i].iov_base = (void *)v[sent + i].d; io[i].iov_len = (size_t)v[sent + i].len;
            m[i].msg_hdr.msg_iov = &io[i]; m[i].msg_hdr.msg_iovlen = 1;
            m[i].msg_hdr.msg_name = (void *)&to->a; m[i].msg_hdr.msg_namelen = (socklen_t)to->len;
        }
        int r = sendmmsg(s, m, (unsigned)k, 0);
        if (r <= 0) {
            if (E_AGAIN(errno) && sock_wait(s, true, 2) == 1) continue;
            break;
        }
        sent += r;
    }
#endif
    return sent;
}

/* ------------------------------------------------------------------- TCP */

sock_t tcp_listen(const char *bindto, int port, char *err, size_t cap)
{
    addr_t a;
    char e[128];
    if (!addr_resolve(bindto, port, SOCK_STREAM, &a)) { snprintf(err, cap, "cannot resolve \"%s\"", bindto); return SOCK_BAD; }
    sock_t s = new_sock(a.a.ss_family, SOCK_STREAM);
    if (s == SOCK_BAD) { snprintf(err, cap, "socket: %s", sock_error(e, sizeof e)); return s; }
#ifdef _WIN32
    opt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    opt(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    if (bind(s, (struct sockaddr *)&a.a, (socklen_t)a.len) || listen(s, 128)) {
        snprintf(err, cap, "cannot listen on %s:%d: %s", str_empty(bindto) ? "0.0.0.0" : bindto, port, sock_error(e, sizeof e));
        sock_close(s);
        return SOCK_BAD;
    }
    return s;
}

sock_t tcp_accept(sock_t l, addr_t *from)
{
    socklen_t n = sizeof from->a;
    memset(from, 0, sizeof *from);
#ifdef _WIN32
    sock_t s = accept(l, (struct sockaddr *)&from->a, &n);
#else
    sock_t s = accept4(l, (struct sockaddr *)&from->a, &n, SOCK_CLOEXEC);
#endif
    from->len = (int)n;
    if (s != SOCK_BAD) opt(s, IPPROTO_TCP, TCP_NODELAY, 1);
    return s;
}

struct conn {
    sock_t s;
    const volatile int *stop;
    int timeout;
    bool expired;
    bool tls;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config cfg;     /* client side only */
};

struct tls_server { mbedtls_ssl_config cfg; mbedtls_x509_crt crt; mbedtls_pk_context key; };

/* ---- random numbers and mutexes for mbedTLS ---- */

static int rng(void *ctx, unsigned char *out, size_t n) { (void)ctx; plat_random(out, n); return 0; }

#ifdef MBEDTLS_THREADING_ALT
static void m_init(mbedtls_threading_mutex_t *m) { InitializeSRWLock(&m->lock); m->valid = 1; }
static void m_free(mbedtls_threading_mutex_t *m) { m->valid = 0; }
static int m_lock(mbedtls_threading_mutex_t *m) { AcquireSRWLockExclusive(&m->lock); return 0; }
static int m_unlock(mbedtls_threading_mutex_t *m) { ReleaseSRWLockExclusive(&m->lock); return 0; }
#endif

static mbedtls_x509_crt ca_store;
static mutex_t tls_mtx;
static volatile int tls_state; /* 0 new, 1 being set up, 2 ready */

static void tls_setup(void)
{
    if (at_load(&tls_state) == 2) return;
    static volatile int once;
    if (at_add(&once, 1) == 1) {
        mtx_init(&tls_mtx);
#ifdef MBEDTLS_THREADING_ALT
        mbedtls_threading_set_alt(m_init, m_free, m_lock, m_unlock);
#endif
        psa_crypto_init();
        mbedtls_x509_crt_init(&ca_store);
#ifdef _WIN32
        HCERTSTORE st = CertOpenSystemStoreW(0, L"ROOT");
        PCCERT_CONTEXT c = NULL;
        while (st && (c = CertEnumCertificatesInStore(st, c))) mbedtls_x509_crt_parse_der(&ca_store, c->pbCertEncoded, c->cbCertEncoded);
        if (st) CertCloseStore(st, 0);
#else
        static const char *const f[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem" };
        const char *env = getenv("SSL_CERT_FILE");
        if (env) mbedtls_x509_crt_parse_file(&ca_store, env);
        else for (int i = 0; i < ARRAY_LEN(f); i++) if (f_exists(f[i])) { mbedtls_x509_crt_parse_file(&ca_store, f[i]); break; }
#endif
        at_store(&tls_state, 2);
    } else while (at_load(&tls_state) != 2) sleep_ms(1);
}

/* Waits in slices so that a stop request is seen. 1 ready, -1 failed or time over. */
static int conn_wait(conn *c, bool wr)
{
    int64_t end = now_ms() + c->timeout;
    for (;;) {
        if (c->stop && at_load(c->stop)) return -1;
        int64_t left = end - now_ms();
        if (left <= 0) { c->expired = true; return -1; }
        int r = sock_wait(c->s, wr, (int)TSR_MIN(left, 100));
        if (r) return r;
    }
}

static int raw_read(conn *c, void *d, int n)
{
    for (;;) {
        int r = (int)recv(c->s, d, (size_t)n, 0);
        if (r >= 0) return r;
        if (!E_AGAIN(SOCK_ERRNO) || conn_wait(c, false) < 0) return -1;
    }
}

static int raw_write(conn *c, const void *d, int n)
{
    for (;;) {
#ifdef _WIN32
        int r = send(c->s, d, n, 0);
#else
        int r = (int)send(c->s, d, (size_t)n, MSG_NOSIGNAL);
#endif
        if (r > 0) return r;
        if (!E_AGAIN(SOCK_ERRNO) || conn_wait(c, true) < 0) return -1;
    }
}

static int bio_send(void *ctx, const unsigned char *d, size_t n) { int r = raw_write(ctx, d, (int)n); return r > 0 ? r : MBEDTLS_ERR_SSL_CONN_EOF; }
static int bio_recv(void *ctx, unsigned char *d, size_t n) { int r = raw_read(ctx, d, (int)n); return r >= 0 ? r : MBEDTLS_ERR_SSL_CONN_EOF; }

static bool handshake(conn *c, char *err, size_t cap)
{
    int r;
    while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (err) {
            char t[128];
            uint32_t v = mbedtls_ssl_get_verify_result(&c->ssl);
            if (v && v != 0xFFFFFFFFu) snprintf(err, cap, "TLS: the certificate is not trusted (0x%x)", v);
            else { mbedtls_strerror(r, t, sizeof t); snprintf(err, cap, "TLS: %s", c->expired ? "time over" : t); }
        }
        return false;
    }
    return true;
}

conn *conn_open(const char *host, int port, bool tls, bool verify, int timeout, const volatile int *stop, char *err, size_t cap)
{
    addr_t a;
    char e[128];
    if (tls) tls_setup();
    if (!addr_resolve(host, port, SOCK_STREAM, &a)) { snprintf(err, cap, "cannot resolve \"%s\"", host); return NULL; }
    sock_t s = new_sock(a.a.ss_family, SOCK_STREAM);
    if (s == SOCK_BAD) { snprintf(err, cap, "socket: %s", sock_error(e, sizeof e)); return NULL; }
    conn *c = x_calloc(1, sizeof *c);
    c->s = s; c->stop = stop; c->timeout = timeout;
    sock_nonblock(s, true);
    opt(s, IPPROTO_TCP, TCP_NODELAY, 1);
    opt(s, SOL_SOCKET, SO_KEEPALIVE, 1);
    if (connect(s, (struct sockaddr *)&a.a, (socklen_t)a.len) && !E_INPROGRESS(SOCK_ERRNO)) {
        snprintf(err, cap, "cannot connect to %s:%d: %s", host, port, sock_error(e, sizeof e));
        conn_close(c);
        return NULL;
    }
    int so = 0;
    socklen_t sl = sizeof so;
    if (conn_wait(c, true) < 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so, &sl) || so) {
        if (so) {
#ifdef _WIN32
            WSASetLastError(so);
#else
            errno = so;
#endif
            sock_error(e, sizeof e);
        }
        snprintf(err, cap, "cannot connect to %s:%d: %s", host, port, so ? e : "time over");
        conn_close(c);
        return NULL;
    }
    if (tls) {
        c->tls = true;
        mbedtls_ssl_init(&c->ssl);
        mbedtls_ssl_config_init(&c->cfg);
        mbedtls_ssl_config_defaults(&c->cfg, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_rng(&c->cfg, rng, NULL);
        mbedtls_ssl_conf_ca_chain(&c->cfg, &ca_store, NULL);
        mbedtls_ssl_conf_authmode(&c->cfg, verify ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
        if (mbedtls_ssl_setup(&c->ssl, &c->cfg) || mbedtls_ssl_set_hostname(&c->ssl, host)) { snprintf(err, cap, "TLS: setup failed"); conn_close(c); return NULL; }
        mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
        if (!handshake(c, err, cap)) { conn_close(c); return NULL; }
    }
    return c;
}

conn *conn_from(sock_t s, tls_server *t, const volatile int *stop)
{
    conn *c = x_calloc(1, sizeof *c);
    c->s = s; c->stop = stop; c->timeout = 15000;
    sock_nonblock(s, true);
    if (t) {
        c->tls = true;
        mbedtls_ssl_init(&c->ssl);
        mbedtls_ssl_config_init(&c->cfg);
        if (mbedtls_ssl_setup(&c->ssl, &t->cfg)) { conn_close(c); return NULL; }
        mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
        if (!handshake(c, NULL, 0)) { conn_close(c); return NULL; }
    }
    return c;
}

void conn_close(conn *c)
{
    if (!c) return;
    if (c->tls) {
        c->timeout = 200;
        mbedtls_ssl_close_notify(&c->ssl);
        mbedtls_ssl_free(&c->ssl);
        mbedtls_ssl_config_free(&c->cfg);
    }
    sock_close(c->s);
    free(c);
}

void conn_set_timeout(conn *c, int ms) { c->timeout = ms; }
sock_t conn_sock(const conn *c) { return c->s; }
bool conn_timed_out(const conn *c) { return c->expired; }

int conn_read(conn *c, void *d, int n)
{
    c->expired = false;
    if (!c->tls) return raw_read(c, d, n);
    for (;;) {
        int r = mbedtls_ssl_read(&c->ssl, d, (size_t)n);
        if (r >= 0) return r;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;
        return r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? 0 : -1;
    }
}

bool conn_read_full(conn *c, void *d, int n)
{
    uint8_t *p = d;
    while (n > 0) {
        int r = conn_read(c, p, n);
        if (r <= 0) return false;
        p += r; n -= r;
    }
    return true;
}

bool conn_write(conn *c, const void *d, size_t n)
{
    const uint8_t *p = d;
    c->expired = false;
    while (n) {
        int k = (int)TSR_MIN(n, 1u << 20), r;
        if (!c->tls) r = raw_write(c, p, k);
        else {
            r = mbedtls_ssl_write(&c->ssl, p, (size_t)k);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        }
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

int conn_poll(conn *c, int ms)
{
    if (c->tls && mbedtls_ssl_get_bytes_avail(&c->ssl) > 0) return 1;
    return sock_wait(c->s, false, ms);
}

tls_server *tls_server_new(const char *cert, const char *key, char *err, size_t cap)
{
    tls_setup();
    tls_server *t = x_calloc(1, sizeof *t);
    mbedtls_ssl_config_init(&t->cfg);
    mbedtls_x509_crt_init(&t->crt);
    mbedtls_pk_init(&t->key);
    size_t cn = 0, kn = 0;
    uint8_t *c = f_read_all(cert, &cn, 1 << 20), *k = f_read_all(key, &kn, 1 << 20);
    char m[128] = "";
    int r = -1;
    if (!c || !k) snprintf(m, sizeof m, "cannot read %s", c ? key : cert);
    else if ((r = mbedtls_x509_crt_parse(&t->crt, c, cn + 1)) || (r = mbedtls_pk_parse_key(&t->key, k, kn + 1, NULL, 0, rng, NULL))
             || (r = mbedtls_ssl_config_defaults(&t->cfg, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
             || (r = mbedtls_ssl_conf_own_cert(&t->cfg, &t->crt, &t->key))) mbedtls_strerror(r, m, sizeof m);
    free(c); free(k);
    if (r) { snprintf(err, cap, "TLS certificate: %s", m); tls_server_free(t); return NULL; }
    mbedtls_ssl_conf_rng(&t->cfg, rng, NULL);
    return t;
}

void tls_server_free(tls_server *t)
{
    if (!t) return;
    mbedtls_ssl_config_free(&t->cfg);
    mbedtls_x509_crt_free(&t->crt);
    mbedtls_pk_free(&t->key);
    free(t);
}

/* ------------------------------------------------------------ interfaces */

json *net_interfaces(void)
{
    json *arr = j_new(J_ARR);
#ifdef _WIN32
    ULONG sz = 65536;
    IP_ADAPTER_ADDRESSES *l = x_malloc(sz);
    ULONG r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, l, &sz);
    if (r == ERROR_BUFFER_OVERFLOW) { l = x_realloc(l, sz); r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, l, &sz); }
    for (IP_ADAPTER_ADDRESSES *a = r ? NULL : l; a; a = a->Next) {
        char n[256], t[64];
        WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, n, sizeof n, NULL, NULL);
        json *o = j_push(arr, j_new(J_OBJ)), *ad = j_new(J_ARR);
        j_sets(o, "name", n);
        j_setb(o, "up", a->OperStatus == IfOperStatusUp);
        j_setb(o, "multicast", !(a->Flags & IP_ADAPTER_NO_MULTICAST));
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            struct sockaddr *sa = u->Address.lpSockaddr;
            if (sa->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)sa)->sin_addr, t, sizeof t);
            else inet_ntop(AF_INET6, &((struct sockaddr_in6 *)sa)->sin6_addr, t, sizeof t);
            j_push(ad, j_new_str(t));
        }
        j_set(o, "addresses", ad);
    }
    free(l);
#else
    struct ifaddrs *l;
    if (getifaddrs(&l)) return arr;
    for (struct ifaddrs *i = l; i; i = i->ifa_next) {
        json *o = NULL;
        J_EACH(k, arr) if (!strcmp(j_str(k, "name", ""), i->ifa_name)) o = k;
        if (!o) {
            o = j_push(arr, j_new(J_OBJ));
            j_sets(o, "name", i->ifa_name);
            j_setb(o, "up", i->ifa_flags & IFF_UP);
            j_setb(o, "multicast", i->ifa_flags & IFF_MULTICAST);
            j_set(o, "addresses", j_new(J_ARR));
        }
        char t[64];
        if (!i->ifa_addr) continue;
        if (i->ifa_addr->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, t, sizeof t);
        else if (i->ifa_addr->sa_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr, t, sizeof t);
        else continue;
        j_push(j_get(o, "addresses"), j_new_str(t));
    }
    freeifaddrs(l);
#endif
    return arr;
}

/* --------------------------------------------------------------- digests */

void md5_hex(const char *s, char out[33])
{
    uint8_t d[16];
    mbedtls_md5((const unsigned char *)s, strlen(s), d);
    for (int i = 0; i < 16; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
}
void sha256(const void *d, size_t n, uint8_t out[32]) { mbedtls_sha256(d, n, out, 0); }
void pbkdf2_sha256(const char *pw, const uint8_t *salt, int sl, int it, uint8_t out[32])
{
    tls_setup();
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const unsigned char *)pw, strlen(pw), salt, (size_t)sl, (unsigned)it, 32, out);
}
