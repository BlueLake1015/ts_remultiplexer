#include "core.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- ring */

ring *ring_new(int n)
{
    uint32_t c = 1024;
    while (c < (uint32_t)n) c *= 2;
    ring *r = x_calloc(1, sizeof *r);
    r->refs = 1;
    r->mask = c - 1;
    r->s = x_calloc(c, sizeof *r->s);
    return r;
}
ring *ring_ref(ring *r) { at_add(&r->refs, 1); return r; }
void ring_unref(ring *r) { if (r && !at_add(&r->refs, -1)) { free(r->s); free(r); } }

/* ------------------------------------------------------------ timeline */

#define PEND_MAX 16384
#define MAXCLK 64

typedef struct { int pid; int64_t pcr, line; double off; int64_t seen; int n; } clk;

struct timeline {
    bool paced; timeline_cb cb; void *ctx;
    tpkt *q; int n, cap;
    int ref;                 /* PID whose PCR leads; -1 none */
    bool have; int64_t pcr;  /* last PCR of the leading PID */
    int64_t line;            /* the same without wrap */
    int64_t line_at;         /* the value of line the packets before it start from */
    double off;              /* time = line + off */
    double rate;             /* 27 MHz ticks per packet, for packets without two PCRs around them */
    int64_t ref_seen, last_t;
    int64_t good;            /* PCRs since the start or the last jump */
    double jitter, drift;    /* mean deviation of the arrival; ppm of the sender's clock */
    double err, fr;          /* the control loop: filtered error, ticks per second */
    double wmin; int wn;     /* the least delay among the last PCRs */
    int bad;                 /* PCRs far off in a row */
    bool disc;
    clk c[MAXCLK]; int nc;
    /* paced: margin between arrival and playing */
    int64_t margin, margin_t, margin0; bool margin_ok;
};

timeline *timeline_new(bool paced, timeline_cb cb, void *ctx)
{
    timeline *t = x_calloc(1, sizeof *t);
    t->paced = paced; t->cb = cb; t->ctx = ctx; t->ref = -1;
    t->margin = INT64_MAX;
    return t;
}
void timeline_free(timeline *t) { if (t) { free(t->q); free(t); } }
int64_t timeline_last(const timeline *t) { return t->last_t; }
double timeline_jitter_ms(const timeline *t) { return t->jitter / 27000; }
double timeline_drift_ppm(const timeline *t) { return t->drift; }

void timeline_restart(timeline *t)
{
    t->n = 0; t->ref = -1; t->have = false; t->nc = 0; t->good = 0; t->bad = 0;
    t->jitter = 0; t->drift = t->err = t->fr = 0; t->wn = 0; t->disc = true;
    t->margin = INT64_MAX; t->margin_t = 0; t->margin_ok = false;
}

static clk *clock_of(timeline *t, int pid)
{
    clk *old = NULL;
    for (int i = 0; i < t->nc; i++) { if (t->c[i].pid == pid) return &t->c[i]; if (!old || t->c[i].seen < old->seen) old = &t->c[i]; }
    clk *c = t->nc < MAXCLK ? &t->c[t->nc++] : old;
    memset(c, 0, sizeof *c);
    c->pid = pid;
    return c;
}

/* The exact time of a PCR: its own clock against ours, smoothed. */
static void stamp_pcr(timeline *t, tpkt *p, bool lead)
{
    int64_t v = ts_pcr(p->d);
    clk *c = clock_of(t, ts_pid(p->d));
    int64_t d = c->n ? wrap_diff(v, c->pcr, PCR_WRAP) : 0;
    bool jump = !c->n || ts_discontinuity(p->d) || d < 0 || d > CLK27;
    c->line = jump ? v : c->line + d;
    c->pcr = v;
    double off = (double)(p->t - c->line);
    if (jump || fabs(off - c->off) > MS27(40)) { c->off = off; c->n = 1; if (jump && p->t && !lead) p->flags |= SF_DISC; }
    else {
        double k = lead ? 1.0 : c->n < 50 ? 1.0 / (c->n + 1) : 0.02;
        c->off += (off - c->off) * k;
        c->n++;
    }
    c->seen = p->t;
    p->pcr_t = c->line + (int64_t)llround(c->off);
    p->flags |= SF_PCR;
}

static void give(timeline *t, int n)
{
    if (n <= 0) return;
    for (int i = 0; i < n; i++) {
        tpkt *p = &t->q[i];
        if (t->disc) { p->flags |= SF_DISC; t->disc = false; }
        if (ts_has_pcr(p->d)) stamp_pcr(t, p, ts_pid(p->d) == t->ref);
    }
    t->last_t = t->q[n - 1].t;
    t->cb(t->ctx, t->q, n);
    t->n -= n;
    memmove(t->q, t->q + n, (size_t)t->n * sizeof *t->q);
}

/* No PCR to go by: packets are timed by their arrival. */
static void give_by_arrival(timeline *t)
{
    int64_t last = t->last_t;
    for (int i = 0; i < t->n; i++) {
        int64_t a = t->q[i].arrival;
        if (t->paced) a = TSR_MAX(a, last + (int64_t)t->rate); /* a burst: spread by the last known rate */
        if (a < last && last - a < CLK27) a = last;
        t->q[i].t = last = a;
    }
    give(t, t->n);
}

static void lead_pcr(timeline *t)
{
    tpkt *p = &t->q[t->n - 1];
    int64_t v = ts_pcr(p->d), a = p->arrival, now = now27();
    int64_t d = t->have ? wrap_diff(v, t->pcr, PCR_WRAP) : 0;
    bool jump = !t->have || ts_discontinuity(p->d) || d <= 0 || d > CLK27;
    if (jump) {
        /* a new time base, or the first PCR */
        int64_t start = t->paced ? TSR_MAX(now + MS27(100), t->last_t + (int64_t)t->rate * t->n) : a;
        if (t->paced && t->have) start = TSR_MAX(now, t->last_t + (int64_t)t->rate * t->n);
        bool first = !t->have;
        t->have = true;
        t->line = v; t->pcr = v; t->good = 1; t->bad = 0;
        t->off = (double)(start - v);
        t->err = 0; t->wn = 0;
        double from = (double)(t->last_t && !first ? t->last_t : start), step = t->n > 1 ? ((double)start - from) / t->n : 0;
        if (step < 0 || first) step = 0;
        for (int i = 0; i < t->n; i++) t->q[i].t = first || step == 0 ? start : (int64_t)(from + step * (i + 1));
        if (!first) t->disc = true;
        give(t, t->n);
        return;
    }
    int64_t from = t->line;
    t->line += d;
    t->pcr = v;
    double prev = t->off, want = (double)(a - t->line), err = want - t->off;
    if (!t->paced) {
        if (fabs(err) > MS27(t->good < 25 ? 200 : 500)) {
            /* far off: a pause or a jump of the sender. Believe it when it stays. */
            if (++t->bad >= (t->good < 25 ? 2 : 8)) { t->off = want; t->good = 1; t->bad = 0; t->err = 0; t->wn = 0; t->disc = true; prev = t->off; }
        } else {
            t->bad = 0;
            t->jitter += (fabs(err) - t->jitter) * 0.02;
            /* The network can only delay packets, so the earliest of 32 PCRs says more
             * about the clock of the sender than their mean. A loop of second order with
             * a time constant of about 30 s learns its frequency from that; steps from
             * one PCR to the next stay far below the 500 ns that TR 101 290 allows. */
            if (!t->wn || err < t->wmin) t->wmin = err;
            if (++t->wn == 32) { t->err += (t->wmin - t->err) * 0.5; t->wn = 0; }
            double dt = (double)d / CLK27, lim = (double)d * (fabs(t->err) > MS27(10) ? 100e-6 : 4e-6);
            t->fr = TSR_CLAMP(t->fr + 0.0003 * dt * TSR_CLAMP(t->err, -MS27(5), MS27(5)), -1620.0, 1620.0); /* 60 ppm */
            t->off += TSR_CLAMP(0.035 * dt * t->err, -lim, lim) + t->fr * dt;
            t->drift = -t->fr / 27.0;
            t->good++;
        }
    } else {
        int64_t at = t->line + (int64_t)t->off, m = at - a;
        if (at < now) { t->off += (double)(now + MS27(100) - at); t->disc = true; prev = t->off; t->margin = INT64_MAX; t->margin_ok = false; t->margin_t = now; }
        else {
            if (m < t->margin) t->margin = m;
            if (!t->margin_t) t->margin_t = now;
            if (now - t->margin_t > 30 * CLK27) { /* every 30 s: is the stock of data growing or shrinking? */
                if (!t->margin_ok) { t->margin0 = t->margin; t->margin_ok = true; t->drift = 0; }
                else t->drift = TSR_CLAMP((double)(t->margin - t->margin0) / (double)CLK27 * 30.0, -30.0, 30.0);
                t->margin = INT64_MAX;
                t->margin_t = now;
            }
            t->off -= (double)d * t->drift * 1e-6;
        }
        t->good++;
    }
    double t0 = (double)from + prev, step = ((double)t->line + t->off - t0) / t->n;
    if (step < 0) step = 0;
    if (t->n > 1) t->rate = (double)d / t->n;
    for (int i = 0; i < t->n; i++) t->q[i].t = (int64_t)(t0 + step * (i + 1));
    t->q[t->n - 1].t = t->line + (int64_t)llround(t->off);
    give(t, t->n);
}

void timeline_push(timeline *t, const uint8_t *pkt, int64_t a)
{
    if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 512; t->q = x_realloc(t->q, (size_t)t->cap * sizeof *t->q); }
    tpkt *p = &t->q[t->n++];
    memcpy(p->d, pkt, TS_SIZE);
    p->arrival = a; p->t = p->pcr_t = 0; p->flags = 0;
    if (ts_has_pcr(pkt) && !ts_tei(pkt)) {
        int pid = ts_pid(pkt);
        if (t->ref < 0) { t->ref = pid; t->have = false; }
        if (pid == t->ref) { t->ref_seen = a; lead_pcr(t); return; }
        if (t->have && a - t->ref_seen > MS27(500) && !t->paced) { t->ref = pid; t->have = false; t->ref_seen = a; lead_pcr(t); return; }
        if (t->paced && t->n > 4000) { t->ref = pid; t->have = false; t->ref_seen = a; lead_pcr(t); return; }
    }
    if (t->n >= PEND_MAX || (!t->paced && a - t->q[0].arrival > MS27(200))) give_by_arrival(t);
}

void timeline_poll(timeline *t, int64_t now)
{
    if (t->n && !t->paced && now - t->q[0].arrival > MS27(200)) give_by_arrival(t);
}
