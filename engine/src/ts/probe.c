#include "probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

const tr_def tr_defs[TR_COUNT] = {
    { "1.1", "TS_sync_loss", 1 }, { "1.2", "Sync_byte_error", 1 }, { "1.3", "PAT_error_2", 1 },
    { "1.4", "Continuity_count_error", 1 }, { "1.5", "PMT_error_2", 1 }, { "1.6", "PID_error", 1 },
    { "2.1", "Transport_error", 2 }, { "2.2", "CRC_error", 2 }, { "2.3a", "PCR_repetition_error", 2 },
    { "2.3b", "PCR_discontinuity_indicator_error", 2 }, { "2.4", "PCR_accuracy_error", 2 },
    { "2.5", "PTS_error", 2 }, { "2.6", "CAT_error", 2 },
    { "3.1a", "NIT_actual_error", 3 }, { "3.1b", "NIT_other_error", 3 }, { "3.2", "SI_repetition_error", 3 },
    { "3.3", "Buffer_error", 3 }, { "3.4", "Unreferenced_PID", 3 }, { "3.5a", "SDT_actual_error", 3 },
    { "3.5b", "SDT_other_error", 3 }, { "3.6a", "EIT_actual_error", 3 }, { "3.6b", "EIT_other_error", 3 },
    { "3.6c", "EIT_PF_error", 3 }, { "3.7", "RST_error", 3 }, { "3.8", "TDT_error", 3 },
    { "3.9", "Empty_buffer_error", 3 }, { "3.10", "Data_delay_error", 3 },
};

/* ------------------------------------------------------- shared picture */

static uint8_t *dup(const uint8_t *d, int n) { uint8_t *p = x_malloc((size_t)n + 1); if (n) memcpy(p, d, (size_t)n); return p; }

ts_info *ts_info_ref(ts_info *i) { at_add(&i->refs, 1); return i; }

static void prog_clear(prog_info *g)
{
    for (int k = 0; k < g->nes; k++) free(g->es[k].desc);
    free(g->es); free(g->info); free(g->sdt_desc); free(g->name); free(g->provider);
}

void ts_info_unref(ts_info *i)
{
    if (!i || at_add(&i->refs, -1)) return;
    for (int k = 0; k < i->nprogs; k++) prog_clear(&i->progs[k]);
    free(i->progs); free(i->network); free(i->cat); free(i);
}

const prog_info *ts_info_prog(const ts_info *i, int sid)
{
    for (int k = 0; i && k < i->nprogs; k++)
        if (sid ? i->progs[k].sid == sid : i->progs[k].has_pmt) return &i->progs[k];
    return NULL;
}

/* ---------------------------------------------------------------- state */

enum { K_UNKNOWN, K_PSI, K_PMT, K_ES, K_PCR, K_CA, K_NULL };

typedef struct {
    int pid, kind;
    int8_t cc, dup, scr;
    bool has_pcr, any;
    int sid;                       /* the first programme that uses it */
    es_desc d;
    uint64_t packets, cc_errors;
    uint32_t win;
    double rate;
    int64_t first_t, last_t;
    bool missing, unref_reported;
    /* PCR */
    int64_t pcr, pcr_t, pcr_n;
    double acc_est, acc_b, acc_max, acc_win;
    int acc_n, acc_cbr;
    bool pcr_late;
    double pcr_ivl_max;
    /* PTS */
    int64_t pts_t;
    bool pts_late;
    /* transport buffer of the T-STD */
    double tb, tb_rate;
    int64_t tb_t, tb_empty_t;
    sect_asm *sec;
} pid_st;

typedef struct { uint64_t count; int64_t last_t; bool active; char detail[96]; } tr_st;

typedef struct {
    int pid, tid, ext, num, key2, len;
    uint8_t *d;
    uint64_t count;
    int64_t last_t, ivl;
} raw_sec;

typedef struct { int64_t last, prev; int num; bool seen, late; } seen_t;

struct probe {
    probe_cb cb;
    int16_t idx[8192];
    pid_st *pids; int npids, cap;
    int64_t n, start_t, t;
    ts_info *info;
    int64_t gen;
    bool dirty;
    /* tables being collected, merged into the picture */
    ts_info *w;
    uint64_t pat_seen[4], sdt_seen[4];
    int pat_ver, sdt_ver, cat_ver, nit_ver;
    /* repetition */
    seen_t pat, cat, nit_a, nit_o, sdt_a, sdt_o, eit0, eit1, eit_o, tdt;
    int64_t *pmt_t; int npmt_t;
    int64_t eit0_only_t;
    tr_st tr[TR_COUNT];
    raw_sec *raw; int nraw, craw; size_t raw_bytes;
    int64_t win_t; uint32_t win_n, win_null;
    double rate, null_share;
    bool scr_seen;
    bool sync_lost;
};

static ts_info *info_new(void) { ts_info *i = x_calloc(1, sizeof *i); i->refs = 1; i->tsid = i->onid = i->nid = -1; return i; }

static ts_info *info_clone(const ts_info *s)
{
    ts_info *i = info_new();
    i->has_pat = s->has_pat; i->tsid = s->tsid; i->onid = s->onid; i->nid = s->nid; i->nit_pid = s->nit_pid;
    i->network = s->network ? x_strdup(s->network) : NULL;
    i->cat = dup(s->cat, s->cat_len); i->cat_len = s->cat_len;
    i->nprogs = s->nprogs;
    i->progs = x_calloc((size_t)s->nprogs, sizeof *i->progs);
    for (int k = 0; k < s->nprogs; k++) {
        const prog_info *a = &s->progs[k];
        prog_info *b = &i->progs[k];
        *b = *a;
        b->info = dup(a->info, a->info_len);
        b->sdt_desc = dup(a->sdt_desc, a->sdt_desc_len);
        b->name = x_strdup(a->name);
        b->provider = x_strdup(a->provider);
        b->es = x_calloc((size_t)a->nes, sizeof *b->es);
        for (int j = 0; j < a->nes; j++) { b->es[j] = a->es[j]; b->es[j].desc = dup(a->es[j].desc, a->es[j].desc_len); }
    }
    return i;
}

static void raise_err(probe *p, int ind, const char *fmt, ...) PRINTF_FMT(3, 4);
static void raise_err(probe *p, int ind, const char *fmt, ...)
{
    tr_st *s = &p->tr[ind];
    s->count++;
    s->last_t = p->t;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->detail, sizeof s->detail, fmt, ap);
    va_end(ap);
    if (!s->active) {
        s->active = true;
        if (p->cb.alarm) p->cb.alarm(p->cb.ctx, ind, true, s->detail);
    }
}

static pid_st *pid_get(probe *p, int pid)
{
    int i = p->idx[pid];
    if (i >= 0) return &p->pids[i];
    if (p->npids == p->cap) { p->cap = p->cap ? p->cap * 2 : 32; p->pids = x_realloc(p->pids, (size_t)p->cap * sizeof *p->pids); }
    pid_st *s = &p->pids[p->npids];
    memset(s, 0, sizeof *s);
    s->pid = pid;
    s->cc = -1;
    s->pcr = s->pcr_t = s->pts_t = -1;
    s->first_t = s->last_t = p->t;
    p->idx[pid] = (int16_t)p->npids++;
    if (pid == PID_NULL) s->kind = K_NULL;
    else if (pid <= PID_CAT || (pid >= PID_NIT && pid <= PID_TDT)) s->kind = K_PSI;
    return s;
}

static void pid_listen(probe *p, int pid)
{
    pid_st *s = pid_get(p, pid);
    if (!s->sec) { s->sec = x_malloc(sizeof *s->sec); sect_reset(s->sec); }
}

static void probe_start(probe *p)
{
    memset(p->idx, 0xff, sizeof p->idx);
    p->w = info_new();
    p->w->progs = NULL;
    p->pat_ver = p->sdt_ver = p->cat_ver = p->nit_ver = -1;
    p->start_t = -1;
    static const int si[] = { PID_PAT, PID_CAT, PID_NIT, PID_SDT, PID_EIT, PID_RST, PID_TDT };
    for (int i = 0; i < ARRAY_LEN(si); i++) pid_listen(p, si[i]);
}

probe *probe_new(const probe_cb *cb)
{
    probe *p = x_calloc(1, sizeof *p);
    if (cb) p->cb = *cb;
    p->info = info_new();
    probe_start(p);
    return p;
}

static void probe_clear(probe *p)
{
    for (int i = 0; i < p->npids; i++) free(p->pids[i].sec);
    free(p->pids);
    for (int i = 0; i < p->nraw; i++) free(p->raw[i].d);
    free(p->raw);
    free(p->pmt_t);
    ts_info_unref(p->w);
}

void probe_free(probe *p)
{
    if (!p) return;
    probe_clear(p);
    ts_info_unref(p->info);
    free(p);
}

void probe_reset(probe *p)
{
    probe_clear(p);
    probe_cb cb = p->cb;
    ts_info *info = p->info;
    int64_t gen = p->gen;
    tr_st tr[TR_COUNT];
    memcpy(tr, p->tr, sizeof tr);
    memset(p, 0, sizeof *p);
    p->cb = cb; p->info = info; p->gen = gen;
    memcpy(p->tr, tr, sizeof tr);
    probe_start(p);
}

void probe_reset_counters(probe *p)
{
    for (int i = 0; i < TR_COUNT; i++) p->tr[i].count = 0;
    for (int i = 0; i < p->npids; i++) p->pids[i].cc_errors = 0;
}

ts_info *probe_info(probe *p) { return ts_info_ref(p->info); }
double probe_bitrate(const probe *p) { return p->rate; }
double probe_null_share(const probe *p) { return p->null_share; }
uint64_t probe_cc_errors(const probe *p) { return p->tr[TR_CC].count; }

int probe_active(const probe *p, int prio)
{
    int n = 0;
    for (int i = 0; i < TR_COUNT; i++) n += p->tr[i].active && tr_defs[i].prio == prio;
    return n;
}
bool probe_prio1(const probe *p) { return probe_active(p, 1) > 0; }

/* --------------------------------------------------------------- tables */

static void seen_mark(probe *p, seen_t *s, int ind, int min_ms, int num, const char *what)
{
    /* The sections of one table may follow each other closely, the same section may not. */
    if (s->num != num) min_ms = 0;
    s->num = num;
    if (s->seen && min_ms && p->t - s->last < MS27(min_ms) && p->t >= s->last)
        raise_err(p, ind, "%s repeated within %.1f ms", what, (double)(p->t - s->last) / 27000);
    s->prev = s->last;
    s->last = p->t;
    s->seen = true;
    s->late = false;
}

static prog_info *w_prog(probe *p, int sid)
{
    for (int k = 0; k < p->w->nprogs; k++) if (p->w->progs[k].sid == sid) return &p->w->progs[k];
    return NULL;
}

static void classify(probe *p)
{
    for (int i = 0; i < p->npids; i++) {
        pid_st *s = &p->pids[i];
        if (s->kind == K_PSI || s->kind == K_NULL) continue;
        s->kind = K_UNKNOWN;
        s->sid = 0;
        memset(&s->d, 0, sizeof s->d);
        s->tb_rate = 0;
    }
    for (int k = 0; k < p->w->nprogs; k++) {
        prog_info *g = &p->w->progs[k];
        pid_st *s = pid_get(p, g->pmt_pid);
        s->kind = K_PMT;
        s->sid = g->sid;
        s->tb_rate = 1e6;
        DESC_EACH(d, g->info, g->info_len) if (d[0] == 9 && d[1] >= 4) {
            int pid = (int)rd16(d + 4) & 0x1fff;
            if (pid != PID_NULL) { s = pid_get(p, pid); s->kind = K_CA; s->sid = g->sid; }
        }
        for (int j = 0; j < g->nes; j++) {
            s = pid_get(p, g->es[j].pid);
            s->kind = K_ES;
            s->sid = g->sid;
            s->d = g->es[j].d;
            s->tb_rate = s->d.kind == ES_AUDIO ? 2e6 : s->d.kind != ES_VIDEO ? 0
                       : s->d.codec == CODEC_MPEG2V || s->d.codec == CODEC_MPEG1V ? 18e6 : 60e6;
            DESC_EACH(d, g->es[j].desc, g->es[j].desc_len) if (d[0] == 9 && d[1] >= 4) {
                int pid = (int)rd16(d + 4) & 0x1fff;
                if (pid != PID_NULL) { s = pid_get(p, pid); s->kind = K_CA; s->sid = g->sid; }
            }
        }
        if (g->has_pmt && g->pcr_pid != PID_NULL) {
            s = pid_get(p, g->pcr_pid);
            if (s->kind == K_UNKNOWN) { s->kind = K_PCR; s->sid = g->sid; }
        }
    }
    DESC_EACH(d, p->w->cat, p->w->cat_len) if (d[0] == 9 && d[1] >= 4) {
        int pid = (int)rd16(d + 4) & 0x1fff;
        if (pid != PID_NULL) pid_get(p, pid)->kind = K_CA;
    }
    for (int i = 0; i < p->npids; i++) if (p->pids[i].kind != K_UNKNOWN) p->pids[i].unref_reported = false;
}

static void on_pat(probe *p, const uint8_t *s, int len)
{
    seen_mark(p, &p->pat, TR_PAT, 0, s[6], "PAT");
    int ver = s[5] >> 1 & 31, num = s[6], last = s[7], tsid = (int)rd16(s + 3);
    if (!(s[5] & 1)) return;
    if (ver != p->pat_ver || tsid != p->w->tsid) {
        memset(p->pat_seen, 0, sizeof p->pat_seen);
        for (int k = 0; k < p->w->nprogs; k++) p->w->progs[k].running |= 0x100; /* marks the old ones */
        p->pat_ver = ver;
        p->w->tsid = tsid;
    }
    if (p->pat_seen[num >> 6] >> (num & 63) & 1) return;
    p->pat_seen[num >> 6] |= 1ULL << (num & 63);
    for (int o = 8; o + 4 <= len - 4; o += 4) {
        int sid = (int)rd16(s + o), pid = (int)rd16(s + o + 2) & 0x1fff;
        if (!sid) { p->w->nit_pid = pid; continue; }
        prog_info *g = w_prog(p, sid);
        if (!g) {
            p->w->progs = x_realloc(p->w->progs, (size_t)(p->w->nprogs + 1) * sizeof *p->w->progs);
            g = &p->w->progs[p->w->nprogs++];
            memset(g, 0, sizeof *g);
            g->sid = sid;
            g->pcr_pid = PID_NULL;
            g->pmt_version = -1;
            g->name = x_strdup("");
            g->provider = x_strdup("");
            g->pmt_pid = pid;
        } else if (g->pmt_pid != pid) { g->pmt_pid = pid; g->pmt_version = -1; }
        g->running &= 0xff;
        pid_listen(p, pid);
    }
    for (int i = 0; i <= last; i++) if (!(p->pat_seen[i >> 6] >> (i & 63) & 1)) return;
    int n = 0;
    for (int k = 0; k < p->w->nprogs; k++) {
        if (p->w->progs[k].running & 0x100) { prog_clear(&p->w->progs[k]); continue; }
        if (n != k) p->w->progs[n] = p->w->progs[k];
        n++;
    }
    p->w->nprogs = n;
    p->w->has_pat = true;
    p->pmt_t = x_realloc(p->pmt_t, (size_t)(n + 1) * sizeof *p->pmt_t);
    for (int k = 0; k < n; k++) p->pmt_t[k] = p->t;
    p->npmt_t = n;
    p->sdt_ver = -1;
    classify(p);
    p->dirty = true;
}

static void on_pmt(probe *p, int pid, const uint8_t *s, int len)
{
    int sid = (int)rd16(s + 3), ver = s[5] >> 1 & 31;
    prog_info *g = w_prog(p, sid);
    if (!g || g->pmt_pid != pid || !(s[5] & 1) || len < 16) return;
    int k = (int)(g - p->w->progs);
    if (k < p->npmt_t) p->pmt_t[k] = p->t;
    if (g->has_pmt && g->pmt_version == ver) return;
    int il = (int)rd16(s + 10) & 0xfff;
    if (12 + il > len - 4) return;
    for (int j = 0; j < g->nes; j++) free(g->es[j].desc);
    free(g->es); free(g->info);
    g->es = NULL; g->nes = 0;
    g->pcr_pid = (int)rd16(s + 8) & 0x1fff;
    g->info = dup(s + 12, il); g->info_len = il;
    for (int o = 12 + il; o + 5 <= len - 4;) {
        int dl = (int)rd16(s + o + 3) & 0xfff;
        if (o + 5 + dl > len - 4) break;
        g->es = x_realloc(g->es, (size_t)(g->nes + 1) * sizeof *g->es);
        es_info *e = &g->es[g->nes++];
        e->type = s[o];
        e->pid = (int)rd16(s + o + 1) & 0x1fff;
        e->desc = dup(s + o + 5, dl); e->desc_len = dl;
        e->d = es_describe(e->type, e->desc, dl);
        o += 5 + dl;
    }
    g->has_pmt = true;
    g->pmt_version = ver;
    classify(p);
    p->dirty = true;
}

static void on_sdt(probe *p, const uint8_t *s, int len)
{
    if (len < 15) return;
    int ver = s[5] >> 1 & 31, num = s[6];
    if (ver != p->sdt_ver) { p->sdt_ver = ver; memset(p->sdt_seen, 0, sizeof p->sdt_seen); }
    if ((p->sdt_seen[num >> 6] >> (num & 63) & 1) || !p->w->has_pat) return;
    p->sdt_seen[num >> 6] |= 1ULL << (num & 63);
    p->w->onid = (int)rd16(s + 8);
    for (int o = 11; o + 5 <= len - 4;) {
        int dl = (int)rd16(s + o + 3) & 0xfff;
        if (o + 5 + dl > len - 4) break;
        prog_info *g = w_prog(p, (int)rd16(s + o));
        if (g) {
            g->has_sdt = true;
            g->eit_flags = s[o + 2] & 3;
            g->running = s[o + 3] >> 5;
            g->free_ca = s[o + 3] >> 4 & 1;
            free(g->sdt_desc);
            g->sdt_desc = dup(s + o + 5, dl); g->sdt_desc_len = dl;
            const uint8_t *d = desc_find(g->sdt_desc, dl, 0x48, NULL);
            if (d && d[1] >= 3 && 3 + d[3] < 2 + d[1]) {
                int pl = d[3], nl = d[4 + pl];
                if (3 + pl + nl <= d[1]) {
                    free(g->name); free(g->provider);
                    g->stype = d[2];
                    g->provider = dvb_text(d + 4, pl);
                    g->name = dvb_text(d + 5 + pl, nl);
                }
            }
        }
        o += 5 + dl;
    }
    p->dirty = true;
}

static void on_nit(probe *p, const uint8_t *s, int len)
{
    int ver = s[5] >> 1 & 31;
    if (ver == p->nit_ver || len < 16) return;
    p->nit_ver = ver;
    p->w->nid = (int)rd16(s + 3);
    int dl = (int)rd16(s + 8) & 0xfff;
    if (10 + dl > len) return;
    const uint8_t *d = desc_find(s + 10, dl, 0x40, NULL);
    if (d) { free(p->w->network); p->w->network = dvb_text(d + 2, d[1]); }
    p->dirty = true;
}

static void raw_store(probe *p, int pid, const uint8_t *s, int len)
{
    int tid = s[0];
    if ((tid >= 0x50 && tid <= 0x6F) || tid == 0x80 || tid == 0x81 || p->raw_bytes > 4u << 20) return;
    bool lng = s[1] & 0x80;
    int ext = lng ? (int)rd16(s + 3) : 0, num = lng ? s[6] : 0, key2 = 0;
    if ((tid == 0x4E || tid == 0x4F) && len > 12) key2 = (int)rd32(s + 8);
    else if ((tid == 0x42 || tid == 0x46) && len > 10) key2 = (int)rd16(s + 8);
    raw_sec *r = NULL;
    for (int i = 0; i < p->nraw; i++) {
        raw_sec *q = &p->raw[i];
        if (q->tid == tid && q->pid == pid && q->ext == ext && q->num == num && q->key2 == key2) { r = q; break; }
    }
    if (!r) {
        if (p->nraw >= 2000) return;
        if (p->nraw == p->craw) { p->craw = p->craw ? p->craw * 2 : 32; p->raw = x_realloc(p->raw, (size_t)p->craw * sizeof *p->raw); }
        r = &p->raw[p->nraw++];
        memset(r, 0, sizeof *r);
        r->pid = pid; r->tid = tid; r->ext = ext; r->num = num; r->key2 = key2;
    } else r->ivl = p->t - r->last_t;
    r->count++;
    r->last_t = p->t;
    if (r->len != len || memcmp(r->d, s, (size_t)len)) {
        p->raw_bytes += (size_t)(len - r->len);
        free(r->d);
        r->d = dup(s, len);
        r->len = len;
    }
}

static void on_section(void *ctx, int pid, const uint8_t *s, int len)
{
    probe *p = ctx;
    int tid = s[0];
    if (!sec_crc_ok(s, len)) { raise_err(p, TR_CRC, "PID %d table 0x%02X", pid, tid); return; }
    if ((s[1] & 0x80) && len < 12) return;
    switch (pid) {
    case PID_PAT:
        if (tid != 0) { raise_err(p, TR_PAT, "table 0x%02X on PID 0", tid); return; }
        on_pat(p, s, len);
        break;
    case PID_CAT:
        if (tid != 1) { raise_err(p, TR_CAT, "table 0x%02X on PID 1", tid); return; }
        seen_mark(p, &p->cat, TR_CAT, 0, s[6], "CAT");
        if ((s[5] >> 1 & 31) != p->cat_ver) {
            p->cat_ver = s[5] >> 1 & 31;
            free(p->w->cat);
            p->w->cat = dup(s + 8, len - 12); p->w->cat_len = len - 12;
            classify(p);
            p->dirty = true;
        }
        break;
    case PID_NIT:
        if (tid == 0x40) { seen_mark(p, &p->nit_a, TR_SI_REP, 25, s[6], "NIT actual"); on_nit(p, s, len); }
        else if (tid == 0x41) seen_mark(p, &p->nit_o, TR_NIT_OTHER, 0, s[6], "NIT other");
        else if (tid != 0x72) raise_err(p, TR_NIT_ACTUAL, "table 0x%02X on PID 16", tid);
        break;
    case PID_SDT:
        if (tid == 0x42) { seen_mark(p, &p->sdt_a, TR_SI_REP, 25, s[6], "SDT actual"); on_sdt(p, s, len); }
        else if (tid == 0x46) seen_mark(p, &p->sdt_o, TR_SDT_OTHER, 0, s[6], "SDT other");
        else if (tid != 0x4A && tid != 0x72) raise_err(p, TR_SDT_ACTUAL, "table 0x%02X on PID 17", tid);
        break;
    case PID_EIT:
        if (tid == 0x4E) seen_mark(p, s[6] ? &p->eit1 : &p->eit0, TR_EIT_ACTUAL, 0, s[6], "EIT");
        else if (tid == 0x4F) seen_mark(p, &p->eit_o, TR_EIT_OTHER, 0, s[6], "EIT other");
        else if ((tid < 0x50 || tid > 0x6F) && tid != 0x72) raise_err(p, TR_EIT_ACTUAL, "table 0x%02X on PID 18", tid);
        break;
    case PID_RST:
        if (tid != 0x71 && tid != 0x72) raise_err(p, TR_RST, "table 0x%02X on PID 19", tid);
        break;
    case PID_TDT:
        if (tid == 0x70) seen_mark(p, &p->tdt, TR_SI_REP, 25, 0, "TDT");
        else if (tid != 0x72 && tid != 0x73) raise_err(p, TR_TDT, "table 0x%02X on PID 20", tid);
        break;
    default:
        if (tid == 0x02) on_pmt(p, pid, s, len);
        break;
    }
    raw_store(p, pid, s, len);
    if (p->cb.section) p->cb.section(p->cb.ctx, pid, s, len);
}

/* -------------------------------------------------------------- packets */

void probe_sync(probe *p, bool lost, int bad, int64_t t)
{
    if (t > p->t) p->t = t;
    p->sync_lost = lost;
    if (bad > 0) raise_err(p, TR_SYNC_BYTE, "%d bytes without sync", bad);
    if (lost) raise_err(p, TR_SYNC_LOSS, "synchronisation lost");
}

static void do_pcr(probe *p, pid_st *s, const uint8_t *pkt, int64_t t)
{
    int64_t pcr = ts_pcr(pkt);
    bool disc = ts_discontinuity(pkt);
    if (s->has_pcr && s->pcr >= 0 && !disc) {
        int64_t dt = t - s->pcr_t, dp = wrap_diff(pcr, s->pcr, PCR_WRAP);
        double ms = (double)dt / 27000;
        if (ms > s->pcr_ivl_max) s->pcr_ivl_max = ms;
        if (dt > MS27(100) && !s->pcr_late) raise_err(p, TR_PCR_REP, "PID %d: %.0f ms without PCR", s->pid, ms);
        if (dp < 0 || dp > MS27(100)) {
            raise_err(p, TR_PCR_DISC, "PID %d: step of %.1f ms", s->pid, (double)dp / 27000);
            s->acc_n = 0;
        } else {
            /* How far the PCR is off a constant bit rate; only a CBR stream can be judged. */
            double dn = (double)(p->n - s->pcr_n);
            if (dn > 0) {
                if (s->acc_n == 0) { s->acc_b = (double)dp / dn; s->acc_est = 0; s->acc_cbr = 0; s->acc_n = 1; }
                else {
                    double err = s->acc_est + ((double)dp - s->acc_b * dn);
                    if (fabs((double)dp - s->acc_b * dn) < 0.01 * s->acc_b * dn) s->acc_cbr = TSR_MIN(s->acc_cbr + 1, 1000);
                    else s->acc_cbr = 0;
                    double k = s->acc_n < 50 ? 1.0 / (s->acc_n + 1) : 0.05;
                    s->acc_est = err * (1 - 2 * k > 0 ? 1 - 2 * k : 0);
                    s->acc_b += k * k * err / dn;
                    if (s->acc_n < 1000000) s->acc_n++;
                    double ns = fabs(err) * 1000 / 27;
                    if (s->acc_cbr >= 100) {
                        if (ns > s->acc_win) s->acc_win = ns;
                        if (ns > 500) raise_err(p, TR_PCR_ACC, "PID %d: %.0f ns", s->pid, ns);
                    }
                }
            }
        }
    } else s->acc_n = 0;
    s->pcr_late = false;
    s->has_pcr = true;
    s->pcr = pcr;
    s->pcr_t = t;
    s->pcr_n = p->n;
}

/* The 512-byte transport buffer in front of each decoder: it must neither
 * overflow (3.3) nor fail to run empty for a second (3.9). */
static void do_buffer(probe *p, pid_st *s, int64_t t)
{
    double rate = s->tb_rate;
    if (s->d.kind == ES_VIDEO && rate < 20e6 && s->rate > 15e6) rate = 96e6;
    if (s->tb_t) s->tb -= (double)(t - s->tb_t) * rate / 8 / CLK27;
    if (s->tb <= 0) { s->tb = 0; s->tb_empty_t = t; }
    s->tb_t = t;
    s->tb += TS_SIZE;
    if (s->tb > 512) {
        raise_err(p, TR_BUFFER, "PID %d: transport buffer overflow", s->pid);
        s->tb = 512;
    }
    if (s->tb_empty_t && t - s->tb_empty_t > CLK27) {
        raise_err(p, TR_EMPTY_BUFFER, "PID %d: transport buffer not empty for 1 s", s->pid);
        s->tb_empty_t = t;
    }
}

static int64_t pcr_now(probe *p, int sid, int64_t t)
{
    prog_info *g = w_prog(p, sid);
    if (!g || g->pcr_pid == PID_NULL || p->idx[g->pcr_pid] < 0) return -1;
    pid_st *s = &p->pids[p->idx[g->pcr_pid]];
    if (s->pcr < 0 || t - s->pcr_t > MS27(500)) return -1;
    return (s->pcr + (t - s->pcr_t)) % PCR_WRAP;
}

void probe_packet(probe *p, const uint8_t *k, int64_t t)
{
    if (t < p->t) t = p->t;
    p->t = t;
    if (p->start_t < 0) {
        p->start_t = p->win_t = t;
        for (int i = 0; i < p->npids; i++) p->pids[i].first_t = p->pids[i].last_t = t;
    }
    p->n++;
    p->win_n++;
    int pid = ts_pid(k);
    if (pid == PID_NULL) p->win_null++;
    pid_st *s = pid_get(p, pid);
    if (!s->any) s->first_t = t;
    s->any = true;
    s->missing = false;
    s->last_t = t;
    s->packets++;
    s->win++;
    if (pid == PID_NULL) return;
    if (ts_tei(k)) { raise_err(p, TR_TRANSPORT, "PID %d", pid); return; }

    int cc = ts_cc(k);
    bool pl = ts_has_payload(k), disc = ts_discontinuity(k), dupl = false;
    if (s->cc >= 0 && !disc) {
        if (pl) {
            if (cc == s->cc && !s->dup) { s->dup = 1; dupl = true; }
            else if (cc != ((s->cc + 1) & 15)) {
                s->cc_errors++;
                s->dup = 0;
                raise_err(p, TR_CC, "PID %d: %d after %d", pid, cc, s->cc);
            } else s->dup = 0;
        } else if (cc != s->cc) { s->cc_errors++; raise_err(p, TR_CC, "PID %d: counter moved without payload", pid); }
    } else s->dup = 0;
    s->cc = (int8_t)cc;

    int scr = ts_scr(k);
    if (pl) s->scr = (int8_t)scr;
    if (scr) {
        p->scr_seen = true;
        if (pid == PID_PAT) raise_err(p, TR_PAT, "PAT is scrambled");
        else if (s->kind == K_PMT) raise_err(p, TR_PMT, "PMT on PID %d is scrambled", pid);
    }
    if (ts_has_pcr(k)) do_pcr(p, s, k, t);
    if (s->tb_rate > 0) do_buffer(p, s, t);

    if (s->sec && !dupl) sect_push(s->sec, k, on_section, p);
    /* pid_get inside the callback may move the array */
    s = &p->pids[p->idx[pid]];
    if (s->kind == K_ES && pl && ts_pusi(k) && !scr && (s->d.kind == ES_VIDEO || s->d.kind == ES_AUDIO)) {
        int o = ts_payload_off(k);
        pes_hdr h;
        if (o < TS_SIZE && pes_parse(k + o, TS_SIZE - o, &h) && h.pts >= 0) {
            if (s->pts_t >= 0 && t - s->pts_t > MS27(700) && !s->pts_late)
                raise_err(p, TR_PTS, "PID %d: %.0f ms without PTS", pid, (double)(t - s->pts_t) / 27000);
            s->pts_late = false;
            s->pts_t = t;
            int64_t pcr = pcr_now(p, s->sid, t);
            if (pcr >= 0) {
                int64_t dts = h.dts >= 0 ? h.dts : h.pts, d = wrap_diff(dts, pcr / 300, PTS_WRAP);
                int64_t lim = s->d.codec == CODEC_H264 || s->d.codec == CODEC_HEVC || s->d.codec == CODEC_VVC ? 900000 : 90000;
                if (d > lim || d < -90000) raise_err(p, TR_DATA_DELAY, "PID %d: %.2f s", pid, (double)d / 90000);
            }
        }
    }
    if (p->dirty) {
        p->dirty = false;
        ts_info *n = info_clone(p->w), *o = p->info;
        n->gen = ++p->gen;
        p->info = n;
        ts_info_unref(o);
        if (p->cb.tables) p->cb.tables(p->cb.ctx);
    }
}

static void check(probe *p, seen_t *s, int ind, int ms, const char *what, bool required, int64_t now)
{
    int64_t since = s->seen ? s->last : p->start_t;
    if (!s->seen && !required) return;
    if (now - since > MS27(ms) && !(s->late && now - p->tr[ind].last_t < MS27(ms))) {
        s->late = true;
        raise_err(p, ind, "no %s for %.1f s", what, (double)(now - since) / CLK27);
    }
}

void probe_tick(probe *p, int64_t now)
{
    if (p->start_t >= 0 && now > p->t) p->t = now;
    if (p->start_t >= 0) {
        check(p, &p->pat, TR_PAT, 500, "PAT", true, now);
        check(p, &p->nit_a, TR_NIT_ACTUAL, 10000, "NIT actual", true, now);
        check(p, &p->nit_o, TR_NIT_OTHER, 10000, "NIT other", false, now);
        check(p, &p->sdt_a, TR_SDT_ACTUAL, 2000, "SDT actual", true, now);
        check(p, &p->sdt_o, TR_SDT_OTHER, 10000, "SDT other", false, now);
        check(p, &p->eit0, TR_EIT_ACTUAL, 2000, "EIT present", false, now);
        check(p, &p->eit1, TR_EIT_ACTUAL, 2000, "EIT following", false, now);
        check(p, &p->eit_o, TR_EIT_OTHER, 10000, "EIT other", false, now);
        check(p, &p->tdt, TR_TDT, 30000, "TDT", true, now);
        if (p->eit0.seen != p->eit1.seen && now - (p->eit0.seen ? p->eit0.last : p->eit1.last) < MS27(2000)) {
            if (!p->eit0_only_t) p->eit0_only_t = now;
            else if (now - p->eit0_only_t > MS27(5000)) { raise_err(p, TR_EIT_PF, "only one of present and following"); p->eit0_only_t = now; }
        } else p->eit0_only_t = 0;
        if (p->scr_seen && !p->cat.seen && now - p->start_t > MS27(1000) && now - p->tr[TR_CAT].last_t > MS27(1000))
            raise_err(p, TR_CAT, "scrambled packets but no CAT");
        for (int k = 0; k < p->npmt_t && k < p->w->nprogs; k++)
            if (now - p->pmt_t[k] > MS27(500)) {
                raise_err(p, TR_PMT, "no PMT for service %d", p->w->progs[k].sid);
                p->pmt_t[k] = now;
            }
        for (int i = 0; i < p->npids; i++) {
            pid_st *s = &p->pids[i];
            if ((s->kind == K_ES && s->d.kind != ES_SUBTITLE && s->d.kind != ES_DATA && s->d.kind != ES_OTHER) || s->kind == K_PCR) {
                if (now - s->last_t > MS27(5000) && !(s->missing && now - p->tr[TR_PID].last_t < MS27(5000))) {
                    s->missing = true;
                    raise_err(p, TR_PID, "PID %d missing", s->pid);
                }
            }
            if (s->has_pcr && s->pcr_t >= 0 && !s->pcr_late && now - s->pcr_t > MS27(100) && now - s->last_t < MS27(100)) {
                s->pcr_late = true;
                raise_err(p, TR_PCR_REP, "PID %d: PCR late", s->pid);
            }
            if (s->kind == K_UNKNOWN && s->any && !s->unref_reported && p->w->has_pat && now - s->first_t > MS27(500)
                && s->pid > 0x1f && now - p->pat.last < MS27(500)) {
                bool all = true;
                for (int k = 0; k < p->w->nprogs; k++) all = all && p->w->progs[k].has_pmt;
                if (all) { s->unref_reported = true; raise_err(p, TR_UNREF, "PID %d", s->pid); }
            }
        }
    }
    int64_t dt = p->t - p->win_t; /* up to the last packet, which may be younger than the tick */
    if (p->start_t >= 0 && dt >= CLK27) {
        double f = (double)TS_SIZE * 8 * CLK27 / (double)dt;
        double r = p->win_n * f;
        p->rate = p->rate > 0 && p->win_n ? p->rate * 0.5 + r * 0.5 : r;
        p->null_share = p->win_n ? (double)p->win_null / p->win_n : 0;
        for (int i = 0; i < p->npids; i++) {
            pid_st *s = &p->pids[i];
            r = s->win * f;
            s->rate = s->rate > 0 && s->win ? s->rate * 0.5 + r * 0.5 : r;
            s->win = 0;
            s->acc_max = s->acc_win > s->acc_max ? s->acc_win : s->acc_max * 0.9 + s->acc_win * 0.1;
            s->acc_win = 0;
            s->pcr_ivl_max *= 0.95;
        }
        p->win_n = p->win_null = 0;
        p->win_t = p->t;
    }
    for (int i = 0; i < TR_COUNT; i++) {
        tr_st *s = &p->tr[i];
        if (s->active && now - s->last_t > 5 * CLK27 && !(i == TR_SYNC_LOSS && p->sync_lost)) {
            s->active = false;
            if (p->cb.alarm) p->cb.alarm(p->cb.ctx, i, false, "");
        }
    }
}

/* ----------------------------------------------------------------- JSON */

void probe_json_tr(const probe *p, json *o)
{
    json *a = j_set(o, "tr101290", j_new(J_ARR));
    int64_t now = now27();
    for (int i = 0; i < TR_COUNT; i++) {
        const tr_st *s = &p->tr[i];
        json *e = j_push(a, j_new(J_OBJ));
        j_sets(e, "no", tr_defs[i].no);
        j_sets(e, "name", tr_defs[i].name);
        j_seti(e, "priority", tr_defs[i].prio);
        j_seti(e, "count", (int64_t)s->count);
        j_setb(e, "active", s->active);
        if (s->count) {
            j_sets(e, "detail", s->detail);
            j_seti(e, "ago_ms", TSR_MAX(0, (now - s->last_t) / 27000));
        }
    }
}

static const char *kind_name(const pid_st *s)
{
    switch (s->pid) {
    case PID_PAT: return "PAT"; case PID_CAT: return "CAT"; case PID_NIT: return "NIT"; case PID_SDT: return "SDT/BAT";
    case PID_EIT: return "EIT"; case PID_RST: return "RST"; case PID_TDT: return "TDT/TOT"; case PID_NULL: return "Null packets";
    }
    switch (s->kind) {
    case K_PMT: return "PMT"; case K_ES: return s->d.name; case K_PCR: return "PCR"; case K_CA: return "ECM/EMM";
    }
    return "Unreferenced";
}

void probe_json_programs(const probe *p, json *o)
{
    const ts_info *i = p->info;
    if (i->has_pat) j_seti(o, "tsid", i->tsid);
    if (i->onid >= 0) j_seti(o, "onid", i->onid);
    if (i->nid >= 0) j_seti(o, "nid", i->nid);
    if (i->network) j_sets(o, "network", i->network);
    json *a = j_set(o, "programs", j_new(J_ARR));
    for (int k = 0; k < i->nprogs; k++) {
        const prog_info *g = &i->progs[k];
        json *e = j_push(a, j_new(J_OBJ));
        j_seti(e, "sid", g->sid);
        j_sets(e, "name", g->name);
        j_sets(e, "provider", g->provider);
        j_seti(e, "type", g->stype);
        j_seti(e, "pmt_pid", g->pmt_pid);
        j_seti(e, "pcr_pid", g->pcr_pid);
        double rate = 0;
        bool scr = false;
        json *l = j_set(e, "streams", j_new(J_ARR));
        for (int j = 0; j < g->nes; j++) {
            const es_info *s = &g->es[j];
            json *t = j_push(l, j_new(J_OBJ));
            j_seti(t, "pid", s->pid);
            j_seti(t, "type", s->type);
            j_sets(t, "codec", s->d.name);
            static const char *const kn[] = { "other", "video", "audio", "subtitle", "data" };
            j_sets(t, "kind", kn[s->d.kind]);
            if (s->d.lang[0]) j_sets(t, "lang", s->d.lang);
            const pid_st *ps = p->idx[s->pid] >= 0 ? &p->pids[p->idx[s->pid]] : NULL;
            j_seti(t, "bitrate", ps ? (int64_t)ps->rate : 0);
            j_setb(t, "scrambled", ps && ps->scr);
            if (ps) { rate += ps->rate; scr = scr || ps->scr; }
        }
        j_seti(e, "bitrate", (int64_t)rate);
        j_setb(e, "scrambled", scr);
    }
}

static int cmp_pid(const void *a, const void *b) { return (*(const pid_st *const *)a)->pid - (*(const pid_st *const *)b)->pid; }

void probe_json_pids(const probe *p, json *o)
{
    json *a = j_set(o, "pids", j_new(J_ARR));
    const pid_st **v = x_malloc(sizeof *v * (size_t)(p->npids + 1));
    int n = 0;
    for (int i = 0; i < p->npids; i++) if (p->pids[i].packets) v[n++] = &p->pids[i];
    qsort(v, (size_t)n, sizeof *v, cmp_pid);
    for (int i = 0; i < n; i++) {
        const pid_st *s = v[i];
        json *e = j_push(a, j_new(J_OBJ));
        j_seti(e, "pid", s->pid);
        j_sets(e, "content", kind_name(s));
        if (s->d.lang[0]) j_sets(e, "lang", s->d.lang);
        if (s->sid) j_seti(e, "sid", s->sid);
        j_seti(e, "bitrate", (int64_t)s->rate);
        j_seti(e, "packets", (int64_t)s->packets);
        j_seti(e, "cc_errors", (int64_t)s->cc_errors);
        j_setb(e, "scrambled", s->scr != 0);
        if (s->has_pcr) {
            j_setb(e, "pcr", true);
            j_setn(e, "pcr_interval_ms", round(s->pcr_ivl_max * 10) / 10);
            if (s->acc_cbr >= 100) j_setn(e, "pcr_accuracy_ns", round(s->acc_max));
        }
    }
    free(v);
}

static int cmp_raw(const void *a, const void *b)
{
    const raw_sec *x = *(const raw_sec *const *)a, *y = *(const raw_sec *const *)b;
    if (x->pid != y->pid) return x->pid - y->pid;
    if (x->tid != y->tid) return x->tid - y->tid;
    if (x->ext != y->ext) return x->ext - y->ext;
    return x->num - y->num;
}

void probe_json_tables(const probe *p, json *o)
{
    json *a = j_set(o, "tables", j_new(J_ARR));
    const raw_sec **v = x_malloc(sizeof *v * (size_t)(p->nraw + 1));
    for (int i = 0; i < p->nraw; i++) v[i] = &p->raw[i];
    qsort(v, (size_t)p->nraw, sizeof *v, cmp_raw);
    for (int i = 0; i < p->nraw; i++) {
        json *e = j_push(a, psi_section_json(v[i]->pid, v[i]->d, v[i]->len));
        if (v[i]->ivl > 0) j_seti(e, "interval_ms", v[i]->ivl / 27000);
        j_seti(e, "received", (int64_t)v[i]->count);
    }
    free(v);
}

void probe_raw_sections(const probe *p, int pid, int tid, buf_t *out)
{
    for (int i = 0; i < p->nraw; i++)
        if ((pid < 0 || p->raw[i].pid == pid) && (tid < 0 || p->raw[i].tid == tid)) buf_put(out, p->raw[i].d, (size_t)p->raw[i].len);
}

/* ------------------------------------------------------- decoded tables */

static const char *desc_name(int t)
{
    static const struct { uint8_t t; const char *n; } k[] = {
        { 0x02,"video_stream" },{ 0x03,"audio_stream" },{ 0x05,"registration" },{ 0x06,"data_stream_alignment" },
        { 0x09,"CA" },{ 0x0A,"ISO_639_language" },{ 0x0B,"system_clock" },{ 0x0E,"maximum_bitrate" },{ 0x11,"STD" },
        { 0x13,"carousel_identifier" },{ 0x1C,"MPEG-4_audio" },{ 0x28,"AVC_video" },{ 0x2A,"AVC_timing_and_HRD" },{ 0x2B,"MPEG-2_AAC_audio" },
        { 0x38,"HEVC_video" },{ 0x40,"network_name" },{ 0x41,"service_list" },{ 0x43,"satellite_delivery_system" },
        { 0x44,"cable_delivery_system" },{ 0x47,"bouquet_name" },{ 0x48,"service" },{ 0x49,"country_availability" },
        { 0x4A,"linkage" },{ 0x4D,"short_event" },{ 0x4E,"extended_event" },{ 0x50,"component" },{ 0x52,"stream_identifier" },
        { 0x53,"CA_identifier" },{ 0x54,"content" },{ 0x55,"parental_rating" },{ 0x56,"teletext" },{ 0x58,"local_time_offset" },
        { 0x59,"subtitling" },{ 0x5A,"terrestrial_delivery_system" },{ 0x5F,"private_data_specifier" },{ 0x64,"data_broadcast" },
        { 0x65,"scrambling" },{ 0x66,"data_broadcast_id" },{ 0x69,"PDC" },{ 0x6A,"AC-3" },{ 0x6F,"application_signalling" },
        { 0x73,"default_authority" },{ 0x76,"content_identifier" },{ 0x7A,"enhanced_AC-3" },{ 0x7C,"AAC" },{ 0x7F,"extension" },
        { 0x83,"logical_channel" },
    };
    for (int i = 0; i < ARRAY_LEN(k); i++) if (k[i].t == t) return k[i].n;
    return t >= 0x80 ? "user_private" : "descriptor";
}

json *psi_descriptors_json(const uint8_t *d, int n)
{
    json *a = j_new(J_ARR);
    char hex[520];
    DESC_EACH(p, d, n) {
        json *e = j_push(a, j_new(J_OBJ));
        const uint8_t *b = p + 2;
        int l = p[1];
        j_seti(e, "tag", p[0]);
        j_sets(e, "name", desc_name(p[0]));
        hex_encode(b, (size_t)l, hex);
        j_sets(e, "data", hex);
        char t[256] = "", *s = NULL, *s2 = NULL;
        switch (p[0]) {
        case 0x05: if (l >= 4) snprintf(t, sizeof t, "%.4s", (const char *)b); break;
        case 0x09: if (l >= 4) snprintf(t, sizeof t, "CA system 0x%04X, PID %d", rd16(b), rd16(b + 2) & 0x1fff); break;
        case 0x0A: if (l >= 4) snprintf(t, sizeof t, "%.3s", (const char *)b); break;
        case 0x40: case 0x47: s = dvb_text(b, l); break;
        case 0x48:
            if (l >= 3 && b[1] + 3 <= l && b[1] + 3 + b[2 + b[1]] <= l) {
                s = dvb_text(b + 3 + b[1], b[2 + b[1]]); s2 = dvb_text(b + 2, b[1]);
                snprintf(t, sizeof t, "%s (%s), type 0x%02X", s, s2, b[0]);
                free(s); s = NULL;
            }
            break;
        case 0x4D: if (l >= 5 && 4 + b[3] <= l) { snprintf(t, sizeof t, "%.3s: ", (const char *)b); s2 = dvb_text(b + 4, b[3]); s = x_sprintf("%s%s", t, s2); } break;
        case 0x52: if (l >= 1) snprintf(t, sizeof t, "component %d", b[0]); break;
        case 0x65: if (l >= 1) snprintf(t, sizeof t, "mode 0x%02X", b[0]); break;
        default: break;
        }
        if (s || t[0]) j_sets(e, "text", s ? s : t);
        free(s);
        free(s2);
    }
    return a;
}

static void events_json(json *o, const uint8_t *s, int from, int len)
{
    json *a = j_set(o, "events", j_new(J_ARR));
    for (int i = from; i + 12 <= len - 4;) {
        int dl = (int)rd16(s + i + 10) & 0xfff;
        if (i + 12 + dl > len - 4) break;
        json *e = j_push(a, j_new(J_OBJ));
        j_seti(e, "id", rd16(s + i));
        char t[32];
        int64_t st = si_time_parse(s + i + 2);
        if (st >= 0) { time_format(st, t, sizeof t); j_sets(e, "start", t); }
        j_seti(e, "duration", bcd_dec(s[i + 7]) * 3600 + bcd_dec(s[i + 8]) * 60 + bcd_dec(s[i + 9]));
        j_seti(e, "running", s[i + 10] >> 5);
        j_set(e, "descriptors", psi_descriptors_json(s + i + 12, dl));
        i += 12 + dl;
    }
}

json *psi_section_json(int pid, const uint8_t *s, int len)
{
    json *o = j_new(J_OBJ);
    int tid = s[0];
    const char *n = tid == 0 ? "PAT" : tid == 1 ? "CAT" : tid == 2 ? "PMT" : tid == 0x40 ? "NIT actual" : tid == 0x41 ? "NIT other"
        : tid == 0x42 ? "SDT actual" : tid == 0x46 ? "SDT other" : tid == 0x4A ? "BAT" : tid == 0x4E ? "EIT p/f actual"
        : tid == 0x4F ? "EIT p/f other" : tid >= 0x50 && tid < 0x60 ? "EIT schedule actual" : tid >= 0x60 && tid < 0x70 ? "EIT schedule other"
        : tid == 0x70 ? "TDT" : tid == 0x71 ? "RST" : tid == 0x72 ? "Stuffing" : tid == 0x73 ? "TOT" : "Private";
    j_seti(o, "pid", pid);
    j_seti(o, "table_id", tid);
    j_sets(o, "table", n);
    j_seti(o, "length", len);
    int end = len - 4;
    char t[32];
    if ((s[1] & 0x80) && len >= 12) {
        j_seti(o, "ext", rd16(s + 3));
        j_seti(o, "version", s[5] >> 1 & 31);
        j_setb(o, "current", s[5] & 1);
        j_seti(o, "section", s[6]);
        j_seti(o, "last_section", s[7]);
    }
    if (tid == 0) {
        json *a = j_set(o, "programs", j_new(J_ARR));
        for (int i = 8; i + 4 <= end; i += 4) {
            json *e = j_push(a, j_new(J_OBJ));
            j_seti(e, "program", rd16(s + i));
            j_seti(e, "pid", rd16(s + i + 2) & 0x1fff);
        }
    } else if (tid == 1) j_set(o, "descriptors", psi_descriptors_json(s + 8, end - 8));
    else if (tid == 2 && len >= 16) {
        int il = (int)rd16(s + 10) & 0xfff;
        j_seti(o, "pcr_pid", rd16(s + 8) & 0x1fff);
        if (12 + il <= end) {
            j_set(o, "descriptors", psi_descriptors_json(s + 12, il));
            json *a = j_set(o, "streams", j_new(J_ARR));
            for (int i = 12 + il; i + 5 <= end;) {
                int dl = (int)rd16(s + i + 3) & 0xfff;
                if (i + 5 + dl > end) break;
                json *e = j_push(a, j_new(J_OBJ));
                j_seti(e, "pid", rd16(s + i + 1) & 0x1fff);
                j_seti(e, "type", s[i]);
                j_sets(e, "codec", es_describe(s[i], s + i + 5, dl).name);
                j_set(e, "descriptors", psi_descriptors_json(s + i + 5, dl));
                i += 5 + dl;
            }
        }
    } else if ((tid == 0x40 || tid == 0x41 || tid == 0x4A) && len >= 16) {
        int dl = (int)rd16(s + 8) & 0xfff;
        if (12 + dl <= end) {
            j_set(o, "descriptors", psi_descriptors_json(s + 10, dl));
            json *a = j_set(o, "transports", j_new(J_ARR));
            for (int i = 12 + dl; i + 6 <= end;) {
                int l = (int)rd16(s + i + 4) & 0xfff;
                if (i + 6 + l > end) break;
                json *e = j_push(a, j_new(J_OBJ));
                j_seti(e, "tsid", rd16(s + i));
                j_seti(e, "onid", rd16(s + i + 2));
                j_set(e, "descriptors", psi_descriptors_json(s + i + 6, l));
                i += 6 + l;
            }
        }
    } else if ((tid == 0x42 || tid == 0x46) && len >= 15) {
        j_seti(o, "onid", rd16(s + 8));
        json *a = j_set(o, "services", j_new(J_ARR));
        for (int i = 11; i + 5 <= end;) {
            int dl = (int)rd16(s + i + 3) & 0xfff;
            if (i + 5 + dl > end) break;
            json *e = j_push(a, j_new(J_OBJ));
            j_seti(e, "sid", rd16(s + i));
            j_seti(e, "running", s[i + 3] >> 5);
            j_setb(e, "free_ca", s[i + 3] >> 4 & 1);
            j_setb(e, "eit_schedule", s[i + 2] >> 1 & 1);
            j_setb(e, "eit_pf", s[i + 2] & 1);
            j_set(e, "descriptors", psi_descriptors_json(s + i + 5, dl));
            i += 5 + dl;
        }
    } else if (tid >= 0x4E && tid <= 0x6F && len >= 18) {
        j_seti(o, "tsid", rd16(s + 8));
        j_seti(o, "onid", rd16(s + 10));
        events_json(o, s, 14, len);
    } else if ((tid == 0x70 || tid == 0x73) && len >= 8) {
        time_format(si_time_parse(s + 3), t, sizeof t);
        j_sets(o, "utc", t);
        if (tid == 0x73 && len >= 14) j_set(o, "descriptors", psi_descriptors_json(s + 10, end - 10));
    } else {
        char *h = x_malloc((size_t)TSR_MIN(len, 512) * 2 + 1);
        hex_encode(s, (size_t)TSR_MIN(len, 512), h);
        j_sets(o, "data", h);
        free(h);
    }
    return o;
}
