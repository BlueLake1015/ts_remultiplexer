#include "fan.h"
#include <stdlib.h>
#include <string.h>

struct fan_sub { fan *f; fan_sub *next; blk **q; int cap, head, n; size_t bytes; bool wait_key; int64_t dropped; cond_t cv; };
struct fan { volatile int refs; mutex_t m; fan_sub *subs; int nsubs; blk *hdr[4]; int nhdr; size_t max; bool closed; };

blk *blk_new(int type, uint32_t ts, const void *d, int n)
{
    blk *b = x_malloc(sizeof *b + (size_t)n);
    b->refs = 1; b->type = type; b->ts = ts; b->key = b->header = false; b->len = n;
    if (n && d) memcpy(b->d, d, (size_t)n);
    return b;
}
void blk_unref(blk *b) { if (b && !at_add(&b->refs, -1)) free(b); }

fan *fan_new(size_t max) { fan *f = x_calloc(1, sizeof *f); f->refs = 1; f->max = max; mtx_init(&f->m); return f; }

static void unref(fan *f)
{
    if (at_add(&f->refs, -1)) return;
    for (int i = 0; i < f->nhdr; i++) blk_unref(f->hdr[i]);
    mtx_free(&f->m);
    free(f);
}

void fan_close(fan *f)
{
    if (!f) return;
    mtx_lock(&f->m);
    f->closed = true;
    for (fan_sub *s = f->subs; s; s = s->next) cnd_signal(&s->cv);
    mtx_unlock(&f->m);
    unref(f);
}

static void push(fan_sub *s, blk *b)
{
    if (s->n == s->cap) {
        int c = s->cap ? s->cap * 2 : 64;
        blk **q = x_malloc(sizeof *q * (size_t)c);
        for (int i = 0; i < s->n; i++) q[i] = s->q[(s->head + i) % s->cap];
        free(s->q);
        s->q = q; s->cap = c; s->head = 0;
    }
    at_add(&b->refs, 1);
    s->q[(s->head + s->n++) % s->cap] = b;
    s->bytes += (size_t)b->len;
}

void fan_set_headers(fan *f, blk **b, int n)
{
    mtx_lock(&f->m);
    for (int i = 0; i < f->nhdr; i++) blk_unref(f->hdr[i]);
    f->nhdr = TSR_MIN(n, 4);
    for (int i = 0; i < f->nhdr; i++) f->hdr[i] = b[i];
    mtx_unlock(&f->m);
}

void fan_publish(fan *f, blk *b)
{
    mtx_lock(&f->m);
    for (fan_sub *s = f->subs; s; s = s->next) {
        if (s->wait_key && !b->key && !b->header) continue;
        if (b->key && !b->header) s->wait_key = false;
        if (s->bytes + (size_t)b->len > f->max) { s->dropped++; continue; }
        push(s, b);
        cnd_signal(&s->cv);
    }
    mtx_unlock(&f->m);
    blk_unref(b);
}

int fan_viewers(fan *f) { if (!f) return 0; mtx_lock(&f->m); int n = f->nsubs; mtx_unlock(&f->m); return n; }

fan_sub *fan_subscribe(fan *f, bool wait_key)
{
    fan_sub *s = x_calloc(1, sizeof *s);
    cnd_init(&s->cv);
    at_add(&f->refs, 1);
    s->f = f; s->wait_key = wait_key;
    mtx_lock(&f->m);
    for (int i = 0; i < f->nhdr; i++) push(s, f->hdr[i]);
    s->next = f->subs; f->subs = s; f->nsubs++;
    mtx_unlock(&f->m);
    return s;
}

void fan_unsubscribe(fan_sub *s)
{
    if (!s) return;
    fan *f = s->f;
    mtx_lock(&f->m);
    for (fan_sub **p = &f->subs; *p; p = &(*p)->next) if (*p == s) { *p = s->next; f->nsubs--; break; }
    mtx_unlock(&f->m);
    for (int i = 0; i < s->n; i++) blk_unref(s->q[(s->head + i) % s->cap]);
    free(s->q);
    cnd_free(&s->cv);
    free(s);
    unref(f);
}

blk *fan_pop(fan_sub *s, int ms)
{
    fan *f = s->f;
    blk *b = NULL;
    mtx_lock(&f->m);
    if (!s->n && !f->closed && ms > 0) cnd_wait_ms(&s->cv, &f->m, ms);
    if (s->n) { b = s->q[s->head]; s->head = (s->head + 1) % s->cap; s->n--; s->bytes -= (size_t)b->len; }
    mtx_unlock(&f->m);
    return b;
}
bool fan_closed(fan_sub *s) { mtx_lock(&s->f->m); bool c = s->f->closed && !s->n; mtx_unlock(&s->f->m); return c; }
int64_t fan_dropped(fan_sub *s) { mtx_lock(&s->f->m); int64_t d = s->dropped; mtx_unlock(&s->f->m); return d; }
