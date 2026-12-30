#include "core.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* An input: its sources, and which of them is in use. */

input *input_new(engine *e, input_cfg *cfg, json *j, ring *keep)
{
    input *i = x_calloc(1, sizeof *i);
    i->e = e; i->refs = 1;
    i->cfg = *cfg;
    i->cfg_json = j;
    mtx_init(&i->m);
    mtx_init(&i->ctl);
    i->r = keep ? ring_ref(keep) : ring_new(i->cfg.buffer);
    i->gen = now27(); /* never the generation of an input that was here before */
    i->nsrc = i->cfg.nsrc;
    i->src = x_calloc((size_t)i->nsrc, sizeof *i->src);
    for (int k = 0; k < i->nsrc; k++) {
        source *s = &i->src[k];
        s->e = e; s->in = i; s->idx = k; s->cfg = &i->cfg.src[k];
        s->type = source_type(s->cfg);
        mtx_init(&s->m);
        mtx_init(&s->ing_m);
        if (i->cfg.enabled && (k == 0 || i->cfg.standby == RED_HOT)) source_start(s);
    }
    return i;
}

void input_close(input *i)
{
    mtx_lock(&i->ctl);
    i->closed = true;
    for (int k = 0; k < i->nsrc; k++) if (i->src[k].started) at_store(&i->src[k].stop, 1); /* all at once */
    for (int k = 0; k < i->nsrc; k++) source_stop(&i->src[k]);
    mtx_unlock(&i->ctl);
}

void input_unref(input *i)
{
    if (!i || at_add(&i->refs, -1)) return;
    for (int k = 0; k < i->nsrc; k++) { probe_free(i->src[k].pr); mtx_free(&i->src[k].m); mtx_free(&i->src[k].ing_m); }
    free(i->src);
    ring_unref(i->r);
    cf_free(&input_schema, &i->cfg);
    j_free(i->cfg_json);
    mtx_free(&i->m);
    mtx_free(&i->ctl);
    free(i);
}

ts_info *input_info(input *i)
{
    source *s = &i->src[at_load(&i->active)];
    mtx_lock(&s->m);
    ts_info *t = s->pr ? probe_info(s->pr) : NULL;
    mtx_unlock(&s->m);
    return t;
}

static bool healthy(input *i, source *s, int64_t now, int ms)
{
    int64_t last = at_load64(&s->last_pkt);
    if (!s->started || !last || now - last > MS27(ms)) return false;
    bool ok = true;
    if (i->cfg.on_errors) {
        mtx_lock(&s->m);
        ok = !probe_prio1(s->pr);
        mtx_unlock(&s->m);
    }
    return ok;
}

bool input_receiving(input *i) { int64_t t = at_load64(&i->src[at_load(&i->active)].last_pkt); return t && now27() - t < MS27(i->cfg.loss_ms); }

static bool do_switch(input *i, int k, const char *why)
{
    if (k < 0 || k >= i->nsrc) return false;
    int old = at_load(&i->active);
    if (k == old) return true;
    if (!i->src[k].started) source_start(&i->src[k]);
    mtx_lock(&i->m);
    at_store(&i->active, k);
    i->src[k].disc = true;
    i->switches++;
    mtx_unlock(&i->m);
    at_add64(&i->gen, 1);
    engine_event(i->e, LOG_WARN, i->cfg.id, "switched from source %d to source %d: %s", old + 1, k + 1, why);
    if (i->cfg.standby == RED_COLD) source_stop(&i->src[old]);
    return true;
}

bool input_switch(input *i, int k, const char *why)
{
    mtx_lock(&i->ctl);
    bool ok = !i->closed && i->cfg.enabled && do_switch(i, k, why);
    mtx_unlock(&i->ctl);
    return ok;
}

static void tick(input *i, int64_t now)
{
    for (int k = 0; k < i->nsrc; k++) {
        source *s = &i->src[k];
        if (!s->started) continue;
        mtx_lock(&s->m);
        /* a stream that ran and stopped goes on ageing; one that never came has nothing to check */
        int64_t last = at_load64(&s->last_pkt);
        if (last) probe_tick(s->pr, TSR_MAX(now - MS27(300), s->paced && now - last < MS27(1000) ? s->line_t : 0));
        if (now - last > MS27(i->cfg.loss_ms)) s->ok_since = 0;
        mtx_unlock(&s->m);
    }
    int a = at_load(&i->active);
    if (healthy(i, &i->src[a], now, i->cfg.loss_ms)) {
        i->lost_at = 0;
        if (i->alarm) { i->alarm = false; engine_event(i->e, LOG_INFO, i->cfg.id, "signal is back"); }
        if (a > 0 && i->cfg.revert) {
            int better = -1;
            if (i->cfg.standby == RED_COLD) {
                /* a cold primary has to be tried: it runs alongside until it proves good */
                if (!i->src[0].started) source_start(&i->src[0]);
            }
            for (int k = 0; k < a && better < 0; k++)
                if (healthy(i, &i->src[k], now, i->cfg.loss_ms) && i->src[k].ok_since && now - i->src[k].ok_since > (int64_t)i->cfg.revert_s * CLK27) better = k;
            if (better >= 0) do_switch(i, better, "the preferred source is good again");
        }
        return;
    }
    if (!i->lost_at) i->lost_at = now;
    bool started_long_ago = now - i->lost_at > MS27(i->cfg.loss_ms);
    if (!at_load64(&i->src[a].last_pkt) && !started_long_ago) return; /* just started */
    if (!i->alarm) { i->alarm = true; engine_event(i->e, LOG_ERROR, i->cfg.id, "no usable signal on source %d", a + 1); }
    if (i->nsrc < 2) return;
    for (int k = 0; k < i->nsrc; k++) if (k != a && healthy(i, &i->src[k], now, i->cfg.loss_ms)) { do_switch(i, k, "signal lost"); i->lost_at = now; return; }
    if (i->cfg.standby == RED_COLD && now - i->lost_at > MS27(TSR_MAX(i->cfg.loss_ms, 5000) )) { do_switch(i, (a + 1) % i->nsrc, "signal lost, trying the next source"); i->lost_at = now; }
    else if (i->cfg.standby == RED_COLD) for (int k = 0; k < i->nsrc; k++) if (k != a && !i->src[k].started) source_start(&i->src[k]);
}

/* Called ten times a second. */
void input_tick(input *i, int64_t now)
{
    if (!i->cfg.enabled) return;
    mtx_lock(&i->ctl);
    if (!i->closed) tick(i, now);
    mtx_unlock(&i->ctl);
}

json *input_tables(input *i)
{
    json *o = j_new(J_OBJ);
    source *s = &i->src[at_load(&i->active)];
    mtx_lock(&s->m);
    if (s->pr) probe_json_tables(s->pr, o); else j_set(o, "tables", j_new(J_ARR));
    mtx_unlock(&s->m);
    return o;
}

bool input_sections(input *i, int pid, int table, buf_t *out)
{
    source *s = &i->src[at_load(&i->active)];
    mtx_lock(&s->m);
    if (s->pr) probe_raw_sections(s->pr, pid, table, out);
    mtx_unlock(&s->m);
    return out->len > 0;
}

void input_reset(input *i)
{
    for (int k = 0; k < i->nsrc; k++) { source *s = &i->src[k]; mtx_lock(&s->m); if (s->pr) probe_reset_counters(s->pr); mtx_unlock(&s->m); }
}

json *input_status(input *i, bool detail)
{
    static const char *const sn[] = { "idle", "connecting", "running", "error" };
    json *o = j_new(J_OBJ);
    int a = at_load(&i->active);
    j_sets(o, "id", i->cfg.id);
    j_sets(o, "name", i->cfg.name);
    j_setb(o, "enabled", i->cfg.enabled);
    j_setb(o, "receiving", i->cfg.enabled && input_receiving(i));
    j_seti(o, "active_source", a);
    j_seti(o, "switches", i->switches);
    json *l = j_set(o, "sources", j_new(J_ARR));
    for (int k = 0; k < i->nsrc; k++) {
        source *s = &i->src[k];
        json *q = j_push(l, j_new(J_OBJ));
        char b[32];
        mtx_lock(&s->m);
        int64_t last = at_load64(&s->last_pkt);
        int size = at_load(&s->pkt_size);
        j_sets(q, "url", s->cfg->url);
        j_sets(q, "type", enum_name(source_types, s->type, b));
        j_sets(q, "state", sn[s->state]);
        j_sets(q, "info", s->info);
        j_setb(q, "receiving", last && now27() - last < MS27(i->cfg.loss_ms));
        j_seti(q, "bytes", at_load64(&s->bytes));
        j_seti(q, "packet_size", size ? size : 188);
        if (s->pr && last) {
            j_seti(q, "bitrate", (int64_t)probe_bitrate(s->pr));
            j_seti(q, "cc_errors", (int64_t)probe_cc_errors(s->pr));
            j_seti(q, "prio1", probe_active(s->pr, 1));
            j_seti(q, "prio2", probe_active(s->pr, 2));
            j_seti(q, "prio3", probe_active(s->pr, 3));
        }
        if (last && !s->paced) {
            j_setn(q, "jitter_ms", round(s->jitter_ms * 1000) / 1000);
            j_setn(q, "clock_offset_ppm", round(s->drift_ppm * 100) / 100);
        }
        if (s->rtp.received) {
            j_seti(q, "rtp_received", s->rtp.received); j_seti(q, "rtp_lost", s->rtp.lost);
            j_seti(q, "rtp_reordered", s->rtp.reordered); j_seti(q, "rtp_duplicate", s->rtp.duplicate);
        }
        if (detail && k == a && s->pr) {
            probe_json_programs(s->pr, o);
            probe_json_pids(s->pr, o);
            probe_json_tr(s->pr, o);
        } else if (k == a && s->pr) {
            ts_info *t = probe_info(s->pr);
            json *p = j_set(o, "programs", j_new(J_ARR));
            for (int g = 0; g < t->nprogs; g++) { json *x = j_push(p, j_new(J_OBJ)); j_seti(x, "sid", t->progs[g].sid); j_sets(x, "name", t->progs[g].name); }
            ts_info_unref(t);
        }
        mtx_unlock(&s->m);
    }
    json *act = j_at(l, a);
    j_seti(o, "bitrate", j_bool(act, "receiving", false) ? j_int(act, "bitrate", 0) : 0);
    j_seti(o, "cc_errors", j_int(act, "cc_errors", 0));
    j_seti(o, "prio1", j_int(act, "prio1", 0));
    j_seti(o, "prio2", j_int(act, "prio2", 0));
    j_seti(o, "prio3", j_int(act, "prio3", 0));
    return o;
}
