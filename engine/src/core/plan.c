#include "core.h"
#include <stdlib.h>
#include <string.h>

/* From the configuration of an output and the tables of its inputs to what the
 * remultiplexer works with: PID maps, service list, regenerated tables. */

static uint64_t hs(const char *s, uint64_t h) { return hash64(s, strlen(s) + 1, h); }
static uint64_t hi(int64_t v, uint64_t h) { return hash64(&v, sizeof v, h); }
#define K_PMTPID 0x504D5400
#define PLAIN 0x0FFFFFFFFFFFFFFFULL   /* carousel keys from 0xE... on belong to output_epg */

/* The version of a table goes up when its content changes. */
static int version_of(output *o, uint64_t key, const uint8_t *body, size_t n)
{
    uint64_t h = hash64(body, n, 0);
    for (int i = 0; i < o->nver; i++) if (o->ver[i].key == key) {
        if (o->ver[i].hash != h) { o->ver[i].hash = h; o->ver[i].version = (o->ver[i].version + 1) & 31; }
        return o->ver[i].version;
    }
    o->ver = x_realloc(o->ver, (size_t)(o->nver + 1) * sizeof *o->ver);
    o->ver[o->nver++] = (verkeep){ key, h, (int)(wall_ms() / 1000 & 31) }; /* a new start should look like a change, too */
    return o->ver[o->nver - 1].version;
}

/* ----------------------------------------------------------------- PIDs */

typedef struct { output *o; uint8_t used[1024]; } pidmap;
static bool used(const pidmap *m, int p) { return m->used[p >> 3] >> (p & 7) & 1; }
static void use(pidmap *m, int p) { m->used[p >> 3] |= (uint8_t)(1 << (p & 7)); }

static pidkeep *keep_find(output *o, uint64_t key) { for (int i = 0; i < o->nkeep; i++) if (o->keep[i].key == key) return &o->keep[i]; return NULL; }

/* An output PID for an input PID. It stays the same as long as the output runs. When
 * a backup source with other PIDs takes over, a stream of the same kind takes the
 * place of the one that is gone, so receivers need not notice. */
static int pid_for(pidmap *m, uint64_t key, uint64_t sv, int want, int kind, int type, const char *lang)
{
    output *o = m->o;
    pidkeep *k = keep_find(o, key);
    if (k && k->used) return k->out;
    if (!k && kind) for (int i = 0; i < o->nkeep; i++) {
        pidkeep *c = &o->keep[i];
        if (!c->used && c->svc == sv && c->kind == kind && c->type == type && !strcmp(c->lang, lang) && !used(m, c->out)) { k = c; k->key = key; break; }
    }
    if (k && !used(m, k->out)) { k->used = true; use(m, k->out); return k->out; }
    int p = want;
    if (p < 0x20 || p >= PID_NULL || used(m, p)) {
        for (p = 0x100; p < PID_NULL && used(m, p); p++) {}
        if (p >= PID_NULL) return -1;
    }
    if (!k) {
        o->keep = x_realloc(o->keep, (size_t)(o->nkeep + 1) * sizeof *o->keep);
        k = &o->keep[o->nkeep++];
        memset(k, 0, sizeof *k);
        k->key = key;
    }
    k->svc = sv; k->kind = kind; k->type = type; k->out = p; k->used = true;
    x_strlcpy(k->lang, lang, sizeof k->lang);
    use(m, p);
    return p;
}

static void map_add(reader *r, int in, int out, int sv, int fl)
{
    if (out < 0) return;
    for (uint16_t e = r->head[in]; e; e = r->ent[e].next) if (r->ent[e].out == out) { r->ent[e].fl |= (uint8_t)fl; return; }
    if (r->nent == r->cent) { r->cent = r->cent ? r->cent * 2 : 32; r->ent = x_realloc(r->ent, (size_t)r->cent * sizeof *r->ent); }
    if (!r->nent) r->nent = 1; /* 0 means none */
    mapent *n = &r->ent[r->nent];
    memset(n, 0, sizeof *n);
    n->out = (uint16_t)out; n->svc = (int16_t)sv; n->fl = (uint8_t)fl;
    uint16_t *t = &r->head[in];
    while (*t) t = &r->ent[*t].next;
    *t = (uint16_t)r->nent++;
}
static int map_first(const reader *r, int in) { return r->head[in] ? r->ent[r->head[in]].out : -1; }

/* -------------------------------------------------------------- readers */

static int reader_for(output *o, reader **nr, int *n, const char *id)
{
    for (int i = 0; i < *n; i++) if (!strcmp((*nr)[i].in->cfg.id, id)) return i;
    input *in = engine_input(o->e, id);
    if (!in) return -1;
    *nr = x_realloc(*nr, (size_t)(*n + 1) * sizeof **nr);
    reader *r = &(*nr)[*n];
    memset(r, 0, sizeof *r);
    r->in = in;
    r->r = ring_ref(in->r);
    r->rd = at_load64(&r->r->wr);
    r->gen = at_load64(&in->gen);
    r->info = input_info(in);
    for (int i = 0; i < o->nrd; i++) if (o->rd[i].r == r->r) { /* goes on where the old plan stopped */
        r->rd = o->rd[i].rd; r->lost = o->rd[i].lost;
        /* an input without signal keeps its last tables, so that the services stay listed */
        if ((!r->info || !r->info->has_pat) && o->rd[i].info) { ts_info_unref(r->info); r->info = ts_info_ref(o->rd[i].info); }
    }
    return (*n)++;
}

static void readers_free(reader *r, int n)
{
    for (int i = 0; i < n; i++) { ring_unref(r[i].r); input_unref(r[i].in); ts_info_unref(r[i].info); free(r[i].ent); }
    free(r);
}
static void svcs_free(svc *s, int n) { for (int i = 0; i < n; i++) { ts_info_unref(s[i].info); scr_key_unref(s[i].even); scr_key_unref(s[i].odd); } free(s); }

void output_plan_free(output *o)
{
    readers_free(o->rd, o->nrd);
    svcs_free(o->sv, o->nsv);
    o->rd = NULL; o->nrd = 0; o->sv = NULL; o->nsv = 0;
}

/* --------------------------------------------------------------- tables */

static void put_section(carousel *c, uint64_t key, int pid, int64_t ms, int64_t now, const uint8_t *s, int n)
{
    if (n > 0) sec_packetize(&car_put(c, key, pid, 0, ms, now)->pk, pid, s, n);
}

static void put_ca(buf_t *b, int sys, int pid) { buf_u8(b, 9); buf_u8(b, 4); buf_be16(b, (unsigned)sys); buf_be16(b, 0xE000u | (unsigned)pid); }

/* Copies descriptors; CA descriptors are left out or get the new PID of their ECMs. */
static void copy_descs(buf_t *b, const uint8_t *d, int n, bool strip, const reader *r, bool drop_scr)
{
    DESC_EACH(p, d, n) {
        if (p[0] == 0x65 && (strip || drop_scr)) continue;
        if (p[0] == 0x09 && p[1] >= 4) {
            if (strip) continue;
            int in = (int)rd16(p + 4) & 0x1fff, out = in == PID_NULL ? in : map_first(r, in);
            if (out < 0) continue;
            size_t at = b->len;
            buf_put(b, p, (size_t)p[1] + 2);
            wr16(b->p + at + 4, (rd16(p + 4) & 0xE000) | (unsigned)out);
            continue;
        }
        buf_put(b, p, (size_t)p[1] + 2);
    }
}

static const stream_cfg *stream_of(const service_cfg *c, int pid) { for (int i = 0; i < c->nstreams; i++) if (c->streams[i].pid == pid) return &c->streams[i]; return NULL; }

static void build_pmt(output *o, int idx, int64_t now)
{
    svc *v = &o->sv[idx];
    const reader *r = &o->rd[v->rd];
    const prog_info *g = v->pg;
    buf_t b = { 0 };
    uint8_t s[SEC_MAX];
    buf_be16(&b, 0xE000u | (unsigned)(v->pcr_out >= 0 ? v->pcr_out : PID_NULL));
    buf_be16(&b, 0);
    copy_descs(&b, g->info, g->info_len, v->strip_ca, r, v->c->scr.mode != 0);
    int m = v->c->scr.mode;
    if (m == KM_BISS1) put_ca(&b, 0x2600, PID_NULL);
    if (m == KM_BISS2 || m == KM_BISS2E) put_ca(&b, 0x2602, PID_NULL);
    int sm = m == KM_CSA2 ? 0x02 : m == KM_CSA3 ? 0x03 : m == KM_CISSA || m == KM_BISS2 || m == KM_BISS2E ? 0x10 : m == KM_AES ? 0x80 : 0;
    if (sm) { buf_u8(&b, 0x65); buf_u8(&b, 1); buf_u8(&b, (unsigned)sm); }
    wr16(b.p + 2, 0xF000u | (unsigned)(b.len - 4));
    for (int j = 0; j < g->nes; j++) {
        const es_info *e = &g->es[j];
        const stream_cfg *c = stream_of(v->c, e->pid);
        if (c ? !c->enabled : !v->c->others) continue;
        for (int k = 0; k < (c && c->nout ? c->nout : 1); k++) {
            int out = c && c->nout ? c->out[k] : map_first(r, e->pid);
            if (out < 0) continue;
            size_t at = b.len;
            buf_u8(&b, (unsigned)e->type);
            buf_be16(&b, 0xE000u | (unsigned)out);
            buf_be16(&b, 0);
            copy_descs(&b, e->desc, e->desc_len, v->strip_ca, r, false);
            wr16(b.p + at + 3, 0xF000u | (unsigned)(b.len - at - 5));
        }
    }
    uint64_t key = hi(v->pmt_pid, hi(v->sid, 2)) & PLAIN;
    int n = b.len <= 1012 ? sec_build(s, 2, v->sid, version_of(o, key, b.p, b.len), 0, 0, b.p, (int)b.len, false) : -1;
    if (n < 0) snprintf(o->problem, sizeof o->problem, "service %d: the PMT is too long", v->sid);
    put_section(&o->car, key, v->pmt_pid, o->cfg.psi.pmt_ms, now, s, n);
    buf_free(&b);
}

/* Entries of a loop spread over as many sections as needed. */
typedef struct { buf_t b; int start[256]; int n; } split;
static void split_begin(split *s, size_t entry, size_t head, size_t max)
{
    if (!s->n || s->b.len + entry - (size_t)s->start[s->n - 1] + head > max) { if (s->n < 256) s->start[s->n++] = (int)s->b.len; }
}
static void split_put(output *o, split *s, uint64_t key, int pid, int tid, int ext, const uint8_t *head, int hn, int64_t ms, int64_t now, bool dvb, bool ts_loop)
{
    uint8_t sec[SEC_MAX], body[SEC_MAX];
    if (!s->n) s->start[s->n++] = 0;
    buf_t all = { 0 };
    buf_put(&all, head, (size_t)hn);
    buf_put(&all, s->b.p, s->b.len);
    int ver = version_of(o, key, all.p, all.len);
    buf_free(&all);
    for (int i = 0; i < s->n; i++) {
        int from = s->start[i], to = i + 1 < s->n ? s->start[i + 1] : (int)s->b.len, n = hn;
        memcpy(body, head, (size_t)hn);
        if (ts_loop) { wr16(body + n, 0xF000u | (unsigned)(to - from)); n += 2; }
        if (to > from) memcpy(body + n, s->b.p + from, (size_t)(to - from));
        n += to - from;
        put_section(&o->car, hi(i, key) & PLAIN, pid, ms, now + MS27(30) * i, sec, sec_build(sec, tid, ext, ver, i, s->n - 1, body, n, dvb));
    }
    buf_free(&s->b);
}

static void build_sdt(output *o, int64_t now)
{
    split sp;
    memset(&sp, 0, sizeof sp);
    for (int i = 0; i < o->nsv; i++) {
        svc *v = &o->sv[i];
        const prog_info *g = v->pg;
        buf_t d = { 0 };
        const char *name = v->c->name[0] ? v->c->name : NULL, *prov = v->c->provider[0] ? v->c->provider : NULL;
        const uint8_t *old = desc_find(g->sdt_desc, g->sdt_desc_len, 0x48, NULL);
        if (old && !name && !prov && !v->c->type) buf_put(&d, old, (size_t)old[1] + 2); /* unchanged, in its own character set */
        else {
            char dn[40];
            uint8_t t[256];
            snprintf(dn, sizeof dn, "Service %d", v->sid);
            if (!name) name = g->name && g->name[0] ? g->name : dn;
            if (!prov) prov = g->provider ? g->provider : "";
            int type = v->c->type ? v->c->type : g->stype, video = 0;
            if (!type) { for (int j = 0; j < g->nes; j++) if (g->es[j].d.kind == ES_VIDEO) video = g->es[j].d.codec == CODEC_HEVC ? 0x1F : g->es[j].d.codec == CODEC_H264 ? 0x19 : 0x01; type = video ? video : 0x02; }
            int pn = dvb_put_text(t + 2, 100, prov), nn;
            t[0] = (uint8_t)type; t[1] = (uint8_t)pn;
            nn = dvb_put_text(t + 3 + pn, 120, name);
            t[2 + pn] = (uint8_t)nn;
            buf_u8(&d, 0x48); buf_u8(&d, (unsigned)(3 + pn + nn)); buf_put(&d, t, (size_t)(3 + pn + nn));
        }
        DESC_EACH(p, g->sdt_desc, g->sdt_desc_len) if (p[0] != 0x48 && !(p[0] == 0x53 && v->strip_ca)) buf_put(&d, p, (size_t)p[1] + 2);
        int ef = o->cfg.psi.eit == TB_PASS ? g->eit_flags : o->cfg.psi.eit == TB_REGEN && v->c->epg != EPG_OFF ? (o->cfg.psi.eit_days ? 3 : 1) : 0;
        bool ca = v->c->scr.mode || (!v->strip_ca && g->free_ca);
        split_begin(&sp, d.len + 5, 3, 1012);
        buf_be16(&sp.b, (unsigned)v->sid);
        buf_u8(&sp.b, 0xFC | (unsigned)ef);
        buf_be16(&sp.b, (4u << 13) | (ca ? 0x1000u : 0) | (unsigned)d.len);
        buf_put(&sp.b, d.p, d.len);
        buf_free(&d);
    }
    uint8_t h[3];
    wr16(h, (unsigned)o->cfg.onid);
    h[2] = 0xFF;
    split_put(o, &sp, 0x42, PID_SDT, 0x42, o->cfg.tsid, h, 3, o->cfg.psi.sdt_ms, now, true, false);
}

static void build_nit(output *o, int64_t now)
{
    uint8_t t[1024], h[300];
    int n;
    buf_t d = { 0 };
    n = hex_decode(o->cfg.nit_descriptors, t, sizeof t);
    if (n > 0) buf_put(&d, t, (size_t)n);
    if (o->nsv && !desc_find(d.p, (int)d.len, 0x41, NULL)) {
        for (int i = 0; i < o->nsv; i += 80) {
            int k = TSR_MIN(80, o->nsv - i);
            buf_u8(&d, 0x41); buf_u8(&d, (unsigned)k * 3);
            for (int j = i; j < i + k; j++) {
                const svc *v = &o->sv[j];
                int ty = v->c->type ? v->c->type : v->pg->stype ? v->pg->stype : 1;
                buf_be16(&d, (unsigned)v->sid);
                buf_u8(&d, (unsigned)ty);
            }
        }
    }
    int lcn = 0;
    for (int i = 0; i < o->nsv; i++) lcn += o->sv[i].c->lcn > 0;
    if (lcn) {
        buf_u8(&d, 0x5F); buf_u8(&d, 4); buf_be32(&d, 0x28); /* EACEM: gives the next descriptor its meaning */
        int left = lcn;
        for (int i = 0; i < o->nsv && left; ) {
            int k = TSR_MIN(left, 60);
            left -= k;
            buf_u8(&d, 0x83); buf_u8(&d, (unsigned)k * 4);
            for (; i < o->nsv && k; i++) if (o->sv[i].c->lcn > 0) { buf_be16(&d, (unsigned)o->sv[i].sid); buf_be16(&d, 0xFC00u | (unsigned)o->sv[i].c->lcn); k--; }
        }
    }
    int nl = dvb_put_text(h + 4, 250, o->cfg.network[0] ? o->cfg.network : "Network");
    wr16(h, 0xF000u | (unsigned)(nl + 2));
    h[2] = 0x40; h[3] = (uint8_t)nl;
    split sp;
    memset(&sp, 0, sizeof sp);
    split_begin(&sp, d.len + 6, (size_t)nl + 6, 1012);
    buf_be16(&sp.b, (unsigned)o->cfg.tsid);
    buf_be16(&sp.b, (unsigned)o->cfg.onid);
    buf_be16(&sp.b, 0xF000u | (unsigned)d.len);
    buf_put(&sp.b, d.p, d.len);
    if (d.len > 900) snprintf(o->problem, sizeof o->problem, "the NIT is too long");
    split_put(o, &sp, 0x40, PID_NIT, 0x40, o->cfg.nid, h, 4 + nl, o->cfg.psi.nit_ms, now, true, true);
    buf_free(&d);
}

/* Sections given by people, one after another in a run of bytes. */
static int put_raw(output *o, uint64_t key, int pid, int64_t ms, int64_t now, uint8_t *d, int n)
{
    int count = 0;
    for (int at = 0; at + 3 <= n && d[at] != 0xFF; count++) {
        int l = sec_len(d + at);
        if (l > SEC_MAX || at + l > n) return -1;
        if (sec_has_crc(d + at) && l >= 12 && !sec_crc_ok(d + at, l)) wr32(d + at + l - 4, crc32_mpeg(d + at, (size_t)l - 4));
        put_section(&o->car, hi(count, key) & PLAIN, pid, ms, now, d + at, l);
        at += l;
    }
    return count;
}

/* ----------------------------------------------------- the whole thing */

static const char *default_si(const output *o)
{
    if (o->cfg.psi.si_input[0]) return o->cfg.psi.si_input;
    for (int i = 0; i < o->cfg.nsvc; i++) if (o->cfg.svc[i].enabled) return o->cfg.svc[i].input;
    return o->cfg.input;
}

static void add_static(output *o, int64_t now) /* injected tables, captured BAT */
{
    for (int i = 0; i < o->cfg.ninj; i++) {
        inject_cfg *c = &o->cfg.inj[i];
        if (!c->enabled) continue;
        uint8_t *d;
        size_t n = 0;
        if (c->file[0]) d = f_read_all(c->file, &n, 1 << 20);
        else { d = x_malloc(strlen(c->data) / 2 + 8); int k = hex_decode(c->data, d, (int)strlen(c->data) / 2 + 8); n = k > 0 ? (size_t)k : 0; }
        if (!d || put_raw(o, hi(i, 0x1001), c->pid, c->interval_ms, now, d, (int)n) <= 0) snprintf(o->problem, sizeof o->problem, "injected table %d (%s) has no complete section", i + 1, c->name);
        free(d);
    }
}

void output_plan(output *o, int64_t now)
{
    engine *e = o->e;
    pidmap m;
    reader *nr = NULL;
    int n = 0;
    memset(&m, 0, sizeof m);
    m.o = o;
    o->problem[0] = 0;
    for (int i = 0; i < 0x20; i++) use(&m, i);
    use(&m, PID_NULL);
    svc *old = o->sv;
    int nold = o->nsv;
    o->sv = NULL;
    o->nsv = 0;

    if (o->cfg.mode == MODE_PASS) {
        if (reader_for(o, &nr, &n, o->cfg.input) < 0) snprintf(o->problem, sizeof o->problem, "there is no input \"%s\"", o->cfg.input);
        memset(o->drop, 0, sizeof o->drop);
        for (int i = 0; i < o->cfg.ndrop; i++) o->drop[o->cfg.drop[i] >> 3] |= (uint8_t)(1 << (o->cfg.drop[i] & 7));
        readers_free(o->rd, o->nrd);
        o->rd = nr; o->nrd = n;
        svcs_free(old, nold);
        car_mark(&o->car);
        add_static(o, now);
        car_sweep(&o->car);
        return;
    }

    /* PIDs that the user has given are taken first */
    for (int i = 0; i < o->cfg.nsvc; i++) {
        service_cfg *c = &o->cfg.svc[i];
        if (!c->enabled) continue;
        if (c->pmt_pid) use(&m, c->pmt_pid);
        for (int j = 0; j < c->nstreams; j++) for (int k = 0; k < c->streams[j].nout; k++) use(&m, c->streams[j].out[k]);
    }
    for (int i = 0; i < o->cfg.npids; i++) for (int k = 0; k < o->cfg.pids[i].nout; k++) use(&m, o->cfg.pids[i].out[k]);
    for (int i = 0; i < o->cfg.ninj; i++) use(&m, o->cfg.inj[i].pid);

    /* services */
    svc *sv = x_calloc((size_t)o->cfg.nsvc + 1, sizeof *sv);
    int ns = 0;
    for (int i = 0; i < o->cfg.nsvc; i++) {
        service_cfg *c = &o->cfg.svc[i];
        if (!c->enabled) continue;
        int r = reader_for(o, &nr, &n, c->input);
        if (r < 0) { snprintf(o->problem, sizeof o->problem, "service %d: there is no input \"%s\"", i + 1, c->input); continue; }
        ts_info *inf = nr[r].info;
        const prog_info *g = ts_info_prog(inf, c->program);
        if (!g && inf && inf->nprogs == 1) g = &inf->progs[0]; /* a backup with another number */
        svc *v = &sv[ns];
        if (!g || !g->has_pmt) {
            /* the service was there before: it stays in the tables */
            for (int k = 0; k < nold && !v->pg; k++) if (old[k].c == c) { v->info = ts_info_ref(old[k].info); v->pg = old[k].pg; }
            if (!v->pg) { snprintf(o->problem, sizeof o->problem, "service %d: programme %d not found on input %s", i + 1, c->program, c->input); continue; }
        } else { v->info = ts_info_ref(inf); v->pg = g; }
        v->c = c; v->rd = r; v->pcr_out = -1;
        if (c->scr.mode) {
            char err[200] = "";
            v->even = key_from_cfg(e, c->scr.mode, c->scr.even, c->scr.id, c->scr.iv, c->scr.residue, err, sizeof err);
            if (v->even && c->scr.odd[0]) v->odd = key_from_cfg(e, c->scr.mode, c->scr.odd, c->scr.id, c->scr.iv, c->scr.residue, err, sizeof err);
            if (!v->even || err[0]) {
                /* a service that is to be scrambled never goes out in the clear */
                snprintf(o->problem, sizeof o->problem, "service %d is held back, scrambling: %s", i + 1, err);
                ts_info_unref(v->info); scr_key_unref(v->even); scr_key_unref(v->odd);
                memset(v, 0, sizeof *v);
                continue;
            }
        }
        bool descr = false;
        for (int k = 0; k < nr[r].in->cfg.ndes; k++) { descr_cfg *d = &nr[r].in->cfg.des[k]; if (d->mode && (!d->program || d->program == v->pg->sid)) descr = true; }
        v->strip_ca = c->ca == CA_STRIP || (c->ca == CA_AUTO && (descr || c->scr.mode));
        for (int k = 0; k < nold; k++) if (old[k].c == c) { v->pcr_t = old[k].pcr_t; v->sid = old[k].sid; }
        ns++;
    }
    /* service numbers: those given, then those of the inputs where they are free; a
     * number stays when a backup with another programme number takes over */
    for (int i = 0; i < ns; i++) {
        int sid = sv[i].c->sid ? sv[i].c->sid : sv[i].sid ? sv[i].sid : sv[i].c->program ? sv[i].c->program : sv[i].pg->sid;
        for (int k = 0; k < ns; k++) {
            bool clash = k < i ? sv[k].sid == sid : k > i && !sv[i].c->sid && sv[k].c->sid == sid;
            if (clash) { sid = sid % 65535 + 1; k = -1; }
        }
        sv[i].sid = sid;
    }

    /* raw PIDs */
    for (int i = 0; i < o->cfg.npids; i++) {
        pidmap_cfg *c = &o->cfg.pids[i];
        int r = reader_for(o, &nr, &n, c->input);
        if (r < 0) { snprintf(o->problem, sizeof o->problem, "PID %d: there is no input \"%s\"", c->pid, c->input); continue; }
        for (int k = 0; k < c->nout; k++) map_add(&nr[r], c->pid, c->out[k], -1, 0);
    }

    /* streams: first the ones that keep their PID, then the new ones */
    for (int i = 0; i < o->nkeep; i++) o->keep[i].used = false;
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < ns; i++) {
        svc *v = &sv[i];
        reader *r = &nr[v->rd];
        const prog_info *g = v->pg;
        uint64_t ih = hs(v->c->input, 7), sh = hi(v->c->program, hi(v->c->sid, hs(v->c->name, ih)));
#define PASS(key) ((keep_find(o, key) != NULL) == (pass == 0))
        uint64_t pk = hi(K_PMTPID, sh);
        if (v->c->pmt_pid) v->pmt_pid = v->c->pmt_pid;
        else if (PASS(pk) && !v->pmt_pid) v->pmt_pid = pid_for(&m, pk, sh, g->pmt_pid, 0, 0, "");
        for (int j = 0; j < g->nes; j++) {
            const es_info *s = &g->es[j];
            const stream_cfg *c = stream_of(v->c, s->pid);
            if (c ? !c->enabled : !v->c->others) continue;
            int fl = 0;
            if (v->even) {
                int w = v->c->scr.what;
                if (w == WHAT_ALL || (s->d.kind == ES_VIDEO && w != WHAT_AUDIO) || (s->d.kind == ES_AUDIO && w != WHAT_VIDEO)) fl = MF_SCRAMBLE;
            }
            if (s->pid == g->pcr_pid) fl |= MF_PCR;
            uint64_t key = hi(s->pid, ih);
            if (c && c->nout) { if (!pass) for (int k = 0; k < c->nout; k++) map_add(r, s->pid, c->out[k], i, fl); }
            else if (PASS(key) || pass) map_add(r, s->pid, pid_for(&m, key, sh, s->pid, 1 + s->d.kind, s->type, s->d.lang), i, fl);
            if (!v->strip_ca) DESC_EACH(p, s->desc, s->desc_len) if (p[0] == 9 && p[1] >= 4) {
                int q = (int)rd16(p + 4) & 0x1fff;
                if (q != PID_NULL && q >= 0x20 && pass) map_add(r, q, pid_for(&m, hi(q, ih), sh, q, 0, 0, ""), -1, 0);
            }
        }
        if (pass && !v->strip_ca) DESC_EACH(p, g->info, g->info_len) if (p[0] == 9 && p[1] >= 4) {
            int q = (int)rd16(p + 4) & 0x1fff;
            if (q != PID_NULL && q >= 0x20) map_add(r, q, pid_for(&m, hi(q, ih), sh, q, 0, 0, ""), -1, 0);
        }
        if (pass && g->pcr_pid != PID_NULL) {
            if (!r->head[g->pcr_pid]) map_add(r, g->pcr_pid, pid_for(&m, hi(g->pcr_pid, ih), sh, g->pcr_pid, 0, 0, ""), i, MF_PCR | MF_PCR_ONLY);
            v->pcr_out = map_first(r, g->pcr_pid);
        }
    }
    /* tables that pass through as they are */
    const psi_cfg *ps = &o->cfg.psi;
    bool pass_any = ps->sdt == TB_PASS || ps->nit == TB_PASS || ps->eit == TB_PASS || ps->tdt == TB_PASS || ps->bat == TB_PASS;
    int si = pass_any && *default_si(o) ? reader_for(o, &nr, &n, default_si(o)) : -1;
    if (pass_any && si < 0) snprintf(o->problem, sizeof o->problem, "no input to take the passing tables from");
    if (si >= 0) {
        if (ps->sdt == TB_PASS) map_add(&nr[si], PID_SDT, PID_SDT, -1, 0);
        if (ps->nit == TB_PASS) map_add(&nr[si], PID_NIT, PID_NIT, -1, 0);
        if (ps->eit == TB_PASS) map_add(&nr[si], PID_EIT, PID_EIT, -1, 0);
        if (ps->tdt == TB_PASS) map_add(&nr[si], PID_TDT, PID_TDT, -1, 0);
    }
    /* EMMs of the inputs whose conditional access passes through */
    buf_t cat = { 0 };
    bool want_cat = false;
    for (int i = 0; i < ns; i++) {
        svc *v = &sv[i];
        if (v->even) want_cat = true;
        if (v->strip_ca || !v->info->cat_len) continue;
        bool dup = false;
        for (int k = 0; k < i; k++) if (sv[k].rd == v->rd && !sv[k].strip_ca) dup = true;
        if (dup) continue;
        want_cat = true;
        uint64_t ih = hs(v->c->input, 7);
        DESC_EACH(p, v->info->cat, v->info->cat_len) if (p[0] == 9 && p[1] >= 4) {
            int q = (int)rd16(p + 4) & 0x1fff;
            if (q != PID_NULL && q >= 0x20) map_add(&nr[v->rd], q, pid_for(&m, hi(q, ih), ih, q, 0, 0, ""), -1, 0);
        }
        copy_descs(&cat, v->info->cat, v->info->cat_len, false, &nr[v->rd], false);
    }

    /* from here on the new plan is in force */
    readers_free(o->rd, o->nrd);
    o->rd = nr; o->nrd = n;
    o->sv = sv; o->nsv = ns;
    svcs_free(old, nold);

    car_mark(&o->car);
    uint8_t s[SEC_MAX];
    buf_t b = { 0 };
    if (ps->nit != TB_OFF) { buf_be16(&b, 0); buf_be16(&b, 0xE000 | PID_NIT); }
    for (int i = 0; i < ns; i++) { buf_be16(&b, (unsigned)sv[i].sid); buf_be16(&b, 0xE000u | (unsigned)sv[i].pmt_pid); }
    put_section(&o->car, 1, PID_PAT, ps->pat_ms, now, s, sec_build(s, 0, o->cfg.tsid, version_of(o, 1, b.p, b.len), 0, 0, b.p, (int)TSR_MIN(b.len, 1012), false));
    for (int i = 0; i < ns; i++) build_pmt(o, i, now);
    if (want_cat) put_section(&o->car, 3, PID_CAT, 500, now, s, sec_build(s, 1, 0xFFFF, version_of(o, 3, cat.p, cat.len), 0, 0, cat.p, (int)TSR_MIN(cat.len, 1012), false));
    buf_free(&b);
    buf_free(&cat);
    if (ps->sdt == TB_REGEN) build_sdt(o, now);
    if (ps->nit == TB_REGEN) build_nit(o, now);
    if (ps->tdt == TB_REGEN) {
        item *t = car_put(&o->car, 0x70, PID_TDT, 0, ps->tdt_ms, now);
        t->live = 1;
        ts_null(buf_reserve(&t->pk, TS_SIZE)); t->pk.len = TS_SIZE;
        if (ps->tot_country[0]) { t = car_put(&o->car, 0x73, PID_TDT, 0, ps->tdt_ms, now + MS27(30)); t->live = 2; ts_null(buf_reserve(&t->pk, TS_SIZE)); t->pk.len = TS_SIZE; }
    }
    if (ps->bat != TB_OFF && ps->sdt != TB_PASS && si >= 0) {
        source *a = &nr[si].in->src[at_load(&nr[si].in->active)];
        buf_t raw = { 0 };
        mtx_lock(&a->m);
        if (a->pr) probe_raw_sections(a->pr, PID_SDT, 0x4A, &raw);
        mtx_unlock(&a->m);
        if (raw.len) put_raw(o, 0x4A00, PID_SDT, 5000, now, raw.p, (int)raw.len);
        buf_free(&raw);
    }
    add_static(o, now);
    /* entries that output_epg looks after are kept */
    for (int i = 0; i < o->car.n; i++) if (o->car.it[i].mark && (o->car.it[i].key >> 60) == 0xE) o->car.it[i].mark = false;
    car_sweep(&o->car);
    for (int i = 0; i < ns; i++) {
        svc *v = &o->sv[i];
        if (v->c->epg == EPG_CHANNEL) epg_key_channel(v->epg_key, sizeof v->epg_key, v->c->channel);
        else if (v->c->epg == EPG_INPUT) epg_key_input(v->epg_key, sizeof v->epg_key, v->c->input, v->pg->sid);
        v->epg_gen = -1;
    }
    o->eit_t = 0;
}

/* ------------------------------------------------------------------ EIT */

#define EKEY(sid, kind, n) (0xE000000000000000ULL | (uint64_t)(sid) << 24 | (uint64_t)(kind) << 16 | (uint64_t)(n))

static int put_event(uint8_t *b, int at, int max, const epg_event *e, int run, bool ca)
{
    if (at + 12 + e->dlen > max) return -1;
    wr16(b + at, (unsigned)e->id);
    if (e->start > 0) si_time_put(b + at + 2, e->start); else memset(b + at + 2, 0xff, 5);
    b[at + 7] = (uint8_t)bcd_enc(e->dur / 3600); b[at + 8] = (uint8_t)bcd_enc(e->dur / 60 % 60); b[at + 9] = (uint8_t)bcd_enc(e->dur % 60);
    wr16(b + at + 10, (unsigned)run << 13 | (ca || e->free_ca ? 0x1000u : 0) | (unsigned)e->dlen);
    memcpy(b + at + 12, e->desc, (size_t)e->dlen);
    return at + 12 + e->dlen;
}

static void put_eit(output *o, svc *v, int tid, int num, int last, int seg_last, int last_tid, const uint8_t *ev, int n, int ver, int64_t ms, int64_t due)
{
    uint8_t body[SEC_MAX], s[SEC_MAX];
    wr16(body, (unsigned)o->cfg.tsid);
    wr16(body + 2, (unsigned)o->cfg.onid);
    body[4] = (uint8_t)seg_last; body[5] = (uint8_t)last_tid;
    if (n) memcpy(body + 6, ev, (size_t)n);
    n = sec_build(s, tid, v->sid, ver, num, last, body, 6 + n, true);
    if (n > 0) sec_packetize(&car_put(&o->car, EKEY(v->sid, tid, num), PID_EIT, 1, ms, due)->pk, PID_EIT, s, n);
}

static void eit_service(output *o, svc *v, int idx, int64_t now, bool sched)
{
    int64_t w = wall_ms() / 1000, day = w / 86400;
    epg_list l;
    epg_copy(o->e->g, v->epg_key, sched ? day * 86400 : w - 1, sched ? (day + o->cfg.psi.eit_days + 1) * 86400 : w + 86400, &l);
    bool ca = v->c->scr.mode != 0;
    /* present and following */
    const epg_event *pf[2] = { NULL, NULL };
    if (l.has_pf) { for (int i = 0; i < 2; i++) if (l.pf[i].desc) pf[i] = &l.pf[i]; }
    else for (int i = 0; i < l.n; i++) {
        if (l.e[i].start <= w && l.e[i].start + l.e[i].dur > w) pf[0] = &l.e[i];
        else if (l.e[i].start > w) { pf[1] = &l.e[i]; break; }
    }
    uint8_t ev[2][SEC_MAX];
    int n[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) if (pf[i]) { n[i] = put_event(ev[i], 0, 4070, pf[i], l.has_pf && pf[i]->running ? pf[i]->running : i ? 1 : 4, ca); if (n[i] < 0) n[i] = 0; }
    uint64_t h = hash64(ev[1], (size_t)n[1], hash64(ev[0], (size_t)n[0], 0));
    int ver = version_of(o, EKEY(v->sid, 0x4E, 0), (uint8_t *)&h, sizeof h);
    for (int i = 0; i < 2; i++) put_eit(o, v, 0x4E, i, 1, 1, 0x4E, ev[i], n[i], ver, o->cfg.psi.eit_pf_ms, now + MS27(o->cfg.psi.eit_pf_ms) * (2 * idx + i) / (2 * o->nsv));

    /* The schedule: 3 hours a segment, 8 sections a segment, 32 segments a table (TS 101 211). */
    if (sched && o->cfg.psi.eit_days > 0) {
        int64_t t0 = day * 86400;
        int days = o->cfg.psi.eit_days, lastseg = -1;
        for (int i = 0; i < l.n; i++) { int64_t s = (l.e[i].start - t0) / 10800; if (l.e[i].start >= t0 && s < days * 8 && s < 512) lastseg = (int)s; }
        for (int i = 0; i < o->car.n; i++) { /* the old schedule of the service goes */
            item *t = &o->car.it[i];
            int kind = (int)(t->key >> 16 & 0xff);
            if ((t->key >> 60) == 0xE && (int)(t->key >> 24 & 0xffff) == v->sid && kind >= 0x50 && kind <= 0x5F) t->mark = true;
        }
        int nseg = lastseg + 1, last_tid = 0x50 + (nseg ? (nseg - 1) / 32 : 0), total = 0;
        typedef struct { uint8_t b[4080]; int n; } secbuf;
        secbuf *sb = x_malloc(sizeof *sb * 8);
        for (int tb = 0; tb * 32 < nseg; tb++) {
            int segs = TSR_MIN(32, nseg - tb * 32), cnt[32], at = 0;
            buf_t all = { 0 };
            struct { int num, seg, off, n; } sx[256];
            int nx = 0;
            for (int sg = 0; sg < segs; sg++) {
                int64_t from = t0 + (int64_t)(tb * 32 + sg) * 10800;
                int k = 0;
                sb[0].n = 0;
                for (int i = 0; i < l.n; i++) {
                    if (l.e[i].start < from || l.e[i].start >= from + 10800) continue;
                    int r = put_event(sb[k].b, sb[k].n, sizeof sb[k].b, &l.e[i], 0, ca);
                    if (r < 0 && sb[k].n && k < 7) { sb[++k].n = 0; r = put_event(sb[k].b, 0, sizeof sb[k].b, &l.e[i], 0, ca); }
                    if (r > 0) sb[k].n = r;
                }
                cnt[sg] = k + 1;
                for (int i = 0; i <= k; i++) { sx[nx].num = sg * 8 + i; sx[nx].seg = sg; sx[nx].off = (int)all.len; sx[nx++].n = sb[i].n; buf_put(&all, sb[i].b, (size_t)sb[i].n); }
                at = sg;
            }
            uint64_t base = (uint64_t)day;
            buf_put(&all, &base, 8);
            int sv = version_of(o, EKEY(v->sid, 0x50 + tb, 0), all.p, all.len), last = at * 8 + cnt[at] - 1;
            for (int i = 0; i < nx; i++, total++)
                put_eit(o, v, 0x50 + tb, sx[i].num, last, sx[i].seg * 8 + cnt[sx[i].seg] - 1, last_tid, all.p + sx[i].off, sx[i].n, sv, o->cfg.psi.eit_sched_ms,
                        now + MS27(o->cfg.psi.eit_sched_ms) * ((total * 7919 + idx * 331) % 1000) / 1000); /* spread over the cycle */
            buf_free(&all);
        }
        free(sb);
        v->epg_gen = l.gen;
        v->epg_day = (int)day;
    }
    epg_list_free(&l);
}

/* --------------------------------------------------------------- spooling
 * Every file in the directory of an output is a table that is sent again and
 * again. Its name begins with the PID and the interval: 0x0fa0_500_name.bin */

typedef struct { output *o; const char *dir; int64_t now; } spool;

static void collect(void *ctx, int pid, const uint8_t *s, int len) { (void)pid; buf_put(ctx, s, (size_t)len); }

static void spool_file(void *ctx, const char *name, int64_t size, int64_t mtime)
{
    spool *x = ctx;
    char *e;
    long pid = strtol(name, &e, 0), ms = 1000;
    if (e == name || pid < 0 || pid > 8190 || size < 3 || size > 1 << 20 || name[0] == '.') return;
    if (*e == '_') { long v = strtol(e + 1, &e, 10); if (v >= 20 && v <= 3600000) ms = v; }
    (void)mtime;
    char *p = x_sprintf("%s/%s", x->dir, name);
    size_t n = 0;
    uint8_t *d = f_read_all(p, &n, 2 << 20);
    free(p);
    if (!d) return;
    uint64_t key = 0xE100000000000000ULL | (hs(name, 0) & 0x00FFFFFFFFFF0000ULL);
    if (n >= 188 && d[0] == 0x47 && n % 188 == 0) {
        buf_t b = { 0 };
        sect_asm *a = x_malloc(sizeof *a);
        sect_reset(a);
        for (size_t i = 0; i < n; i += 188) sect_push(a, d + i, collect, &b);
        free(a); free(d);
        d = b.p; n = b.len;
    }
    /* put_raw numbers the sections by hashing: here the key has to keep its mark */
    int count = 0;
    for (size_t at = 0; at + 3 <= n && d[at] != 0xFF && count < 4096; count++) {
        int l = sec_len(d + at);
        if (l > SEC_MAX || at + (size_t)l > n) break;
        if (sec_has_crc(d + at) && l >= 12 && !sec_crc_ok(d + at, l)) wr32(d + at + l - 4, crc32_mpeg(d + at, (size_t)l - 4));
        put_section(&x->o->car, key | (uint64_t)count, (int)pid, ms, x->now, d + at, l);
        at += (size_t)l;
    }
    free(d);
}

static void stamp_file(void *ctx, const char *name, int64_t size, int64_t mtime) { uint64_t *h = ctx; *h ^= hi(mtime, hi(size, hs(name, 0))); }

void output_epg(output *o, int64_t now)
{
    if (now < o->eit_t) return;
    o->eit_t = now + CLK27;
    bool ch = false;
    if (o->cfg.mode == MODE_REMUX) {
        int64_t day = wall_ms() / 86400000;
        for (int i = 0; i < o->nsv; i++) {
            svc *v = &o->sv[i];
            if (o->cfg.psi.eit != TB_REGEN || v->c->epg == EPG_OFF) continue;
            int64_t g = epg_gen(o->e->g, v->epg_key);
            bool sched = v->epg_gen < 0 || v->epg_day != (int)day || (g != v->epg_gen && now - v->epg_t > 5 * CLK27);
            eit_service(o, v, i, now, sched);
            if (sched) v->epg_t = now;
            ch = true;
        }
        /* services that are gone */
        for (int i = 0; i < o->car.n; i++) {
            item *t = &o->car.it[i];
            if ((t->key >> 56) != 0xE0) continue;
            bool live = false;
            for (int k = 0; k < o->nsv; k++) if (o->sv[k].sid == (int)(t->key >> 24 & 0xffff) && o->cfg.psi.eit == TB_REGEN && o->sv[k].c->epg != EPG_OFF) live = true;
            if (!live) { t->mark = true; ch = true; }
        }
    }
    if (o->cfg.spool_dir[0] && now >= o->si_t) {
        o->si_t = now + 2 * CLK27;
        uint64_t h = 1;
        f_list(o->cfg.spool_dir, stamp_file, &h);
        if (h != o->spool_hash) {
            o->spool_hash = h;
            for (int i = 0; i < o->car.n; i++) if ((o->car.it[i].key >> 56) == 0xE1) o->car.it[i].mark = true;
            spool x = { o, o->cfg.spool_dir, now };
            f_list(o->cfg.spool_dir, spool_file, &x);
            ch = true;
        }
    }
    if (ch) car_sweep(&o->car);
}
