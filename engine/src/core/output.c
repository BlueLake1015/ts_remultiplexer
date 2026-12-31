#include "core.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The remultiplexer. An output has a time line of its own on which every packet
 * has an exact place: in a constant bit rate stream packet n is sent at n * 1504 /
 * rate. A packet of an input is due "delay" after its time in the input. The PCR
 * is written anew for the place where it really ends up, so that a decoder sees no
 * jitter from the multiplexing, and none from the network. */

output *output_new(engine *e, output_cfg *cfg, json *j, output *old)
{
    output *o = x_calloc(1, sizeof *o);
    o->e = e;
    o->cfg = *cfg;
    o->cfg_json = j;
    mtx_init(&o->m);
    o->delay = MS27(cfg->delay_ms);
    o->dirty = 1;
    o->started = now_ms();
    if (old) { o->pr = old->pr; old->pr = NULL; } else o->pr = probe_new(NULL);
    if (old) { /* a changed configuration: PIDs, counters, versions and the time line go on */
        o->keep = old->keep; o->nkeep = old->nkeep; old->keep = NULL; old->nkeep = 0;
        o->ver = old->ver; o->nver = old->nver; old->ver = NULL; old->nver = 0;
        memcpy(o->cc, old->cc, sizeof o->cc);
        o->rd = old->rd; o->nrd = old->nrd; old->rd = NULL; old->nrd = 0;
        o->t_next = old->t_next; o->t_last = old->t_last;
        o->started = old->started;
        for (int i = 0; i < old->nsk; i++) sink_free(old->sk[i]); /* frees ports and paths for the new ones */
        old->nsk = 0;
    }
    o->sk = x_calloc((size_t)o->cfg.ndst + 1, sizeof *o->sk);
    for (int i = 0; o->cfg.enabled && i < o->cfg.ndst; i++) if (o->cfg.dst[i].enabled) o->sk[o->nsk++] = sink_new(e, o->cfg.id, &o->cfg.dst[i]);
    return o;
}

void output_free(output *o)
{
    if (!o) return;
    for (int i = 0; i < o->nsk; i++) sink_free(o->sk[i]);
    free(o->sk);
    output_plan_free(o);
    car_free(&o->car);
    probe_free(o->pr);
    free(o->keep); free(o->ver);
    free(o->batch); free(o->bt); free(o->jobs);
    cf_free(&output_schema, &o->cfg);
    j_free(o->cfg_json);
    mtx_free(&o->m);
    free(o);
}

/* ------------------------------------------------------------ one packet */

static uint8_t *room(output *o, int64_t t)
{
    if (o->nb == o->cb) {
        o->cb = o->cb ? o->cb * 2 : 256;
        uint8_t *was = o->batch;
        o->batch = x_realloc(o->batch, (size_t)o->cb * TS_SIZE);
        o->bt = x_realloc(o->bt, (size_t)o->cb * sizeof *o->bt);
        for (int i = 0; i < o->nj; i++) o->jobs[i].pkt = o->batch + (o->jobs[i].pkt - was);
    }
    o->bt[o->nb] = t;
    return o->batch + (size_t)o->nb++ * TS_SIZE;
}

/* The next packet of a reader that is wanted, or NULL. Skips what is not. */
static const slot *head(output *o, reader *r)
{
    int64_t w = at_load64(&r->r->wr);
    if (w - r->rd > (int64_t)r->r->mask - 512) { /* too slow: the ring has been written over */
        r->lost += w - r->rd - r->r->mask / 2;
        r->rd = w - r->r->mask / 2;
        r->pending = 0;
        for (int i = 1; i < r->nent; i++) r->ent[i].have_cc = false;
    }
    bool pass = o->cfg.mode == MODE_PASS;
    while (r->rd < w) {
        const slot *s = &r->r->s[r->rd & r->r->mask];
        if (r->pending) return s;
        int pid = ts_pid(s->d);
        if (pass) {
            if (!(o->drop[pid >> 3] >> (pid & 7) & 1) && !(pid == PID_NULL && o->cfg.rate_mode == RATE_CBR)) return s;
        } else if (r->head[pid]) { r->pending = r->head[pid]; return s; }
        r->rd++;
    }
    return NULL;
}

static void put_pcr(output *o, uint8_t *d, const slot *s, int64_t t)
{
    if (o->cfg.pcr_restamp) ts_set_pcr(d, ts_pcr(s->d) + (t - s->pcr_t - o->delay));
}

static void send_input(output *o, reader *r, const slot *s, int64_t t)
{
    if (o->cfg.mode == MODE_PASS) {
        uint8_t *d = room(o, t);
        memcpy(d, s->d, TS_SIZE);
        if (s->flags & SF_PCR) { put_pcr(o, d, s, t); if (s->flags & SF_DISC) d[5] |= 0x80; }
        r->rd++;
        return;
    }
    mapent *m = &r->ent[r->pending];
    r->pending = m->next;
    if (!m->next) r->rd++;
    svc *v = m->svc >= 0 ? &o->sv[m->svc] : NULL;
    bool pcr = ts_has_pcr(s->d), pl = ts_has_payload(s->d);
    if (m->fl & MF_PCR_ONLY) {
        if (!pcr) return; /* takes no place; the caller tries again */
        uint8_t *d = room(o, t);
        ts_pcr_only(d, m->out, o->cc[m->out], ts_pcr(s->d), s->flags & SF_DISC);
        if (s->flags & SF_PCR) put_pcr(o, d, s, t);
        if (v) { v->pcr_t = t; v->pcr_v = ts_pcr(d); }
        return;
    }
    uint8_t *d = room(o, t);
    memcpy(d, s->d, TS_SIZE);
    ts_set_pid(d, m->out);
    /* The counter runs on over switches of the source, but losses in the input stay visible. */
    int in = ts_cc(s->d), step = pl ? 1 : 0;
    if (m->have_cc && !(s->flags & SF_DISC) && !ts_discontinuity(s->d)) {
        step = (in - m->cc_in) & 15;
        if (!pl) step = 0;
    }
    m->cc_in = (uint8_t)in;
    m->have_cc = true;
    o->cc[m->out] = (uint8_t)((o->cc[m->out] + step) & 15);
    ts_set_cc(d, o->cc[m->out]);
    if (pcr) {
        if (s->flags & SF_PCR) put_pcr(o, d, s, t);
        if (s->flags & SF_DISC) d[5] |= 0x80;
        if (v && (m->fl & MF_PCR)) { v->pcr_t = t; v->pcr_v = ts_pcr(d); }
    }
    if ((m->fl & MF_SCRAMBLE) && pl && !ts_scr(d)) {
        if (o->nj == o->cj) { o->cj = o->cj ? o->cj * 2 : 128; o->jobs = x_realloc(o->jobs, (size_t)o->cj * sizeof *o->jobs); }
        bool odd = v->odd && (wall_ms() / 1000 / v->c->scr.period_s & 1);
        o->jobs[o->nj++] = (scr_job){ d, odd ? v->odd : v->even, odd };
    }
}

/* Picks what goes out at time t. Returns false when nothing is due. */
static bool pick(output *o, int64_t t)
{
    int pid;
    uint8_t *k = car_next(&o->car, t, &pid, &o->cfg.psi);
    if (k) {
        uint8_t *d = room(o, t);
        memcpy(d, k, TS_SIZE);
        o->cc[pid] = (uint8_t)((o->cc[pid] + 1) & 15);
        ts_set_cc(d, o->cc[pid]);
        return true;
    }
    for (int guard = 0; guard < 4096; guard++) {
        reader *best = NULL;
        const slot *bs = NULL;
        for (int i = 0; i < o->nrd; i++) {
            const slot *s = head(o, &o->rd[i]);
            if (s && (!bs || s->t < bs->t)) { best = &o->rd[i]; bs = s; }
        }
        if (!bs) break;
        int64_t late = t - (bs->t + o->delay);
        if (late < 0 && late > -20 * CLK27) break;
        if (late > CLK27 + o->delay && late < 100 * CLK27) { /* more comes in than goes out: catch up */
            best->pending = 0;
            best->rd++;
            o->late_drop++;
            for (int i = 1; i < best->nent; i++) best->ent[i].have_cc = false;
            guard = 0;
            continue;
        }
        int was = o->nb;
        send_input(o, best, bs, t);
        if (o->nb > was) return true;
    }
    /* a PCR of our own where those of the input are too far apart */
    if (o->cfg.pcr_ms && o->cfg.pcr_restamp) for (int i = 0; i < o->nsv; i++) {
        svc *v = &o->sv[i];
        if (!v->pcr_t || v->pcr_out < 0 || t - v->pcr_t < MS27(o->cfg.pcr_ms) || t - v->pcr_t > MS27(400)) continue;
        uint8_t *d = room(o, t);
        v->pcr_v += t - v->pcr_t;
        v->pcr_t = t;
        ts_pcr_only(d, v->pcr_out, o->cc[v->pcr_out], v->pcr_v, false);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------ the rounds */

static int64_t next_due(output *o)
{
    int64_t d = car_due(&o->car);
    for (int i = 0; i < o->nrd; i++) {
        const slot *s = head(o, &o->rd[i]);
        if (s && s->t + o->delay < d) d = s->t + o->delay;
    }
    if (o->cfg.pcr_ms && o->cfg.pcr_restamp) for (int i = 0; i < o->nsv; i++) {
        svc *v = &o->sv[i];
        int64_t p = v->pcr_t + MS27(o->cfg.pcr_ms);
        if (v->pcr_t && v->pcr_out >= 0 && p < d && p > o->t_last - MS27(300)) d = p;
    }
    return d;
}

void output_make(output *o, int64_t now)
{
    bool plan = at_load(&o->dirty) != 0;
    for (int i = 0; i < o->nrd && !plan; i++) plan = at_load64(&o->rd[i].in->gen) != o->rd[i].gen;
    if (plan) { at_store(&o->dirty, 0); output_plan(o, now); if (o->problem[0]) engine_event(o->e, LOG_WARN, o->cfg.id, "%s", o->problem); }
    output_epg(o, now);
    o->nb = 0;
    o->nj = 0;
    if (!o->t_next || now - o->t_next > 2 * CLK27 || o->t_next - now > 2 * CLK27) { o->t_next = now; o->t_rem = 0; }
    if (o->cfg.rate_mode == RATE_CBR) {
        const int64_t num = (int64_t)TS_SIZE * 8 * CLK27;
        const int64_t q = num / o->cfg.bitrate, r = num % o->cfg.bitrate;
        while (o->t_next <= now) {
            if (!pick(o, o->t_next)) { ts_null(room(o, o->t_next)); o->null_n++; }
            o->pkt_n++;
            o->t_next += q;
            o->t_rem += r;
            if (o->t_rem >= o->cfg.bitrate) { o->t_rem -= o->cfg.bitrate; o->t_next++; }
        }
        o->t_last = o->t_next;
    } else {
        /* variable rate: every packet at its time, not closer than the peak rate allows */
        int64_t gap = (int64_t)TS_SIZE * 8 * CLK27 / (o->cfg.bitrate > 0 ? o->cfg.bitrate : 400000000);
        for (int guard = 0; guard < 20000; guard++) {
            int64_t d = next_due(o);
            if (d == INT64_MAX || d > now) break;
            int64_t t = TSR_MAX(d, o->t_last + gap);
            if (t > now) break;
            if (!pick(o, t)) break;
            o->pkt_n++;
            o->t_last = t;
        }
        o->t_next = now;
    }
}

void output_send(output *o, int64_t now)
{
    for (int i = 0; i < o->nb; i++) probe_packet(o->pr, o->batch + (size_t)i * TS_SIZE, o->bt[i]);
    for (int i = 0; i < o->nsk; i++) {
        sink *s = o->sk[i];
        if (s->packets && o->nb) s->packets(s, o->batch, o->bt, o->nb);
        if (s->tick) s->tick(s, now);
    }
}

void output_tick(output *o, int64_t now) /* ten times a second; the worker holds the lock */
{
    probe_tick(o->pr, o->t_last ? TSR_MAX(o->t_last, now - MS27(300)) : now);
    if (o->late_drop) {
        if (!o->ovf) { o->ovf = true; engine_event(o->e, LOG_ERROR, o->cfg.id, "overflow: the inputs bring more than the output rate of %d bit/s; packets are dropped", o->cfg.bitrate); }
        o->overflow_t = now;
        o->late_drop = 0;
    } else if (o->ovf && now - o->overflow_t > 10 * CLK27) { o->ovf = false; engine_event(o->e, LOG_INFO, o->cfg.id, "overflow is over"); }
}

json *output_status(output *o, bool detail)
{
    json *j = j_new(J_OBJ);
    mtx_lock(&o->m);
    j_sets(j, "id", o->cfg.id);
    j_sets(j, "name", o->cfg.name);
    j_setb(j, "enabled", o->cfg.enabled);
    j_sets(j, "mode", o->cfg.mode ? "passthrough" : "remux");
    j_sets(j, "rate_mode", o->cfg.rate_mode ? "vbr" : "cbr");
    j_seti(j, "configured_bitrate", o->cfg.bitrate);
    double br = probe_bitrate(o->pr), ns = probe_null_share(o->pr);
    j_seti(j, "bitrate", o->cfg.enabled ? (int64_t)br : 0);
    j_seti(j, "payload_bitrate", o->cfg.enabled ? (int64_t)(br * (1 - ns)) : 0);
    j_setb(j, "overflow", o->ovf);
    j_sets(j, "problem", o->problem);
    j_seti(j, "cc_errors", (int64_t)probe_cc_errors(o->pr));
    j_seti(j, "prio1", o->cfg.enabled ? probe_active(o->pr, 1) : 0);
    j_seti(j, "prio2", o->cfg.enabled ? probe_active(o->pr, 2) : 0);
    j_seti(j, "prio3", o->cfg.enabled ? probe_active(o->pr, 3) : 0);
    json *a = j_set(j, "services", j_new(J_ARR));
    for (int i = 0; i < o->nsv; i++) {
        svc *v = &o->sv[i];
        json *s = j_push(a, j_new(J_OBJ));
        char b[32];
        j_seti(s, "sid", v->sid);
        j_sets(s, "name", v->c->name[0] ? v->c->name : v->pg->name ? v->pg->name : "");
        j_sets(s, "input", v->c->input);
        j_seti(s, "program", v->pg->sid);
        j_seti(s, "pmt_pid", v->pmt_pid);
        j_sets(s, "scrambling", enum_name(key_modes, v->c->scr.mode, b));
        if (detail) {
            json *l = j_set(s, "streams", j_new(J_ARR));
            const reader *r = &o->rd[v->rd];
            for (int k = 0; k < v->pg->nes; k++) for (uint16_t e = r->head[v->pg->es[k].pid]; e; e = r->ent[e].next) {
                json *x = j_push(l, j_new(J_OBJ));
                j_seti(x, "pid", v->pg->es[k].pid);
                j_seti(x, "out", r->ent[e].out);
                j_sets(x, "codec", v->pg->es[k].d.name);
                j_sets(x, "lang", v->pg->es[k].d.lang);
            }
        }
    }
    a = j_set(j, "destinations", j_new(J_ARR));
    bool ok = true;
    int k = 0;
    for (int i = 0; i < o->cfg.ndst; i++) {
        json *s = j_push(a, j_new(J_OBJ));
        char b[32];
        dest_cfg *c = &o->cfg.dst[i];
        j_sets(s, "url", c->url);
        j_sets(s, "type", enum_name(dest_types, dest_type(c), b));
        j_setb(s, "enabled", c->enabled);
        if (!c->enabled || k >= o->nsk) continue;
        sink *q = o->sk[k++];
        mtx_lock(&q->m);
        j_setb(s, "ok", q->ok);
        j_sets(s, "info", q->state);
        ok = ok && q->ok;
        mtx_unlock(&q->m);
        j_seti(s, "bytes", at_load64(&q->bytes));
        j_seti(s, "errors", at_load64(&q->errors));
        if (q->status) q->status(q, s);
    }
    j_setb(j, "destinations_ok", ok);
    int64_t lost = 0;
    for (int i = 0; i < o->nrd; i++) lost += o->rd[i].lost;
    j_seti(j, "lost_packets", lost);
    if (detail) {
        probe_json_programs(o->pr, j);
        probe_json_pids(o->pr, j);
        probe_json_tr(o->pr, j);
    }
    mtx_unlock(&o->m);
    return j;
}

json *output_tables(output *o)
{
    json *j = j_new(J_OBJ);
    mtx_lock(&o->m);
    probe_json_tables(o->pr, j);
    mtx_unlock(&o->m);
    return j;
}
