#include "core.h"
#include "../../include/tsremux/tsremux.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <psapi.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

/* The interface for control. Requests arrive over HTTP or from the desktop program. */

/* --------------------------------------------------------------- secrets
 * Keys never leave the engine through a request. A handle stands for them; when it
 * comes back in a changed configuration, the key is put in its place again. */

#define HANDLE "********:"
static bool secret_field(const char *k) { return !strcmp(k, "even_key") || !strcmp(k, "odd_key") || !strcmp(k, "injected_id"); }

static void handle_of(engine *e, const char *v, char out[32])
{
    uint8_t h[32];
    buf_t b = { 0 };
    buf_put(&b, e->salt, 16);
    buf_puts(&b, v);
    sha256(b.p, b.len, h);
    buf_free(&b);
    strcpy(out, HANDLE);
    hex_encode(h, 6, out + strlen(HANDLE));
}

static char *hide_login(const char *url) /* scheme://user:password@host */
{
    const char *p = strstr(url, "://"), *end, *at = NULL, *c;
    if (!p) return x_strdup(url);
    p += 3;
    end = p + strcspn(p, "/?#");
    for (const char *q = p; q < end; q++) if (*q == '@') at = q;
    if (!at || !(c = memchr(p, ':', (size_t)(at - p)))) return x_strdup(url);
    return x_sprintf("%.*s:****%s", (int)(c - url), url, at);
}

static void mask(engine *e, json *j, bool viewer)
{
    J_EACH(k, j) {
        if (k->type == J_STR && k->key && k->str[0]) {
            if (secret_field(k->key)) { char h[32]; handle_of(e, k->str, h); free(k->str); k->str = x_strdup(viewer ? "********" : h); }
            else if (viewer && !strcmp(k->key, "url")) { char *n = hide_login(k->str); free(k->str); k->str = n; }
            else if (viewer && !strcmp(k->key, "headers")) { free(k->str); k->str = x_strdup("****"); }
        } else if (k->child) mask(e, k, viewer);
    }
}

static const char *find_secret(engine *e, const json *old, const char *handle)
{
    J_EACH(k, old) {
        if (k->type == J_STR && k->key && k->str[0] && secret_field(k->key)) { char h[32]; handle_of(e, k->str, h); if (!strcmp(h, handle)) return k->str; }
        const char *r = k->child ? find_secret(e, k, handle) : NULL;
        if (r) return r;
    }
    return NULL;
}
static bool unmask(engine *e, json *j, const json *all)
{
    J_EACH(k, j) {
        if (k->type == J_STR && k->key && secret_field(k->key) && str_starts(k->str, HANDLE)) {
            const char *s = find_secret(e, all, k->str);
            if (!s) return false;
            char *n = x_strdup(s);
            free(k->str);
            k->str = n;
        } else if (k->child && !unmask(e, k, all)) return false;
    }
    return true;
}

/* ----------------------------------------------------------- the machine */

static void machine(json *o)
{
    static mutex_t m;
    static volatile int ready;
    static int64_t t0, c0;
    static double cpu;
    if (at_load(&ready) == 0) { mtx_init(&m); at_store(&ready, 1); }
    int64_t now = now_ms(), used = 0, mem = 0;
#ifdef _WIN32
    /* Process times count in ticks of 15 ms and miss threads that work for less; cycles do not. */
    ULONG64 cyc = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &cyc);
    used = (int64_t)cyc;
    now = (int64_t)__rdtsc();
    PROCESS_MEMORY_COUNTERS pm;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm)) mem = (int64_t)pm.WorkingSetSize;
#else
    struct rusage r;
    if (!getrusage(RUSAGE_SELF, &r)) used = (int64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000 + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1000;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { long long a, b; if (fscanf(f, "%lld %lld", &a, &b) == 2) mem = b * sysconf(_SC_PAGESIZE); fclose(f); }
#endif
    mtx_lock(&m);
    static int64_t last;
    if (now_ms() - last > 900) { last = now_ms(); if (t0) cpu = (double)(used - c0) * 100 / (double)(now - t0); t0 = now; c0 = used; }
    j_setn(o, "cpu_percent", round(cpu * 10) / 10);
    mtx_unlock(&m);
    j_seti(o, "cpus", plat_cpu_count());
    j_seti(o, "memory", mem);
}

/* -------------------------------------------------------------- requests */

typedef struct { engine *e; const char *role, *method, *path, *body; size_t n; url_t q; int status; char *raw; size_t rawlen; char *ctype; } call;

static json *fail(call *c, int status, const char *text) { json *o = j_new(J_OBJ); c->status = status; j_sets(o, "error", text); return o; }
static bool is(const call *c, const char *m) { return !strcmp(c->method, m); }
static bool arg(const call *c, const char *k, char *out, size_t cap) { return url_query(&c->q, k, out, cap); }
static json *done(void) { json *o = j_new(J_OBJ); j_setb(o, "ok", true); return o; }

static json *body(call *c, char *err, size_t cap)
{
    json *j = j_parse(c->body, c->n, err, cap);
    if (j && j->type != J_OBJ) { j_free(j); snprintf(err, cap, "an object is expected"); return NULL; }
    return j;
}

static json *channel(call *c, bool in, const char *id, const char *sub)
{
    engine *e = c->e;
    char err[300] = "";
    const char *what = in ? "input" : "output";
    if (!id) {
        if (is(c, "GET")) {
            json *a = j_new(J_ARR);
            if (in) for (int i = 0; i < e->nin; i++) j_push(a, j_clone(e->in[i]->cfg_json));
            else for (int i = 0; i < e->nout; i++) j_push(a, j_clone(e->out[i]->cfg_json));
            return a;
        }
        if (!is(c, "POST")) return fail(c, 405, "GET or POST");
    }
    int at = -1;
    if (id) {
        for (int i = 0; i < (in ? e->nin : e->nout); i++) if (!strcmp(in ? e->in[i]->cfg.id : e->out[i]->cfg.id, id)) at = i;
        if (at < 0) { snprintf(err, sizeof err, "there is no %s \"%.40s\"", what, id); return fail(c, 404, err); }
    }
    if (sub) {
        char v[32];
        if (is(c, "GET") && !strcmp(sub, "status")) return in ? input_status(e->in[at], true) : output_status(e->out[at], true);
        if (is(c, "GET") && !strcmp(sub, "tables")) return in ? input_tables(e->in[at]) : output_tables(e->out[at]);
        if (in && is(c, "GET") && !strcmp(sub, "sections")) {
            buf_t b = { 0 };
            int pid = arg(c, "pid", v, sizeof v) ? (int)strtol(v, NULL, 0) : -1, tid = arg(c, "table", v, sizeof v) ? (int)strtol(v, NULL, 0) : -1;
            if (!input_sections(e->in[at], pid, tid, &b)) return fail(c, 404, "no such sections");
            c->rawlen = b.len;
            c->raw = buf_str(&b);
            strcpy(c->ctype, "application/octet-stream");
            return NULL;
        }
        if (in && is(c, "POST") && !strcmp(sub, "switch")) {
            json *j = body(c, err, sizeof err);
            int k = (int)j_int(j, "source", -1);
            j_free(j);
            return input_switch(e->in[at], k, "by hand") ? done() : fail(c, 400, "source: the number of a source of this input, from 0");
        }
        if (is(c, "POST") && !strcmp(sub, "reset")) {
            if (in) input_reset(e->in[at]);
            else { mtx_lock(&e->out[at]->m); probe_reset_counters(e->out[at]->pr); mtx_unlock(&e->out[at]->m); }
            return done();
        }
        return fail(c, 404, "no such resource");
    }
    if (is(c, "GET")) return j_clone(in ? e->in[at]->cfg_json : e->out[at]->cfg_json);
    if (is(c, "DELETE")) {
        int s = in ? engine_del_input(e, id, err, sizeof err) : engine_del_output(e, id, err, sizeof err);
        if (s >= 400) return fail(c, s, err);
        engine_event(e, LOG_INFO, id, "%s deleted", what);
        engine_save(e);
        return done();
    }
    if (is(c, "POST") && id) return fail(c, 405, "GET, PUT or DELETE");
    if (!is(c, "POST") && !is(c, "PUT") && !is(c, "PATCH")) return fail(c, 405, "GET, PUT, PATCH or DELETE");
    json *j = body(c, err, sizeof err);
    if (!j) return fail(c, 400, err);
    json *all = engine_config(e);
    bool ok = unmask(e, j, all);
    j_free(all);
    if (!ok) { j_free(j); return fail(c, 400, "a key is hidden behind a handle that is not known any more; enter the key"); }
    if (is(c, "PATCH")) { /* only the fields given change */
        json *m = j_clone(in ? e->in[at]->cfg_json : e->out[at]->cfg_json);
        J_EACH(k, j) j_set(m, k->key, j_clone(k));
        j_free(j);
        j = m;
    }
    int s = in ? engine_set_input(e, j, id, err, sizeof err) : engine_set_output(e, j, id, err, sizeof err);
    if (s >= 400) { j_free(j); return fail(c, s, err); }
    json *r = NULL;
    /* the new channel is the last one, a changed one stays in its place */
    if (in) r = j_clone(e->in[at < 0 ? e->nin - 1 : at]->cfg_json); else r = j_clone(e->out[at < 0 ? e->nout - 1 : at]->cfg_json);
    engine_event(e, LOG_INFO, j_str(r, "id", ""), "%s %s", what, s == 201 ? "added" : "changed");
    engine_save(e);
    c->status = s;
    return r;
}

static json *status(call *c)
{
    engine *e = c->e;
    json *o = j_new(J_OBJ), *a;
    char t[32];
    j_sets(o, "version", tsr_version());
    j_sets(o, "name", e->sys.name);
    time_format(wall_ms() / 1000, t, sizeof t);
    j_sets(o, "time", t);
    j_seti(o, "uptime_s", (now_ms() - e->started) / 1000);
    machine(o);
    int load = 0;
    for (int i = 0; i < e->nw; i++) load = TSR_MAX(load, at_load(&e->w[i].permille));
    j_setn(o, "worker_load_percent", load / 10.0);
    j_seti(o, "workers", e->nw);
    a = j_set(o, "servers", j_new(J_OBJ));
#define SRV(n, p) do { json *s = j_set(a, #n, j_new(J_OBJ)); j_setb(s, "running", e->srv_##n.running); j_seti(s, "port", p); j_sets(s, "error", e->srv_##n.err); } while (0)
    mtx_lock(&e->m);
    SRV(rtsp, e->sys.rtsp_port); SRV(rtmp, e->sys.rtmp_port); SRV(media, e->sys.media_port);
    mtx_unlock(&e->m);
    j_sets(o, "csa3", e->csa3 ? cipher_mod_name(e->csa3) : "");
    a = j_set(o, "inputs", j_new(J_ARR));
    for (int i = 0; i < e->nin; i++) j_push(a, input_status(e->in[i], false));
    a = j_set(o, "outputs", j_new(J_ARR));
    for (int i = 0; i < e->nout; i++) j_push(a, output_status(e->out[i], false));
    mtx_lock(&e->ev_m);
    j_seti(o, "event_seq", e->ev_seq);
    mtx_unlock(&e->ev_m);
    return o;
}

static json *events(call *c)
{
    engine *e = c->e;
    static const char *const ln[] = { "error", "warning", "info", "debug" };
    char v[64];
    int64_t since = arg(c, "since", v, sizeof v) ? strtoll(v, NULL, 10) : 0;
    int limit = arg(c, "limit", v, sizeof v) ? TSR_CLAMP(atoi(v), 1, EV_MAX) : 200;
    char src[64] = "";
    arg(c, "source", src, sizeof src);
    json *a = j_new(J_ARR);
    mtx_lock(&e->ev_m);
    int64_t first = TSR_MAX(e->ev_seq - EV_MAX, since), n = 0, from = e->ev_seq;
    while (from > first && n < limit) { from--; if (!src[0] || !strcmp(src, e->ev[from % EV_MAX].src)) n++; }
    for (; from < e->ev_seq; from++) {
        struct ev *x = &e->ev[from % EV_MAX];
        if (src[0] && strcmp(src, x->src)) continue;
        json *o = j_push(a, j_new(J_OBJ));
        time_format(x->time / 1000, v, sizeof v);
        j_seti(o, "seq", x->seq);
        j_sets(o, "time", v);
        j_sets(o, "level", ln[x->level]);
        j_sets(o, "source", x->src);
        j_sets(o, "text", x->text);
    }
    mtx_unlock(&e->ev_m);
    return a;
}

static json *guide(call *c, const char *what)
{
    engine *e = c->e;
    char key[300] = "", v[64], err[256] = "";
    int64_t now = wall_ms() / 1000;
    if (!what || !strcmp(what, "channels")) {
        if (is(c, "GET")) return epg_channels(e->g);
        if (is(c, "DELETE") && arg(c, "channel", key, sizeof key)) return epg_del_channel(e->g, key) ? done() : fail(c, 404, "no such channel");
        return fail(c, 405, "GET, or DELETE with channel");
    }
    if (!strcmp(what, "events")) {
        if (is(c, "GET")) {
            if (!arg(c, "key", key, sizeof key)) return fail(c, 400, "key: from /api/epg/channels");
            int64_t from = arg(c, "from", v, sizeof v) ? time_parse(v) : now - 3600, to = arg(c, "to", v, sizeof v) ? time_parse(v) : now + 14 * 86400;
            return epg_events_json(e->g, key, from, to);
        }
        if (is(c, "POST")) {
            json *j = body(c, err, sizeof err);
            if (!j) return fail(c, 400, err);
            bool ok = epg_put_event(e->g, j_str(j, "channel", ""), j, err, sizeof err);
            j_free(j);
            return ok ? done() : fail(c, 400, err);
        }
        if (is(c, "DELETE") && arg(c, "channel", key, sizeof key) && arg(c, "id", v, sizeof v)) return epg_del_event(e->g, key, atoi(v)) ? done() : fail(c, 404, "no such event");
        return fail(c, 405, "GET, POST, or DELETE with channel and id");
    }
    if (!strcmp(what, "import") && is(c, "POST")) {
        int n = epg_import_xmltv(e->g, c->body, c->n, err, sizeof err);
        if (n < 0) return fail(c, 400, err);
        engine_event(e, LOG_INFO, "epg", "%d events imported", n);
        json *o = done();
        j_seti(o, "events", n);
        return o;
    }
    return fail(c, 404, "no such resource");
}

static json *users(call *c, const char *name)
{
    engine *e = c->e;
    char err[200];
    if (is(c, "GET") && !name) {
        json *a = j_new(J_ARR);
        J_EACH(u, e->users) { json *o = j_push(a, j_new(J_OBJ)); j_sets(o, "name", j_str(u, "name", "")); j_sets(o, "role", j_str(u, "role", "")); }
        return a;
    }
    json *u = NULL;
    int admins = 0;
    J_EACH(k, e->users) { if (name && !strcmp(j_str(k, "name", ""), name)) u = k; admins += !strcmp(j_str(k, "role", ""), "admin"); }
    if (name && !u) return fail(c, 404, "no such user");
    bool last = u && admins == 1 && !strcmp(j_str(u, "role", ""), "admin");
    if (is(c, "DELETE") && u) {
        if (last) return fail(c, 409, "the last administrator cannot be deleted");
        json *rest = j_new(J_ARR);
        J_EACH(k, e->users) if (k != u) j_push(rest, j_clone(k));
        mtx_lock(&e->ses_m);
        for (int i = 0; i < ARRAY_LEN(e->ses); i++) if (!strcmp(e->ses[i].user, name)) e->ses[i].token[0] = 0;
        j_free(e->users);
        e->users = rest;
        mtx_unlock(&e->ses_m);
        engine_users_save(e);
        return done();
    }
    if ((is(c, "POST") && !name) || (is(c, "PUT") && u)) {
        json *j = body(c, err, sizeof err);
        if (!j) return fail(c, 400, err);
        const char *pw = j_str(j, "password", ""), *role = j_str(j, "role", u ? j_str(u, "role", "") : "viewer"), *nn = name ? name : j_str(j, "name", "");
        json *r = NULL;
        bool dup = false;
        if (!u) J_EACH(k, e->users) dup = dup || !strcmp(j_str(k, "name", ""), nn);
        if (!id_valid(nn)) r = fail(c, 400, "name: 1 to 40 letters, digits, '-' or '_'");
        else if (dup) r = fail(c, 409, "there is a user of this name already");
        else if (strcmp(role, "admin") && strcmp(role, "viewer")) r = fail(c, 400, "role: admin or viewer");
        else if ((!u || *pw) && strlen(pw) < 8) r = fail(c, 400, "password: at least 8 characters");
        else if (last && strcmp(role, "admin")) r = fail(c, 409, "the last administrator has to stay one");
        else {
            mtx_lock(&e->ses_m);
            if (u) {
                j_sets(u, "role", role);
                if (*pw) { json *f = user_new(nn, role, pw); j_sets(u, "salt", j_str(f, "salt", "")); j_sets(u, "hash", j_str(f, "hash", "")); j_seti(u, "iterations", j_int(f, "iterations", 0)); j_free(f); }
                for (int i = 0; i < ARRAY_LEN(e->ses); i++) if (!strcmp(e->ses[i].user, nn)) { if (*pw) e->ses[i].token[0] = 0; else x_strlcpy(e->ses[i].role, role, sizeof e->ses[i].role); }
            } else j_push(e->users, user_new(nn, role, pw));
            mtx_unlock(&e->ses_m);
            if (*pw && e->dir && !strcmp(nn, "admin")) { char *p = x_sprintf("%s/initial-password.txt", e->dir); f_remove(p); free(p); }
            engine_users_save(e);
            r = done();
        }
        j_free(j);
        return r;
    }
    return fail(c, 405, "GET, POST, PUT or DELETE");
}

static json *dispatch(call *c)
{
    engine *e = c->e;
    char p[256], err[300];
    char *part[5] = { 0 };
    int np = 0;
    if (!str_starts(c->path, "/api/") || strlen(c->path) >= sizeof p) return fail(c, 404, "no such resource");
    x_strlcpy(p, c->path + 5, sizeof p);
    for (char *s = p; s && *s && np < 5;) { part[np++] = s; s = strchr(s, '/'); if (s) *s++ = 0; }
    if (!np) return fail(c, 404, "no such resource");
    bool admin = !strcmp(c->role, "admin");
    if (!is(c, "GET") && !admin) return fail(c, 403, "this user may only look");
    const char *r = part[0];
    if (!strcmp(r, "status")) return status(c);
    if (!strcmp(r, "inputs")) return channel(c, true, part[1], part[2]);
    if (!strcmp(r, "outputs")) return channel(c, false, part[1], part[2]);
    if (!strcmp(r, "events")) return events(c);
    if (!strcmp(r, "interfaces")) return net_interfaces();
    if (!strcmp(r, "epg")) return guide(c, part[1]);
    if (!strcmp(r, "schema")) { json *o = j_new(J_OBJ); j_set(o, "input", cf_describe(&input_schema)); j_set(o, "output", cf_describe(&output_schema)); j_set(o, "system", cf_describe(&system_schema)); return o; }
    if (!strcmp(r, "users")) return admin ? users(c, part[1]) : fail(c, 403, "for administrators");
    if (!strcmp(r, "system")) {
        if (is(c, "GET")) return j_clone(e->sys_json);
        json *j = body(c, err, sizeof err);
        if (!j) return fail(c, 400, err);
        if (is(c, "PATCH")) { json *m = j_clone(e->sys_json); J_EACH(k, j) j_set(m, k->key, j_clone(k)); j_free(j); j = m; }
        if (engine_set_system(e, j, err, sizeof err) >= 400) { j_free(j); return fail(c, 400, err); }
        engine_event(e, LOG_INFO, "engine", "system settings changed");
        engine_save(e);
        return j_clone(e->sys_json);
    }
    if (!strcmp(r, "config")) {
        if (!admin) return fail(c, 403, "for administrators");
        if (is(c, "GET")) {
            /* a backup is of no use without its keys: they are in it when asked for */
            char v[8];
            json *o = engine_config(e);
            if (arg(c, "secrets", v, sizeof v) && !strcmp(v, "1")) { c->raw = j_dump(o, true); c->rawlen = strlen(c->raw); j_free(o); return NULL; }
            return o;
        }
        if (!is(c, "PUT")) return fail(c, 405, "GET or PUT");
        json *j = body(c, err, sizeof err);
        if (!j) return fail(c, 400, err);
        json *all = engine_config(e);
        bool ok = unmask(e, j, all);
        j_free(all);
        int s = ok ? engine_replace(e, j, err, sizeof err) : 400;
        if (!ok) snprintf(err, sizeof err, "a key is hidden behind a handle that is not known; use a backup with keys");
        j_free(j);
        engine_save(e);
        if (s >= 400) return fail(c, s, err);
        engine_event(e, LOG_INFO, "engine", "configuration replaced");
        return done();
    }
    return fail(c, 404, "no such resource");
}

char *engine_api(engine *e, const char *role, const char *method, const char *path, const char *query, const char *b, size_t n, int *st, char ctype[64], size_t *len)
{
    call c;
    memset(&c, 0, sizeof c);
    c.e = e; c.role = role; c.method = method; c.path = path; c.body = b; c.n = n; c.status = 200; c.ctype = ctype;
    x_strlcpy(c.q.query, query, sizeof c.q.query);
    strcpy(ctype, "application/json");
    mtx_lock(&e->cfg_m);
    json *j = dispatch(&c);
    mtx_unlock(&e->cfg_m);
    *st = c.status;
    if (!j) { *len = c.rawlen; return c.raw; }
    if (c.status < 400 && strcmp(path, "/api/schema")) mask(e, j, strcmp(role, "admin") != 0);
    char *t = j_dump(j, false);
    j_free(j);
    *len = strlen(t);
    return t;
}

/* ------------------------------------------------------- over the network */

typedef struct { const char *path, *ctype; const unsigned char *data; size_t len; } web_file;
extern const web_file web_files[];

static void say(http_res *r, int status, const char *text) { json *o = j_new(J_OBJ); if (status >= 400) j_sets(o, "error", text); else j_setb(o, "ok", true); http_res_take(r, status, "application/json", j_dump(o, false)); r->no_cache = true; j_free(o); }

static void token_of(const http_req *rq, char out[65])
{
    out[0] = 0;
    const char *p = NULL;
    if (str_starts(rq->auth, "Bearer ")) p = rq->auth + 7;
    else for (const char *q = rq->cookie; (q = strstr(q, "tsremux=")); q += 8) if (q == rq->cookie || q[-1] == ' ' || q[-1] == ';') { p = q + 8; break; }
    if (!p) return;
    size_t n = strspn(p, "0123456789ABCDEF");
    if (n == 64) { memcpy(out, p, 64); out[64] = 0; }
}

#define SESSION_MS (12 * 3600000LL)
static bool session(engine *e, const char *tok, char role[16], char user[64])
{
    bool ok = false;
    if (!tok[0]) return false;
    int64_t now = now_ms();
    mtx_lock(&e->ses_m);
    for (int i = 0; i < ARRAY_LEN(e->ses); i++) {
        if (!e->ses[i].token[0]) continue;
        if (now - e->ses[i].seen > SESSION_MS) { e->ses[i].token[0] = 0; continue; }
        int d = 0;
        for (int k = 0; k < 64; k++) d |= e->ses[i].token[k] ^ tok[k];
        if (!d) { ok = true; e->ses[i].seen = now; x_strlcpy(role, e->ses[i].role, 16); x_strlcpy(user, e->ses[i].user, 64); }
    }
    mtx_unlock(&e->ses_m);
    return ok;
}

/* After five wrong passwords an address waits a minute. */
static bool may_try(engine *e, const char *peer, int result) /* -1 ask, 0 wrong, 1 right */
{
    char ip[64];
    x_strlcpy(ip, peer, sizeof ip);
    char *c = strrchr(ip, ':');
    if (c) *c = 0;
    int64_t now = now_ms();
    int at = -1, old = 0;
    bool ok = true;
    mtx_lock(&e->ses_m);
    for (int i = 0; i < ARRAY_LEN(e->fails); i++) { if (!strcmp(e->fails[i].peer, ip)) at = i; if (e->fails[i].t < e->fails[old].t) old = i; }
    if (result == 1) { if (at >= 0) e->fails[at].peer[0] = 0; }
    else if (result == 0) {
        if (at < 0) { at = old; x_strlcpy(e->fails[at].peer, ip, sizeof e->fails[at].peer); e->fails[at].n = 0; }
        e->fails[at].n++;
        e->fails[at].t = now;
    } else if (at >= 0 && e->fails[at].n >= 5) { if (now - e->fails[at].t < 60000) ok = false; else e->fails[at].n = 0; }
    mtx_unlock(&e->ses_m);
    return ok;
}

static void login(engine *e, const http_req *rq, http_res *rs)
{
    char err[128], role[16] = "", tok[65];
    if (!may_try(e, rq->peer, -1)) { say(rs, 429, "too many attempts, wait a minute"); return; }
    json *j = j_parse(rq->body, rq->body_len, err, sizeof err), *u = NULL;
    const char *name = j_str(j, "user", ""), *pw = j_str(j, "password", "");
    mtx_lock(&e->ses_m);
    J_EACH(k, e->users) if (!strcmp(j_str(k, "name", ""), name)) u = j_clone(k);
    mtx_unlock(&e->ses_m);
    /* the same work for a user that does not exist, so that the time tells nothing */
    json *none = u ? NULL : user_new("-", "-", "-");
    bool ok = user_check(u ? u : none, pw) && u;
    j_free(none);
    may_try(e, rq->peer, ok);
    if (!ok) { engine_event(e, LOG_WARN, "web", "failed login of \"%.40s\" from %s", name, rq->peer); say(rs, 401, "wrong user name or password"); j_free(u); j_free(j); return; }
    uint8_t rnd[32];
    plat_random(rnd, 32);
    hex_encode(rnd, 32, tok);
    x_strlcpy(role, j_str(u, "role", "viewer"), sizeof role);
    mtx_lock(&e->ses_m);
    int at = 0;
    for (int i = 0; i < ARRAY_LEN(e->ses); i++) { if (!e->ses[i].token[0]) { at = i; break; } if (e->ses[i].seen < e->ses[at].seen) at = i; }
    x_strlcpy(e->ses[at].token, tok, 65);
    x_strlcpy(e->ses[at].user, name, 64);
    x_strlcpy(e->ses[at].role, role, 16);
    e->ses[at].seen = now_ms();
    mtx_unlock(&e->ses_m);
    json *o = j_new(J_OBJ);
    j_sets(o, "token", tok); j_sets(o, "user", name); j_sets(o, "role", role);
    http_res_take(rs, 200, "application/json", j_dump(o, false));
    rs->no_cache = true;
    snprintf(rs->extra + strlen(rs->extra), sizeof rs->extra - strlen(rs->extra), "Set-Cookie: tsremux=%s; Path=/; HttpOnly; SameSite=Strict%s\r\n", tok, rq->secure ? "; Secure" : "");
    engine_event(e, LOG_INFO, "web", "login of \"%s\" from %s", name, rq->peer);
    j_free(o); j_free(u); j_free(j);
}

void engine_web(void *ctx, const http_req *rq, http_res *rs)
{
    engine *e = ctx;
    char tok[65], role[16] = "", user[64] = "";
    x_strlcpy(rs->extra, "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data:\r\n", sizeof rs->extra);
    bool get = !strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD");
    if (!str_starts(rq->path, "/api/")) {
        const char *p = strcmp(rq->path, "/") ? rq->path : "/index.html";
        for (const web_file *f = web_files; f->path && get; f++) if (!strcmp(f->path, p)) {
            rs->status = 200; rs->data = f->data; rs->len = f->len;
            x_strlcpy(rs->ctype, f->ctype, sizeof rs->ctype);
            strcat(rs->extra, "Cache-Control: no-cache\r\n");
            return;
        }
        http_res_copy(rs, 404, "text/plain", "not found", 9);
        return;
    }
    /* a page of another origin cannot use the session of an administrator */
    if (!get && rq->origin[0]) { const char *h = strstr(rq->origin, "://"); if (!h || strcasecmp(h + 3, rq->host)) { say(rs, 403, "request from another origin"); return; } }
    if (!strcmp(rq->path, "/api/login") && !strcmp(rq->method, "POST")) { login(e, rq, rs); return; }
    token_of(rq, tok);
    if (!session(e, tok, role, user)) { say(rs, 401, "log in first"); return; }
    if (!strcmp(rq->path, "/api/logout")) {
        mtx_lock(&e->ses_m);
        for (int i = 0; i < ARRAY_LEN(e->ses); i++) if (!strcmp(e->ses[i].token, tok)) e->ses[i].token[0] = 0;
        mtx_unlock(&e->ses_m);
        strcat(rs->extra, "Set-Cookie: tsremux=; Path=/; Max-Age=0\r\n");
        say(rs, 200, "");
        return;
    }
    if (!strcmp(rq->path, "/api/me")) { json *o = j_new(J_OBJ); j_sets(o, "user", user); j_sets(o, "role", role); http_res_take(rs, 200, "application/json", j_dump(o, false)); rs->no_cache = true; j_free(o); return; }
    if (!strcmp(rq->path, "/api/password") && !strcmp(rq->method, "POST")) { /* one's own */
        char err[128];
        json *j = j_parse(rq->body, rq->body_len, err, sizeof err), *u = NULL;
        mtx_lock(&e->cfg_m);
        J_EACH(k, e->users) if (!strcmp(j_str(k, "name", ""), user)) u = k;
        const char *nw = j_str(j, "new", "");
        if (!u || !user_check(u, j_str(j, "old", ""))) say(rs, 403, "the present password is wrong");
        else if (strlen(nw) < 8) say(rs, 400, "a password has at least 8 characters");
        else {
            json *f = user_new(user, role, nw);
            mtx_lock(&e->ses_m);
            j_sets(u, "salt", j_str(f, "salt", "")); j_sets(u, "hash", j_str(f, "hash", "")); j_seti(u, "iterations", j_int(f, "iterations", 0));
            for (int i = 0; i < ARRAY_LEN(e->ses); i++) if (!strcmp(e->ses[i].user, user) && strcmp(e->ses[i].token, tok)) e->ses[i].token[0] = 0;
            mtx_unlock(&e->ses_m);
            j_free(f);
            engine_users_save(e);
            if (e->dir && !strcmp(user, "admin")) { char *p = x_sprintf("%s/initial-password.txt", e->dir); f_remove(p); free(p); }
            say(rs, 200, "");
        }
        mtx_unlock(&e->cfg_m);
        j_free(j);
        return;
    }
    int st;
    size_t n;
    char ct[64], *t = engine_api(e, role, rq->method, rq->path, rq->query, rq->body, rq->body_len, &st, ct, &n);
    rs->status = st; rs->data = t; rs->len = n; rs->release = free; rs->owner = t;
    x_strlcpy(rs->ctype, ct, sizeof rs->ctype);
    rs->no_cache = true;
}
