#include "plat.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <bcrypt.h>
#include <direct.h>
#include <process.h>
#include <fcntl.h>
#include <io.h>
#include <sddl.h>
#include <timeapi.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* ---------------------------------------------------------------- memory */

static void oom(size_t n)
{
    fprintf(stderr, "tsremux: out of memory (%zu bytes)\n", n);
    abort();
}

void *x_malloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) oom(n);
    return p;
}

void *x_calloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) oom(n * sz);
    return p;
}

void *x_realloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) oom(n);
    return p;
}

char *x_strndup(const char *s, size_t n)
{
    char *p = x_malloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *x_strdup(const char *s) { return x_strndup(s ? s : "", s ? strlen(s) : 0); }

char *x_sprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return x_strdup("");
    char *p = x_malloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

size_t x_strlcpy(char *dst, const char *src, size_t cap)
{
    size_t n = src ? strlen(src) : 0;
    if (cap) {
        size_t k = n < cap - 1 ? n : cap - 1;
        if (k) memcpy(dst, src, k);
        dst[k] = 0;
    }
    return n;
}

/* --------------------------------------------------------------- threads */

typedef struct { void (*fn)(void *); void *arg; int prio; char name[16]; } thr_boot;

#ifdef _WIN32

void mtx_init(mutex_t *m) { InitializeSRWLock(m); }
void mtx_free(mutex_t *m) { (void)m; }
void mtx_lock(mutex_t *m) { AcquireSRWLockExclusive(m); }
void mtx_unlock(mutex_t *m) { ReleaseSRWLockExclusive(m); }
void cnd_init(cond_t *c) { InitializeConditionVariable(c); }
void cnd_free(cond_t *c) { (void)c; }
void cnd_signal(cond_t *c) { WakeConditionVariable(c); }
void cnd_broadcast(cond_t *c) { WakeAllConditionVariable(c); }
bool cnd_wait_ms(cond_t *c, mutex_t *m, int ms) { return SleepConditionVariableSRW(c, m, ms < 0 ? 0 : (DWORD)ms, 0) != 0; }

static unsigned __stdcall thr_main(void *p)
{
    thr_boot b = *(thr_boot *)p;
    free(p);
    if (b.prio) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    b.fn(b.arg);
    return 0;
}

bool thr_start(thr_t *t, void (*fn)(void *), void *arg, const char *name, int prio)
{
    thr_boot *b = x_calloc(1, sizeof *b);
    b->fn = fn; b->arg = arg; b->prio = prio;
    x_strlcpy(b->name, name, sizeof b->name);
    *t = (HANDLE)_beginthreadex(NULL, 256 * 1024, thr_main, b, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!*t) { free(b); return false; }
    return true;
}

void thr_join(thr_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }

bool thr_detached(void (*fn)(void *), void *arg, const char *name)
{
    thr_t t;
    if (!thr_start(&t, fn, arg, name, 0)) return false;
    CloseHandle(t);
    return true;
}

#else

void mtx_init(mutex_t *m) { pthread_mutex_init(m, NULL); }
void mtx_free(mutex_t *m) { pthread_mutex_destroy(m); }
void mtx_lock(mutex_t *m) { pthread_mutex_lock(m); }
void mtx_unlock(mutex_t *m) { pthread_mutex_unlock(m); }

void cnd_init(cond_t *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}

void cnd_free(cond_t *c) { pthread_cond_destroy(c); }
void cnd_signal(cond_t *c) { pthread_cond_signal(c); }
void cnd_broadcast(cond_t *c) { pthread_cond_broadcast(c); }

bool cnd_wait_ms(cond_t *c, mutex_t *m, int ms)
{
    struct timespec ts;
    if (ms < 0) ms = 0;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, m, &ts) == 0;
}

static void *thr_main(void *p)
{
    thr_boot b = *(thr_boot *)p;
    free(p);
    pthread_setname_np(pthread_self(), b.name);
    if (b.prio) {
        struct sched_param sp = { .sched_priority = 20 };
        pthread_setschedparam(pthread_self(), SCHED_RR, &sp); /* needs CAP_SYS_NICE, optional */
    }
    b.fn(b.arg);
    return NULL;
}

static bool thr_create(thr_t *t, void (*fn)(void *), void *arg, const char *name, int prio, bool detached)
{
    thr_boot *b = x_calloc(1, sizeof *b);
    b->fn = fn; b->arg = arg; b->prio = prio;
    x_strlcpy(b->name, name, sizeof b->name);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 * 1024);
    if (detached) pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(t, &a, thr_main, b);
    pthread_attr_destroy(&a);
    if (r) { free(b); return false; }
    return true;
}

bool thr_start(thr_t *t, void (*fn)(void *), void *arg, const char *name, int prio)
{
    return thr_create(t, fn, arg, name, prio, false);
}

bool thr_detached(void (*fn)(void *), void *arg, const char *name)
{
    thr_t t;
    return thr_create(&t, fn, arg, name, 0, true);
}

void thr_join(thr_t t) { pthread_join(t, NULL); }

#endif

/* ---------------------------------------------------------------- clocks */

#ifdef _WIN32

static int64_t qpc_freq;

int64_t now27(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    int64_t s = c.QuadPart / qpc_freq, r = c.QuadPart % qpc_freq;
    return s * CLK27 + r * CLK27 / qpc_freq;
}

int64_t wall_ms(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t / 10000) - 11644473600000LL;
}

void sleep_ms(int ms) { Sleep(ms < 0 ? 0 : (DWORD)ms); }

struct ticker { HANDLE h; };

ticker *ticker_new(void)
{
    ticker *t = x_calloc(1, sizeof *t);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    t->h = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return t;
}

void ticker_free(ticker *t) { if (!t) return; if (t->h) CloseHandle(t->h); free(t); }

void ticker_sleep_us(ticker *t, int us)
{
    if (us <= 0) return;
    if (t->h) {
        LARGE_INTEGER d;
        d.QuadPart = -(LONGLONG)us * 10;
        if (SetWaitableTimerEx(t->h, &d, 0, NULL, NULL, NULL, 0)) { WaitForSingleObject(t->h, INFINITE); return; }
    }
    Sleep((DWORD)((us + 999) / 1000));
}

#else

int64_t now27(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * CLK27 + (int64_t)ts.tv_nsec * 27 / 1000;
}

int64_t wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sleep_ms(int ms)
{
    if (ms <= 0) return;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

struct ticker { int unused; };
ticker *ticker_new(void) { return x_calloc(1, sizeof(ticker)); }
void ticker_free(ticker *t) { free(t); }

void ticker_sleep_us(ticker *t, int us)
{
    (void)t;
    if (us <= 0) return;
    struct timespec ts = { us / 1000000, (long)(us % 1000000) * 1000L };
    clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
}

#endif

int64_t now_ms(void) { return now27() / 27000; }

/* ---------------------------------------------------------------- system */

void plat_init(void)
{
    static int done;
    if (done) return;
    done = 1;
#ifdef _WIN32
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    qpc_freq = f.QuadPart;
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    timeBeginPeriod(1);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
}

int plat_cpu_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}

void plat_random(void *buf, size_t n)
{
#ifdef _WIN32
    if (BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) return;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, (char *)buf + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if (got == n) return;
    }
#endif
    fprintf(stderr, "tsremux: no random numbers from the system\n");
    abort();
}

#ifdef _WIN32
static wchar_t *widen(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = x_malloc(sizeof(wchar_t) * (size_t)(n + 1));
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    w[n] = 0;
    return w;
}

void *dl_open(const char *path, char *err, size_t cap)
{
    wchar_t *w = widen(path);
    HMODULE h = LoadLibraryW(w);
    free(w);
    if (!h) snprintf(err, cap, "LoadLibrary failed, error %lu", GetLastError());
    return (void *)h;
}
void *dl_sym(void *h, const char *name) { return (void *)GetProcAddress((HMODULE)h, name); }
void dl_close(void *h) { if (h) FreeLibrary((HMODULE)h); }

FILE *f_open(const char *path, const char *mode)
{
    wchar_t *p = widen(path), *m = widen(mode);
    FILE *f = _wfopen(p, m);
    free(p); free(m);
    return f;
}

static bool one_dir(const char *path)
{
    wchar_t *w = widen(path);
    bool ok = CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
    free(w);
    return ok;
}

bool f_exists(const char *path)
{
    wchar_t *w = widen(path);
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES;
}

bool f_remove(const char *path)
{
    wchar_t *w = widen(path);
    bool ok = DeleteFileW(w) != 0;
    free(w);
    return ok;
}

static int64_t ft_ms(FILETIME ft)
{
    return (int64_t)((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000) - 11644473600000LL;
}

int64_t f_mtime(const char *path)
{
    wchar_t *w = widen(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    bool ok = GetFileAttributesExW(w, GetFileExInfoStandard, &d) != 0;
    free(w);
    return ok ? ft_ms(d.ftLastWriteTime) : -1;
}

int f_list(const char *dir, void (*cb)(void *, const char *, int64_t, int64_t), void *ctx)
{
    char *pat = x_sprintf("%s\\*", dir);
    wchar_t *w = widen(pat);
    free(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(w, &fd);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char name[1024];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL)) continue;
        cb(ctx, name, ((int64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, ft_ms(fd.ftLastWriteTime));
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

#else

void *dl_open(const char *path, char *err, size_t cap)
{
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) x_strlcpy(err, dlerror(), cap);
    return h;
}
void *dl_sym(void *h, const char *name) { return dlsym(h, name); }
void dl_close(void *h) { if (h) dlclose(h); }

FILE *f_open(const char *path, const char *mode) { return fopen(path, mode); }
static bool one_dir(const char *path) { return mkdir(path, 0755) == 0 || errno == EEXIST; }
bool f_exists(const char *path) { return access(path, F_OK) == 0; }
bool f_remove(const char *path) { return unlink(path) == 0; }

int64_t f_mtime(const char *path)
{
    struct stat st;
    if (stat(path, &st)) return -1;
    return (int64_t)st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000;
}

int f_list(const char *dir, void (*cb)(void *, const char *, int64_t, int64_t), void *ctx)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char *p = x_sprintf("%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            cb(ctx, e->d_name, st.st_size, (int64_t)st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000);
            n++;
        }
        free(p);
    }
    closedir(d);
    return n;
}

#endif

bool f_mkdirs(const char *path)
{
    char *p = x_strdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/' && *s != '\\') continue;
        if (s[-1] == ':') continue; /* C:\ */
        char c = *s;
        *s = 0;
        one_dir(p);
        *s = c;
    }
    bool ok = one_dir(p);
    free(p);
    return ok;
}

uint8_t *f_read_all(const char *path, size_t *len, size_t max)
{
    FILE *f = f_open(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536, n = 0;
    uint8_t *p = x_malloc(cap + 1);
    for (;;) {
        size_t r = fread(p + n, 1, cap - n, f);
        n += r;
        if (n < cap) break;
        if (cap >= max) { free(p); fclose(f); return NULL; }
        cap *= 2;
        p = x_realloc(p, cap + 1);
    }
    fclose(f);
    p[n] = 0;
    if (len) *len = n;
    return p;
}

bool f_write_atomic(const char *path, const void *data, size_t len, bool secret)
{
    char *tmp = x_sprintf("%s.tmp", path);
#ifdef _WIN32
    FILE *f = NULL;
    if (!secret) f = f_open(tmp, "wb");
    else { /* for the system, administrators and the owner only, whatever the directory passes on */
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, FALSE };
        wchar_t *w = widen(tmp);
        DeleteFileW(w); /* a file left behind would keep its old rights */
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;OW)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) {
            HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            LocalFree(sa.lpSecurityDescriptor);
            int fd = h != INVALID_HANDLE_VALUE ? _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY) : -1;
            if (fd >= 0) f = _fdopen(fd, "wb");
        }
        free(w);
    }
#else
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, secret ? 0600 : 0644);
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
#endif
    bool ok = f != NULL;
    if (f) {
        ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
#ifndef _WIN32
        ok = ok && fsync(fileno(f)) == 0;
#endif
        ok = fclose(f) == 0 && ok;
    }
    if (ok) {
#ifdef _WIN32
        wchar_t *a = widen(tmp), *b = widen(path);
        ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        free(a); free(b);
#else
        ok = rename(tmp, path) == 0;
#endif
    }
    if (!ok) f_remove(tmp);
    free(tmp);
    return ok;
}
