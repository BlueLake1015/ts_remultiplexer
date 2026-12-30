/* Platform layer: threads, atomics, clocks, sockets, files. Linux and Windows. */
#ifndef TSR_PLAT_H
#define TSR_PLAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <intrin.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
typedef SRWLOCK mutex_t;
typedef CONDITION_VARIABLE cond_t;
typedef HANDLE thr_t;
#define PRINTF_FMT(a, b)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <strings.h>
#include <sys/socket.h>
typedef int sock_t;
#define SOCK_BAD (-1)
typedef pthread_mutex_t mutex_t;
typedef pthread_cond_t cond_t;
typedef pthread_t thr_t;
#define PRINTF_FMT(a, b) __attribute__((format(printf, a, b)))
#endif

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define TSR_MIN(a, b) ((a) < (b) ? (a) : (b))
#define TSR_MAX(a, b) ((a) > (b) ? (a) : (b))
#define TSR_CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

/* ---- memory: the engine treats an allocation failure as fatal ---- */
void *x_malloc(size_t n);
void *x_calloc(size_t n, size_t sz);
void *x_realloc(void *p, size_t n);
char *x_strdup(const char *s);
char *x_strndup(const char *s, size_t n);
char *x_sprintf(const char *fmt, ...) PRINTF_FMT(1, 2);
size_t x_strlcpy(char *dst, const char *src, size_t cap);

/* ---- mutex, condition, thread ---- */
void mtx_init(mutex_t *m);
void mtx_free(mutex_t *m);
void mtx_lock(mutex_t *m);
void mtx_unlock(mutex_t *m);
void cnd_init(cond_t *c);
void cnd_free(cond_t *c);
void cnd_signal(cond_t *c);
void cnd_broadcast(cond_t *c);
/* Returns false when the time ran out. */
bool cnd_wait_ms(cond_t *c, mutex_t *m, int ms);

/* prio 1 asks for real-time scheduling where the process may have it. */
bool thr_start(thr_t *t, void (*fn)(void *), void *arg, const char *name, int prio);
void thr_join(thr_t t);
/* A thread that nobody joins. */
bool thr_detached(void (*fn)(void *), void *arg, const char *name);

/* ---- atomics ---- */
#ifdef _WIN32
static __inline int64_t at_load64(const volatile int64_t *p) { int64_t v = *p; _ReadWriteBarrier(); return v; }
static __inline void at_store64(volatile int64_t *p, int64_t v) { _ReadWriteBarrier(); *p = v; }
static __inline int64_t at_add64(volatile int64_t *p, int64_t v) { return _InterlockedExchangeAdd64(p, v) + v; }
static __inline int at_load(const volatile int *p) { int v = *p; _ReadWriteBarrier(); return v; }
static __inline void at_store(volatile int *p, int v) { _InterlockedExchange((volatile long *)p, v); }
static __inline int at_add(volatile int *p, int v) { return (int)_InterlockedExchangeAdd((volatile long *)p, v) + v; }
static __inline void at_fence(void) { MemoryBarrier(); }
#else
static inline int64_t at_load64(const volatile int64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void at_store64(volatile int64_t *p, int64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline int64_t at_add64(volatile int64_t *p, int64_t v) { return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL); }
static inline int at_load(const volatile int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void at_store(volatile int *p, int v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
static inline int at_add(volatile int *p, int v) { return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL); }
static inline void at_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* ---- clocks ---- */
#define CLK27 27000000LL
#define MS27(ms) ((int64_t)(ms) * 27000LL)
int64_t now27(void);      /* monotonic, 27 MHz ticks */
int64_t now_ms(void);     /* monotonic, ms */
int64_t wall_ms(void);    /* UTC, ms since 1970 */
void sleep_ms(int ms);
/* Periodic high-resolution sleeper for the output workers. */
typedef struct ticker ticker;
ticker *ticker_new(void);
void ticker_free(ticker *t);
void ticker_sleep_us(ticker *t, int us);

/* ---- system ---- */
void plat_init(void);     /* sockets, timer resolution, SIGPIPE */
int plat_cpu_count(void);
void plat_random(void *buf, size_t n);
void *dl_open(const char *path, char *err, size_t errcap);
void *dl_sym(void *h, const char *name);
void dl_close(void *h);

/* ---- files; paths are UTF-8 on every platform ---- */
#include <stdio.h>
FILE *f_open(const char *path, const char *mode);
uint8_t *f_read_all(const char *path, size_t *len, size_t max);
bool f_write_atomic(const char *path, const void *data, size_t len, bool secret);
bool f_mkdirs(const char *path);
bool f_exists(const char *path);
bool f_remove(const char *path);
int64_t f_mtime(const char *path);
/* Calls cb for every regular file in a directory. */
int f_list(const char *dir, void (*cb)(void *ctx, const char *name, int64_t size, int64_t mtime), void *ctx);

#endif
