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

/* Finds how fast an offset changes: one value for every so many seconds, and how it moved. */
typedef struct { double acc, last, step[3], fr; int64_t since; int cnt, n; } trend;

/* The clock of a PCR PID: time = line + off. All but the leading one are measured by where
 * their PCRs lie between those of the leading PID. */
typedef struct {
    int pid; int64_t pcr, line; double off; int64_t seen;
    bool any, sure;          /* a PCR has come; one with a known position has come */
    double lead;             /* offset of the leading clock at the last PCR */
    double est;              /* the offset as measured, smoothed */
    trend tr;                /* of the offset, relative to the leading clock */
    int bad, epoch;
} clk;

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
    double err; trend tr;    /* filtered error; trend of the offset */
    double wmin; int wn;     /* the least delay among the last PCRs */
    int bad;                 /* PCRs far off in a row */
    bool disc;
    int gone;                /* packets given out since the last leading PCR */
    bool loose;              /* the packets given out now have no certain position */
    int epoch;               /* counts the jumps of the leading clock */
    int64_t t0, t1; double off0; /* the leading clock between its last two PCRs, times t0 and t1 */
    clk c[MAXCLK]; int nc;
    /* paced: margin between arrival and playing */
    int64_t margin, margin_t, margin0; bool margin_ok;
};

/* Of three changes the middle one counts: a single jump, as after lost packets or a late start,
 * is no frequency. A control loop that learns from its error would swing for minutes. */
static void trend_add(trend *f, double v, int64_t t, int secs, bool least)
{
    if (!f->cnt++) { f->since = t; f->acc = v; }
    else f->acc = least ? TSR_MIN(f->acc, v) : f->acc + v;
    if (t - f->since < secs * CLK27) return;
    double m = least ? f->acc : f->acc / f->cnt, *s = f->step;
    if (f->n) s[(f->n - 1) % 3] = (m - f->last) / ((double)(t - f->since) / CLK27);
    if (f->n >= 3) f->fr = TSR_CLAMP(TSR_MAX(TSR_MIN(s[0], s[1]), TSR_MIN(TSR_MAX(s[0], s[1]), s[2])), -1620.0, 1620.0); /* 60 ppm */
    f->last = m; f->n++; f->cnt = 0;
}
static void trend_reset(trend *f, bool all) { double fr = f->fr; memset(f, 0, sizeof *f); if (!all) f->fr = fr; }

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
    t->jitter = 0; t->drift = t->err = 0; t->wn = 0; t->disc = true;
    trend_reset(&t->tr, true);
    t->margin = INT64_MAX; t->margin_t = 0; t->margin_ok = false;
    t->gone = 0; t->t0 = t->t1 = 0;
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

static void clk_set(clk *c, double off, int epoch)
{
    c->off = c->est = off; c->bad = 0; c->epoch = epoch;
    trend_reset(&c->tr, true);
}

/* The exact time of a PCR. */
static void stamp_pcr(timeline *t, tpkt *p, bool lead)
{
    int64_t v = ts_pcr(p->d);
    clk *c = clock_of(t, ts_pid(p->d));
    int64_t d = c->any ? wrap_diff(v, c->pcr, PCR_WRAP) : 0;
    bool jump = !c->any || ts_discontinuity(p->d) || d < 0 || d > CLK27;
    c->line = jump ? v : c->line + d;
    c->pcr = v;
    c->any = true;
    c->seen = p->t;
    p->flags |= SF_PCR;
    if (lead) {
        if (jump || fabs(t->off - c->lead) > MS27(1)) p->flags |= SF_DISC;
        p->pcr_t = t->line + (int64_t)llround(t->off);
        clk_set(c, (double)(p->pcr_t - c->line), t->epoch);
        c->lead = t->off; c->sure = true;
        return;
    }
    /* What the leading clock does, the others of the multiplex do as well, as they mostly are one. */
    double now = t->loose || t->t1 <= t->t0 ? t->off : t->off0 + (t->off - t->off0) * TSR_CLAMP((double)(p->t - t->t0) / (double)(t->t1 - t->t0), 0.0, 1.0);
    double off = (double)(p->t - c->line), move = c->epoch == t->epoch ? now - c->lead : 0;
    c->lead = now;
    if (jump || (!c->sure && !t->loose)) {
        clk_set(c, off, t->epoch);
        c->sure = !t->loose;
        if (p->t) p->flags |= SF_DISC;
    } else {
        if (fabs(move) > MS27(1)) p->flags |= SF_DISC;
        move += c->tr.fr * (double)d / CLK27;
        c->off += move;
        c->est += move;
        double e = off - c->est;
        if (t->loose) { /* its position says nothing: go on as before */ }
        else if (fabs(e) > MS27(40)) { /* believe it when it stays, or when the leading clock has jumped too */
            if (c->epoch != t->epoch || ++c->bad >= 8) { clk_set(c, off, t->epoch); p->flags |= SF_DISC; }
        } else {
            if (c->epoch != t->epoch) trend_reset(&c->tr, false);
            c->bad = 0;
            e = TSR_CLAMP(e, -MS27(5), MS27(5));
            trend_add(&c->tr, c->est + e - now, p->t, 20, false);
            c->est += 0.02 * e;
            /* What is given out follows in steps far below the 500 ns that TR 101 290 allows. */
            double lim = (double)d * 6e-6;
            c->off += TSR_CLAMP(0.05 * (c->est - c->off), -lim, lim);
        }
        if (!t->loose) c->epoch = t->epoch;
    }
    p->pcr_t = c->line + (int64_t)llround(c->off);
}

static void give(timeline *t, int n)
{
    if (n <= 0) return;
    for (int i = 0; i < n; i++) {
        tpkt *p = &t->q[i];
        bool disc = t->disc;
        if (disc) { p->flags |= SF_DISC; t->disc = false; }
        if (ts_has_pcr(p->d)) stamp_pcr(t, p, ts_pid(p->d) == t->ref);
        if (!disc && p->t < t->last_t) p->t = t->last_t; /* after packets that were timed by their arrival */
        t->last_t = p->t;
    }
    t->gone += n;
    t->cb(t->ctx, t->q, n);
    t->n -= n;
    memmove(t->q, t->q + n, (size_t)t->n * sizeof *t->q);
}

/* No PCR to go by: packets are timed by their arrival. If the PCRs have only just stopped,
 * the last known rate tells better when a packet was due; the network can only delay it. */
static void give_by_arrival(timeline *t)
{
    int64_t last = t->last_t;
    for (int i = 0; i < t->n; i++) {
        int64_t a = t->q[i].arrival;
        if (t->paced) a = TSR_MAX(a, last + (int64_t)t->rate); /* a burst: spread by the last known rate */
        else if (t->have && t->rate > 0 && a - t->ref_seen < MS27(500)) a = TSR_MIN(a, t->line + (int64_t)(t->off + t->rate * (t->gone + i + 1)));
        if (a < last && last - a < CLK27) a = last;
        t->q[i].t = last = a;
    }
    t->loose = true;
    give(t, t->n);
    t->loose = false;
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
        t->err = 0; t->wn = 0; trend_reset(&t->tr, false);
        double from = (double)(t->last_t && !first ? t->last_t : start), step = t->n > 1 ? ((double)start - from) / t->n : 0;
        if (step < 0 || first) step = 0;
        for (int i = 0; i < t->n; i++) t->q[i].t = first || step == 0 ? start : (int64_t)(from + step * (i + 1));
        if (!first) t->disc = true;
        t->epoch++;
        t->t0 = t->t1 = 0;
        t->loose = true;
        give(t, t->n);
        t->loose = false;
        t->gone = 0;
        return;
    }
    int64_t from = t->line;
    t->line += d;
    t->pcr = v;
    double prev = t->off, want = (double)(a - t->line), err = want - t->off;
    if (!t->paced) {
        if (fabs(err) > MS27(t->good < 25 ? 200 : 500)) {
            /* far off: a pause or a jump of the sender. Believe it when it stays. */
            if (++t->bad >= (t->good < 25 ? 2 : 8)) { t->off = want; t->good = 1; t->bad = 0; t->err = 0; t->wn = 0; t->disc = true; prev = t->off; t->epoch++; trend_reset(&t->tr, false); }
        } else {
            t->bad = 0;
            t->jitter += (fabs(err) - t->jitter) * 0.02;
            /* The network can only delay packets, so the earliest of some PCRs says more
             * about the clock of the sender than their mean: of 32 about where it stands,
             * of 20 s about how fast it is. */
            if (!t->wn || err < t->wmin) t->wmin = err;
            if (++t->wn == 32) {
                t->wn = 0;
                /* The first PCR may have been late, as on a busy machine. To make up for it bit by bit would take long. */
                if (t->good <= 70 && fabs(t->wmin) > MS27(3)) { t->off += t->wmin; t->err = 0; t->disc = true; prev = t->off; }
                else t->err += (t->wmin - t->err) * 0.5;
            }
            trend_add(&t->tr, want, a, 20, true);
            /* The steps from one PCR to the next stay below the 500 ns that TR 101 290 allows. */
            double dt = (double)d / CLK27, lim = (double)d * (fabs(t->err) > MS27(10) ? 8e-6 : 4e-6);
            t->off += TSR_CLAMP(0.035 * dt * t->err, -lim, lim) + t->tr.fr * dt;
            t->drift = -t->tr.fr / 27.0;
            t->good++;
        }
    } else {
        int64_t at = t->line + (int64_t)t->off, m = at - a;
        if (at < now) { t->off += (double)(now + MS27(100) - at); t->disc = true; prev = t->off; t->epoch++; t->margin = INT64_MAX; t->margin_ok = false; t->margin_t = now; }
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
    int all = t->gone + t->n; /* some may have been given out by their arrival */
    double t0 = (double)from + prev, step = ((double)t->line + t->off - t0) / all;
    if (step < 0) step = 0;
    if (all > 1) t->rate = (double)d / all;
    for (int i = 0; i < t->n; i++) t->q[i].t = (int64_t)(t0 + step * (t->gone + i + 1));
    t->q[t->n - 1].t = t->line + (int64_t)llround(t->off);
    t->t0 = (int64_t)t0; t->t1 = t->q[t->n - 1].t; t->off0 = prev;
    give(t, t->n);
    t->gone = 0;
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
