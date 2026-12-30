/* Buffers, text helpers, logging, JSON, XML and URLs. */
#ifndef TSR_UTIL_H
#define TSR_UTIL_H

#include "plat.h"

/* ---- growing byte buffer ---- */
typedef struct { uint8_t *p; size_t len, cap; } buf_t;
void buf_free(buf_t *b);
uint8_t *buf_reserve(buf_t *b, size_t extra); /* room for extra bytes at the end */
void buf_put(buf_t *b, const void *d, size_t n);
void buf_puts(buf_t *b, const char *s);
void buf_printf(buf_t *b, const char *fmt, ...) PRINTF_FMT(2, 3);
void buf_drop(buf_t *b, size_t n);            /* remove n bytes from the front */
static inline void buf_u8(buf_t *b, unsigned v) { uint8_t c = (uint8_t)v; buf_put(b, &c, 1); }
void buf_be16(buf_t *b, unsigned v);
void buf_be24(buf_t *b, unsigned v);
void buf_be32(buf_t *b, uint32_t v);
void buf_be64(buf_t *b, uint64_t v);
char *buf_str(buf_t *b);                      /* takes the memory out as a string */

/* ---- big-endian access ---- */
static inline unsigned rd16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static inline unsigned rd24(const uint8_t *p) { return (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2]; }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }
static inline void wr16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr24(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16); wr16(p + 2, v & 0xffff); }

/* ---- text ---- */
int hex_decode(const char *s, uint8_t *out, int cap); /* ignores blanks and ':', -1 on error */
void hex_encode(const uint8_t *d, size_t n, char *out);
char *b64_encode(const uint8_t *d, size_t n);
int b64_decode(const char *s, size_t n, uint8_t *out, int cap);
bool str_starts(const char *s, const char *prefix);
bool str_ends(const char *s, const char *suffix);
bool str_empty(const char *s);
char *str_trim(char *s);
uint32_t crc32_mpeg(const uint8_t *d, size_t n);
uint64_t hash64(const void *d, size_t n, uint64_t seed);
/* ISO 8601 and XMLTV ("20260131200000 +0100"); -1 on error, else UTC seconds. */
int64_t time_parse(const char *s);
void time_format(int64_t utc, char *out, size_t cap); /* 2026-01-31T20:00:00Z */
int64_t days_from_civil(int y, int m, int d);
void civil_from_days(int64_t z, int *y, int *m, int *d);

/* ---- log ---- */
enum { LOG_ERROR, LOG_WARN, LOG_INFO, LOG_DEBUG };
void log_set_level(int level);
int log_level_from_name(const char *name);
/* The engine routes messages into its event list through this. */
void log_set_sink(void (*fn)(void *ctx, int level, const char *who, const char *text), void *ctx);
void log_set_stderr(bool on);
void log_msg(int level, const char *who, const char *fmt, ...) PRINTF_FMT(3, 4);

/* ---- JSON ---- */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct json {
    int type;
    char *key;
    double num;
    int64_t i;
    bool is_int;
    char *str;
    struct json *child, *last, *next;
    int n;
} json;
json *j_parse(const char *s, size_t len, char *err, size_t errcap);
void j_free(json *j);
char *j_dump(const json *j, bool pretty);
json *j_clone(const json *j);
bool j_equal(const json *a, const json *b);
json *j_get(const json *o, const char *key);
json *j_at(const json *a, int i);
const char *j_str(const json *o, const char *key, const char *def);
int64_t j_int(const json *o, const char *key, int64_t def);
double j_num(const json *o, const char *key, double def);
bool j_bool(const json *o, const char *key, bool def);
json *j_new(int type);
json *j_new_str(const char *s);
json *j_new_int(int64_t v);
json *j_new_num(double v);
json *j_new_bool(bool v);
json *j_push(json *arr, json *v);                    /* returns v */
json *j_set(json *obj, const char *key, json *v);    /* replaces, returns v */
void j_del(json *obj, const char *key);
static inline void j_sets(json *o, const char *k, const char *v) { j_set(o, k, j_new_str(v)); }
static inline void j_seti(json *o, const char *k, int64_t v) { j_set(o, k, j_new_int(v)); }
static inline void j_setn(json *o, const char *k, double v) { j_set(o, k, j_new_num(v)); }
static inline void j_setb(json *o, const char *k, bool v) { j_set(o, k, j_new_bool(v)); }
#define J_EACH(it, parent) for (json *it = (parent) ? (parent)->child : NULL; it; it = it->next)

/* ---- XML (elements, attributes, text; no DTD) ---- */
typedef struct xattr { char *name, *value; struct xattr *next; } xattr;
typedef struct xnode { char *name, *text; xattr *attrs; struct xnode *child, *last, *next, *parent; } xnode;
xnode *x_parse(const char *s, size_t len);
void x_node_free(xnode *n);
const char *x_attr(const xnode *n, const char *name);
xnode *x_child(const xnode *n, const char *name);
xnode *x_next(const xnode *n, const char *name);     /* next sibling of that name */

/* ---- URL ---- */
typedef struct {
    char scheme[16];
    char user[128], pass[128];
    char host[256];
    int port;           /* 0 when absent */
    char path[1536];    /* with leading '/', without the query */
    char query[1024];
} url_t;
bool url_parse(const char *s, url_t *u);
char *url_resolve(const char *base, const char *ref);
bool url_query(const url_t *u, const char *key, char *out, size_t cap);
void url_decode(char *s);

#endif
