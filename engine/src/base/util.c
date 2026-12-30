#include "util.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- buffer */

void buf_free(buf_t *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }

uint8_t *buf_reserve(buf_t *b, size_t extra)
{
    if (b->len + extra > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 256;
        while (c < b->len + extra) c *= 2;
        b->p = x_realloc(b->p, c);
        b->cap = c;
    }
    return b->p + b->len;
}

void buf_put(buf_t *b, const void *d, size_t n)
{
    if (!n) return;
    memcpy(buf_reserve(b, n), d, n);
    b->len += n;
}

void buf_puts(buf_t *b, const char *s) { buf_put(b, s, strlen(s)); }

void buf_printf(buf_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    buf_reserve(b, (size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf((char *)b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void buf_drop(buf_t *b, size_t n)
{
    if (n >= b->len) { b->len = 0; return; }
    memmove(b->p, b->p + n, b->len - n);
    b->len -= n;
}

void buf_be16(buf_t *b, unsigned v) { uint8_t t[2]; wr16(t, v); buf_put(b, t, 2); }
void buf_be24(buf_t *b, unsigned v) { uint8_t t[3]; wr24(t, v); buf_put(b, t, 3); }
void buf_be32(buf_t *b, uint32_t v) { uint8_t t[4]; wr32(t, v); buf_put(b, t, 4); }
void buf_be64(buf_t *b, uint64_t v) { buf_be32(b, (uint32_t)(v >> 32)); buf_be32(b, (uint32_t)v); }

char *buf_str(buf_t *b)
{
    buf_u8(b, 0);
    char *s = (char *)b->p;
    b->p = NULL;
    b->len = b->cap = 0;
    return s;
}

/* ------------------------------------------------------------------ text */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int hex_decode(const char *s, uint8_t *out, int cap)
{
    int n = 0, hi = -1;
    if (!s) return 0;
    if (s[0] == '0' && (s[1] | 32) == 'x') s += 2;
    for (; *s; s++) {
        if (isspace((unsigned char)*s) || *s == ':' || *s == '-' || *s == ',') continue;
        int v = hexval((unsigned char)*s);
        if (v < 0) return -1;
        if (hi < 0) { hi = v; continue; }
        if (n >= cap) return -1;
        out[n++] = (uint8_t)(hi << 4 | v);
        hi = -1;
    }
    return hi < 0 ? n : -1;
}

void hex_encode(const uint8_t *d, size_t n, char *out)
{
    static const char h[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) { *out++ = h[d[i] >> 4]; *out++ = h[d[i] & 15]; }
    *out = 0;
}

static const char b64c[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *b64_encode(const uint8_t *d, size_t n)
{
    char *o = x_malloc((n + 2) / 3 * 4 + 1), *q = o;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        *q++ = b64c[v >> 18]; *q++ = b64c[v >> 12 & 63];
        *q++ = i + 1 < n ? b64c[v >> 6 & 63] : '=';
        *q++ = i + 2 < n ? b64c[v & 63] : '=';
    }
    *q = 0;
    return o;
}

int b64_decode(const char *s, size_t n, uint8_t *out, int cap)
{
    uint32_t v = 0;
    int bits = 0, o = 0;
    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)s[i];
        const char *p = c ? strchr(b64c, c) : NULL;
        if (c == '-') p = b64c + 62;
        if (c == '_') p = b64c + 63;
        if (!p) { if (c == '=') break; continue; }
        v = v << 6 | (uint32_t)(p - b64c);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(v >> bits);
        }
    }
    return o;
}

bool str_starts(const char *s, const char *p) { return s && strncmp(s, p, strlen(p)) == 0; }
bool str_ends(const char *s, const char *x)
{
    size_t a = s ? strlen(s) : 0, b = strlen(x);
    return a >= b && strcmp(s + a - b, x) == 0;
}
bool str_empty(const char *s) { return !s || !*s; }

char *str_trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    return s;
}

static uint32_t crc_tab[256];

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = c & 0x80000000u ? c << 1 ^ 0x04C11DB7u : c << 1;
        crc_tab[i] = c;
    }
}

uint32_t crc32_mpeg(const uint8_t *d, size_t n)
{
    if (!crc_tab[1]) crc_init(); /* idempotent: a race writes the same values */
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = c << 8 ^ crc_tab[(c >> 24 ^ *d++) & 0xff];
    return c;
}

uint64_t hash64(const void *d, size_t n, uint64_t h)
{
    const uint8_t *p = d;
    if (!h) h = 14695981039346656037ULL;
    while (n--) { h ^= *p++; h *= 1099511628211ULL; }
    return h;
}

int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400) + (*m <= 2);
}

int64_t time_parse(const char *s)
{
    int v[6] = { 0, 1, 1, 0, 0, 0 }, f = 0;
    static const int w[6] = { 4, 2, 2, 2, 2, 2 };
    if (!s) return -1;
    while (isspace((unsigned char)*s)) s++;
    for (; f < 6; f++) {
        if (f && (*s == '-' || *s == ':' || *s == 'T' || *s == 't' || (*s == ' ' && isdigit((unsigned char)s[1]))))
            s++;
        if (!isdigit((unsigned char)*s)) break;
        int x = 0;
        for (int i = 0; i < w[f]; i++, s++) {
            if (!isdigit((unsigned char)*s)) return -1;
            x = x * 10 + (*s - '0');
        }
        v[f] = x;
    }
    if (f < 3 || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 60) return -1;
    int64_t t = days_from_civil(v[0], v[1], v[2]) * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
    if (*s == '.') { s++; while (isdigit((unsigned char)*s)) s++; }
    while (*s == ' ') s++;
    if (*s == '+' || *s == '-') {
        int sign = *s++ == '-' ? -1 : 1, z[4], n = 0;
        for (; *s && n < 4; s++) if (isdigit((unsigned char)*s)) z[n++] = *s - '0'; else if (*s != ':') break;
        if (n >= 2) t -= sign * ((z[0] * 10 + z[1]) * 3600 + (n == 4 ? (z[2] * 10 + z[3]) * 60 : 0));
    }
    return t;
}

void time_format(int64_t t, char *out, size_t cap)
{
    int64_t day = t >= 0 ? t / 86400 : (t - 86399) / 86400;
    int s = (int)(t - day * 86400), y, m, d;
    civil_from_days(day, &y, &m, &d);
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ", y, m, d, s / 3600, s / 60 % 60, s % 60);
}

/* ------------------------------------------------------------------- log */

static volatile int log_lvl = LOG_INFO;
static void (*log_sink)(void *, int, const char *, const char *);
static void *log_ctx;
static bool log_err = true;

void log_set_level(int l) { at_store(&log_lvl, l); }
void log_set_sink(void (*fn)(void *, int, const char *, const char *), void *ctx) { log_sink = NULL; log_ctx = ctx; at_fence(); log_sink = fn; }
void log_set_stderr(bool on) { log_err = on; }

int log_level_from_name(const char *n)
{
    static const char *const k[] = { "error", "warning", "info", "debug" };
    for (int i = 0; i < 4; i++) if (n && !strcmp(n, k[i])) return i;
    return LOG_INFO;
}

void log_msg(int level, const char *who, const char *fmt, ...)
{
    static const char tag[] = "EWID";
    if (level > at_load(&log_lvl)) return;
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (log_err) {
        char ts[32];
        int64_t w = wall_ms();
        time_format(w / 1000, ts, sizeof ts);
        ts[19] = 0;
        fprintf(stderr, "%s.%03d %c [%s] %s\n", ts, (int)(w % 1000), tag[level], who, text);
    }
    void (*fn)(void *, int, const char *, const char *) = log_sink;
    if (fn) fn(log_ctx, level, who, text);
}

/* ------------------------------------------------------------------ JSON */

json *j_new(int type) { json *j = x_calloc(1, sizeof *j); j->type = type; return j; }
json *j_new_str(const char *s) { json *j = j_new(J_STR); j->str = x_strdup(s); return j; }
json *j_new_int(int64_t v) { json *j = j_new(J_NUM); j->i = v; j->num = (double)v; j->is_int = true; return j; }
json *j_new_bool(bool v) { json *j = j_new(J_BOOL); j->i = v; return j; }
json *j_new_num(double v)
{
    if (!isfinite(v)) return j_new(J_NULL);
    json *j = j_new(J_NUM);
    j->num = v;
    j->i = fabs(v) < 9e18 ? (int64_t)v : 0;
    return j;
}

void j_free(json *j)
{
    while (j) {
        json *n = j->next;
        j_free(j->child);
        free(j->key);
        free(j->str);
        free(j);
        j = n;
    }
}

json *j_push(json *a, json *v)
{
    v->next = NULL;
    if (a->last) a->last->next = v; else a->child = v;
    a->last = v;
    a->n++;
    return v;
}

json *j_get(const json *o, const char *key)
{
    if (!o || o->type != J_OBJ) return NULL;
    for (json *c = o->child; c; c = c->next) if (!strcmp(c->key, key)) return c;
    return NULL;
}

void j_del(json *o, const char *key)
{
    json *prev = NULL;
    for (json *c = o->child; c; prev = c, c = c->next) {
        if (strcmp(c->key, key)) continue;
        if (prev) prev->next = c->next; else o->child = c->next;
        if (o->last == c) o->last = prev;
        o->n--;
        c->next = NULL;
        j_free(c);
        return;
    }
}

json *j_set(json *o, const char *key, json *v)
{
    char *k = x_strdup(key);
    j_del(o, key);
    free(v->key);
    v->key = k;
    return j_push(o, v);
}

json *j_at(const json *a, int i)
{
    json *c = a ? a->child : NULL;
    while (c && i-- > 0) c = c->next;
    return c;
}

const char *j_str(const json *o, const char *key, const char *def)
{
    json *j = j_get(o, key);
    return j && j->type == J_STR ? j->str : def;
}
int64_t j_int(const json *o, const char *key, int64_t def)
{
    json *j = j_get(o, key);
    return j && j->type == J_NUM ? j->i : def;
}
double j_num(const json *o, const char *key, double def)
{
    json *j = j_get(o, key);
    return j && j->type == J_NUM ? j->num : def;
}
bool j_bool(const json *o, const char *key, bool def)
{
    json *j = j_get(o, key);
    return j && j->type == J_BOOL ? j->i != 0 : def;
}

json *j_clone(const json *j)
{
    if (!j) return NULL;
    json *c = j_new(j->type);
    c->num = j->num; c->i = j->i; c->is_int = j->is_int;
    if (j->key) c->key = x_strdup(j->key);
    if (j->str) c->str = x_strdup(j->str);
    for (json *k = j->child; k; k = k->next) j_push(c, j_clone(k));
    return c;
}

bool j_equal(const json *a, const json *b)
{
    if (!a || !b) return a == b;
    if (a->type != b->type || a->n != b->n) return false;
    switch (a->type) {
    case J_BOOL: return a->i == b->i;
    case J_NUM: return a->num == b->num;
    case J_STR: return !strcmp(a->str, b->str);
    case J_ARR:
        for (json *x = a->child, *y = b->child; x && y; x = x->next, y = y->next) if (!j_equal(x, y)) return false;
        return true;
    case J_OBJ:
        for (json *x = a->child; x; x = x->next) if (!j_equal(x, j_get(b, x->key))) return false;
        return true;
    }
    return true;
}

typedef struct { const char *s, *e, *p; int depth; const char *err; } jp;

static void jp_ws(jp *c) { while (c->p < c->e && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) c->p++; }

static void put_utf8(buf_t *b, uint32_t u)
{
    if (u < 0x80) buf_u8(b, u);
    else if (u < 0x800) { buf_u8(b, 0xC0 | u >> 6); buf_u8(b, 0x80 | (u & 63)); }
    else if (u < 0x10000) { buf_u8(b, 0xE0 | u >> 12); buf_u8(b, 0x80 | (u >> 6 & 63)); buf_u8(b, 0x80 | (u & 63)); }
    else { buf_u8(b, 0xF0 | u >> 18); buf_u8(b, 0x80 | (u >> 12 & 63)); buf_u8(b, 0x80 | (u >> 6 & 63)); buf_u8(b, 0x80 | (u & 63)); }
}

static bool jp_hex4(jp *c, uint32_t *u)
{
    *u = 0;
    if (c->e - c->p < 4) return false;
    for (int i = 0; i < 4; i++) {
        int v = hexval((unsigned char)*c->p++);
        if (v < 0) return false;
        *u = *u << 4 | (uint32_t)v;
    }
    return true;
}

static char *jp_string(jp *c)
{
    buf_t b = { 0 };
    c->p++;
    while (c->p < c->e && *c->p != '"') {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch < 0x20) goto bad;
        if (ch != '\\') { buf_u8(&b, ch); continue; }
        if (c->p >= c->e) goto bad;
        switch (*c->p++) {
        case '"': buf_u8(&b, '"'); break;
        case '\\': buf_u8(&b, '\\'); break;
        case '/': buf_u8(&b, '/'); break;
        case 'b': buf_u8(&b, '\b'); break;
        case 'f': buf_u8(&b, '\f'); break;
        case 'n': buf_u8(&b, '\n'); break;
        case 'r': buf_u8(&b, '\r'); break;
        case 't': buf_u8(&b, '\t'); break;
        case 'u': {
            uint32_t u, l;
            if (!jp_hex4(c, &u)) goto bad;
            if (u >= 0xD800 && u < 0xDC00) {
                if (c->e - c->p < 6 || c->p[0] != '\\' || c->p[1] != 'u') goto bad;
                c->p += 2;
                if (!jp_hex4(c, &l) || l < 0xDC00 || l > 0xDFFF) goto bad;
                u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
            }
            if (!u) goto bad; /* strings are zero-terminated here */
            put_utf8(&b, u);
            break;
        }
        default: goto bad;
        }
    }
    if (c->p >= c->e) goto bad;
    c->p++;
    return buf_str(&b);
bad:
    buf_free(&b);
    c->err = "bad string";
    return NULL;
}

static json *jp_value(jp *c)
{
    jp_ws(c);
    if (c->p >= c->e) { c->err = "unexpected end"; return NULL; }
    if (++c->depth > 64) { c->err = "nested too deeply"; return NULL; }
    json *j = NULL;
    char ch = *c->p;
    if (ch == '{' || ch == '[') {
        char end = ch == '{' ? '}' : ']';
        j = j_new(ch == '{' ? J_OBJ : J_ARR);
        c->p++;
        jp_ws(c);
        if (c->p < c->e && *c->p == end) { c->p++; c->depth--; return j; }
        for (;;) {
            char *key = NULL;
            jp_ws(c);
            if (ch == '{') {
                if (c->p >= c->e || *c->p != '"') { c->err = "expected a key"; break; }
                if (!(key = jp_string(c))) break;
                jp_ws(c);
                if (c->p >= c->e || *c->p != ':') { free(key); c->err = "expected ':'"; break; }
                c->p++;
            }
            json *v = jp_value(c);
            if (!v) { free(key); break; }
            v->key = key;
            if (key && j_get(j, key)) j_del(j, key);
            j_push(j, v);
            jp_ws(c);
            if (c->p < c->e && *c->p == ',') { c->p++; continue; }
            if (c->p < c->e && *c->p == end) { c->p++; c->depth--; return j; }
            c->err = "expected ',' or the end of the list";
            break;
        }
        j_free(j);
        return NULL;
    }
    if (ch == '"') {
        char *s = jp_string(c);
        if (!s) return NULL;
        j = j_new(J_STR);
        j->str = s;
    } else if (c->e - c->p >= 4 && !memcmp(c->p, "true", 4)) { j = j_new_bool(true); c->p += 4; }
    else if (c->e - c->p >= 5 && !memcmp(c->p, "false", 5)) { j = j_new_bool(false); c->p += 5; }
    else if (c->e - c->p >= 4 && !memcmp(c->p, "null", 4)) { j = j_new(J_NULL); c->p += 4; }
    else if (ch == '-' || isdigit((unsigned char)ch)) {
        char t[64];
        int n = 0;
        bool frac = false;
        while (c->p < c->e && n < 63 && (isalnum((unsigned char)*c->p) || strchr("+-.", *c->p))) {
            if (strchr(".eE", *c->p)) frac = true;
            t[n++] = *c->p++;
        }
        t[n] = 0;
        char *end;
        double d = strtod(t, &end);
        if (*end || !isfinite(d)) { c->err = "bad number"; return NULL; }
        j = frac ? j_new_num(d) : j_new_int(strtoll(t, NULL, 10));
    } else { c->err = "unexpected character"; return NULL; }
    c->depth--;
    return j;
}

json *j_parse(const char *s, size_t len, char *err, size_t cap)
{
    jp c = { s, s + len, s, 0, NULL };
    json *j = jp_value(&c);
    if (j) {
        jp_ws(&c);
        if (c.p != c.e) { c.err = "text after the end"; j_free(j); j = NULL; }
    }
    if (!j && err) snprintf(err, cap, "JSON: %s at byte %d", c.err ? c.err : "error", (int)(c.p - s));
    return j;
}

static void dump_str(buf_t *b, const char *s)
{
    buf_u8(b, '"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { buf_u8(b, '\\'); buf_u8(b, c); }
        else if (c == '\n') buf_puts(b, "\\n");
        else if (c == '\t') buf_puts(b, "\\t");
        else if (c == '\r') buf_puts(b, "\\r");
        else if (c < 0x20) buf_printf(b, "\\u%04x", c);
        else buf_u8(b, c);
    }
    buf_u8(b, '"');
}

static void dump(buf_t *b, const json *j, int ind)
{
    switch (j->type) {
    case J_NULL: buf_puts(b, "null"); return;
    case J_BOOL: buf_puts(b, j->i ? "true" : "false"); return;
    case J_NUM:
        if (j->is_int) buf_printf(b, "%lld", (long long)j->i);
        else buf_printf(b, "%.10g", j->num);
        return;
    case J_STR: dump_str(b, j->str); return;
    default: break;
    }
    char o = j->type == J_OBJ ? '{' : '[', e = j->type == J_OBJ ? '}' : ']';
    buf_u8(b, (unsigned char)o);
    for (json *c = j->child; c; c = c->next) {
        if (ind >= 0) buf_printf(b, "\n%*s", (ind + 1) * 2, "");
        if (c->key && j->type == J_OBJ) { dump_str(b, c->key); buf_puts(b, ind >= 0 ? ": " : ":"); }
        dump(b, c, ind >= 0 ? ind + 1 : -1);
        if (c->next) buf_u8(b, ',');
    }
    if (ind >= 0 && j->child) buf_printf(b, "\n%*s", ind * 2, "");
    buf_u8(b, (unsigned char)e);
}

char *j_dump(const json *j, bool pretty)
{
    buf_t b = { 0 };
    dump(&b, j, pretty ? 0 : -1);
    return buf_str(&b);
}

/* ------------------------------------------------------------------- XML */

static char *x_unescape(const char *s, size_t n)
{
    buf_t b = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '&') { if (s[i]) buf_u8(&b, (unsigned char)s[i]); continue; }
        size_t k = i + 1;
        while (k < n && k - i < 12 && s[k] != ';') k++;
        if (k >= n || s[k] != ';') { buf_u8(&b, '&'); continue; }
        const char *t = s + i + 1;
        size_t l = k - i - 1;
        if (l == 3 && !memcmp(t, "amp", 3)) buf_u8(&b, '&');
        else if (l == 2 && !memcmp(t, "lt", 2)) buf_u8(&b, '<');
        else if (l == 2 && !memcmp(t, "gt", 2)) buf_u8(&b, '>');
        else if (l == 4 && !memcmp(t, "quot", 4)) buf_u8(&b, '"');
        else if (l == 4 && !memcmp(t, "apos", 4)) buf_u8(&b, '\'');
        else if (l > 1 && t[0] == '#') {
            char num[12];
            memcpy(num, t + 1, l - 1);
            num[l - 1] = 0;
            uint32_t u = (uint32_t)(num[0] == 'x' || num[0] == 'X' ? strtoul(num + 1, NULL, 16) : strtoul(num, NULL, 10));
            if (u && u < 0x110000) put_utf8(&b, u);
        } else { buf_u8(&b, '&'); continue; }
        i = k;
    }
    return buf_str(&b);
}

void x_node_free(xnode *n)
{
    while (n) {
        xnode *nx = n->next;
        x_node_free(n->child);
        for (xattr *a = n->attrs; a;) { xattr *t = a->next; free(a->name); free(a->value); free(a); a = t; }
        free(n->name);
        free(n->text);
        free(n);
        n = nx;
    }
}

static const char *x_local(const char *s, size_t *n)
{
    const char *c = memchr(s, ':', *n); /* the prefix of a namespace is dropped */
    if (!c) return s;
    *n -= (size_t)(c + 1 - s);
    return c + 1;
}

static void x_text(xnode *n, const char *s, size_t len, bool raw)
{
    size_t i = 0;
    while (i < len && isspace((unsigned char)s[i])) i++;
    if (i == len || !n) return;
    char *t = raw ? x_strndup(s, len) : x_unescape(s, len);
    if (n->text) { char *u = x_sprintf("%s%s", n->text, t); free(n->text); free(t); n->text = u; }
    else n->text = t;
}

xnode *x_parse(const char *s, size_t len)
{
    const char *p = s, *e = s + len;
    xnode *root = NULL, *cur = NULL;
    int depth = 0;
    while (p < e) {
        const char *lt = memchr(p, '<', (size_t)(e - p));
        if (!lt) break;
        x_text(cur, p, (size_t)(lt - p), false);
        p = lt + 1;
        if (e - p >= 3 && !memcmp(p, "!--", 3)) {
            const char *q = p + 3;
            while (q + 3 <= e && memcmp(q, "-->", 3)) q++;
            p = q + 3;
            continue;
        }
        if (e - p >= 8 && !memcmp(p, "![CDATA[", 8)) {
            const char *q = p + 8;
            while (q + 3 <= e && memcmp(q, "]]>", 3)) q++;
            if (q + 3 > e) break;
            x_text(cur, p + 8, (size_t)(q - p - 8), true);
            p = q + 3;
            continue;
        }
        if (p < e && (*p == '?' || *p == '!')) {
            const char *q = memchr(p, '>', (size_t)(e - p));
            if (!q) break;
            p = q + 1;
            continue;
        }
        if (p < e && *p == '/') {
            const char *q = memchr(p, '>', (size_t)(e - p));
            if (!q || !cur) break;
            cur = cur->parent;
            depth--;
            p = q + 1;
            if (!cur) return root;
            continue;
        }
        const char *q = p;
        while (q < e && !isspace((unsigned char)*q) && *q != '>' && *q != '/') q++;
        size_t nl = (size_t)(q - p);
        const char *nm = x_local(p, &nl);
        if (!nl || depth > 200) break;
        xnode *n = x_calloc(1, sizeof *n);
        n->name = x_strndup(nm, nl);
        n->parent = cur;
        if (cur) { if (cur->last) cur->last->next = n; else cur->child = n; cur->last = n; }
        else if (!root) root = n;
        else { x_node_free(n); break; }
        p = q;
        xattr **tail = &n->attrs;
        bool closed = false, ok = false;
        while (p < e) {
            while (p < e && isspace((unsigned char)*p)) p++;
            if (p >= e) break;
            if (*p == '/') { closed = true; p++; continue; }
            if (*p == '>') { p++; ok = true; break; }
            q = p;
            while (q < e && *q != '=' && *q != '>' && !isspace((unsigned char)*q)) q++;
            size_t al = (size_t)(q - p);
            const char *an = x_local(p, &al);
            while (q < e && isspace((unsigned char)*q)) q++;
            if (q >= e || *q != '=') break;
            q++;
            while (q < e && isspace((unsigned char)*q)) q++;
            if (q >= e || (*q != '"' && *q != '\'')) break;
            const char *v = q + 1, *ve = memchr(v, *q, (size_t)(e - v));
            if (!ve) break;
            xattr *a = x_calloc(1, sizeof *a);
            a->name = x_strndup(an, al);
            a->value = x_unescape(v, (size_t)(ve - v));
            *tail = a;
            tail = &a->next;
            p = ve + 1;
        }
        if (!ok) break;
        if (!closed) { cur = n; depth++; }
        else if (!cur) return root;
    }
    if (cur) { x_node_free(root); return NULL; } /* cut off */
    return root;
}

const char *x_attr(const xnode *n, const char *name)
{
    for (xattr *a = n ? n->attrs : NULL; a; a = a->next) if (!strcmp(a->name, name)) return a->value;
    return NULL;
}
xnode *x_child(const xnode *n, const char *name)
{
    for (xnode *c = n ? n->child : NULL; c; c = c->next) if (!strcmp(c->name, name)) return c;
    return NULL;
}
xnode *x_next(const xnode *n, const char *name)
{
    for (xnode *c = n ? n->next : NULL; c; c = c->next) if (!strcmp(c->name, name)) return c;
    return NULL;
}

/* ------------------------------------------------------------------- URL */

void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && hexval((unsigned char)s[1]) >= 0 && hexval((unsigned char)s[2]) >= 0) {
            *o++ = (char)(hexval((unsigned char)s[1]) << 4 | hexval((unsigned char)s[2]));
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static bool cpy(char *d, size_t cap, const char *s, size_t n)
{
    if (n >= cap) return false;
    memcpy(d, s, n);
    d[n] = 0;
    return true;
}

bool url_parse(const char *s, url_t *u)
{
    memset(u, 0, sizeof *u);
    const char *p = s ? strstr(s, "://") : NULL;
    if (!p || !cpy(u->scheme, sizeof u->scheme, s, (size_t)(p - s))) return false;
    for (char *c = u->scheme; *c; c++) *c = (char)tolower((unsigned char)*c);
    p += 3;
    if (!strcmp(u->scheme, "file")) return cpy(u->path, sizeof u->path, p, strlen(p)) && u->path[0];
    size_t al = strcspn(p, "/?#");
    const char *rest = p + al, *at = NULL;
    for (size_t i = 0; i < al; i++) if (p[i] == '@') at = p + i;
    if (at) {
        const char *c = memchr(p, ':', (size_t)(at - p));
        const char *ue = c ? c : at;
        if (!cpy(u->user, sizeof u->user, p, (size_t)(ue - p))) return false;
        if (c && !cpy(u->pass, sizeof u->pass, c + 1, (size_t)(at - c - 1))) return false;
        url_decode(u->user);
        url_decode(u->pass);
        p = at + 1;
    }
    const char *he, *port = NULL;
    if (*p == '[') {
        const char *b = memchr(p, ']', (size_t)(rest - p));
        if (!b || !cpy(u->host, sizeof u->host, p + 1, (size_t)(b - p - 1))) return false;
        if (b + 1 < rest && b[1] == ':') port = b + 2;
    } else {
        he = memchr(p, ':', (size_t)(rest - p));
        if (he) port = he + 1; else he = rest;
        if (!cpy(u->host, sizeof u->host, p, (size_t)(he - p))) return false;
    }
    if (port) {
        char *end;
        long v = strtol(port, &end, 10);
        if (end != rest || v < 1 || v > 65535) return false;
        u->port = (int)v;
    }
    size_t pl = strcspn(rest, "?#");
    if (*rest == '/') { if (!cpy(u->path, sizeof u->path, rest, pl)) return false; }
    else x_strlcpy(u->path, "/", sizeof u->path);
    if (rest[pl] == '?') {
        const char *q = rest + pl + 1;
        if (!cpy(u->query, sizeof u->query, q, strcspn(q, "#"))) return false;
    }
    return true;
}

bool url_query(const url_t *u, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *p = u->query; *p;) {
        size_t n = strcspn(p, "&");
        if (n > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            if (!cpy(out, cap, p + kl + 1, n - kl - 1)) return false;
            url_decode(out);
            return true;
        }
        p += n;
        if (*p) p++;
    }
    return false;
}

char *url_resolve(const char *base, const char *ref)
{
    const char *c = strstr(ref, "://");
    if (c && c < ref + strcspn(ref, "/?#")) return x_strdup(ref);
    const char *a = strstr(base, "://");
    if (!a) return x_strdup(ref);
    const char *auth = a + 3, *path = auth + strcspn(auth, "/?#");
    if (ref[0] == '/' && ref[1] == '/') return x_sprintf("%.*s:%s", (int)(a - base), base, ref);
    if (ref[0] == '/') return x_sprintf("%.*s%s", (int)(path - base), base, ref);
    size_t pl = strcspn(path, "?#");
    if (ref[0] == '?' || !ref[0]) return x_sprintf("%.*s%s", (int)(path - base + (ptrdiff_t)pl), base, ref);
    while (pl && path[pl - 1] != '/') pl--;
    char *full = x_sprintf("%.*s%s", (int)pl, pl ? path : "/", ref);
    /* resolve "." and ".." */
    char *q = full + strcspn(full, "?#"), *tail = x_strdup(q);
    *q = 0;
    buf_t o = { 0 };
    for (char *s = full; *s;) {
        char *n = strchr(s + 1, '/');
        size_t l = n ? (size_t)(n - s) : strlen(s);
        if (l == 2 && !memcmp(s, "/.", 2)) { if (!n) buf_puts(&o, "/"); }
        else if (l == 3 && !memcmp(s, "/..", 3)) {
            while (o.len && o.p[o.len - 1] != '/') o.len--;
            if (o.len) o.len--;
            if (!n) buf_puts(&o, "/");
        } else buf_put(&o, s, l);
        s += l;
    }
    char *np = buf_str(&o);
    char *r = x_sprintf("%.*s%s%s%s", (int)(path - base), base, *np == '/' ? "" : "/", np, tail);
    free(np); free(tail); free(full);
    return r;
}
