#include "config.h"
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ the reader */

const char *enum_name(const char *n, int v, char buf[32])
{
    while (v-- > 0 && (n = strchr(n, '|'))) n++;
    size_t l = n ? strcspn(n, "|") : 0;
    if (l > 31) l = 31;
    if (l) memcpy(buf, n, l);
    buf[l] = 0;
    return buf;
}

static int enum_find(const char *n, const char *s)
{
    size_t k = strlen(s);
    for (int i = 0; ; i++) {
        size_t l = strcspn(n, "|");
        if (l == k && !memcmp(n, s, l)) return i;
        if (!n[l]) return -1;
        n += l + 1;
    }
}

#define AT(o, off, T) (*(T *)((char *)(o) + (off)))

void cf_free(const cf_schema *s, void *o)
{
    for (const cf_field *f = s->f; f->name; f++) switch (f->type) {
    case CF_STR: free(AT(o, f->off, char *)); AT(o, f->off, char *) = NULL; break;
    case CF_INTS: free(AT(o, f->off, int *)); AT(o, f->off, int *) = NULL; break;
    case CF_OBJ: cf_free(f->sub, (char *)o + f->off); break;
    case CF_ARR: {
        char *a = AT(o, f->off, char *);
        for (int i = 0; i < AT(o, f->noff, int); i++) cf_free(f->sub, a + (size_t)i * f->sub->size);
        free(a);
        AT(o, f->off, char *) = NULL;
        AT(o, f->noff, int) = 0;
        break;
    }
    default: break;
    }
}

static bool one(const cf_schema *s, const json *j, void *o, const char *at, char *err, size_t cap);

static bool value(const cf_field *f, const json *v, void *o, const char *at, char *err, size_t cap)
{
    char path[256];
    snprintf(path, sizeof path, "%s%s%s", at, *at ? "." : "", f->name);
    if (v && v->type == J_NULL) v = NULL;
    switch (f->type) {
    case CF_STR:
        if (v && v->type != J_STR) goto type;
        if (v && strlen(v->str) > 65535) { snprintf(err, cap, "%s: too long", path); return false; }
        AT(o, f->off, char *) = x_strdup(v ? v->str : f->sdef ? f->sdef : "");
        return true;
    case CF_BOOL:
        if (v && v->type != J_BOOL) goto type;
        AT(o, f->off, bool) = v ? v->i != 0 : f->def != 0;
        return true;
    case CF_INT:
        if (v && v->type != J_NUM) goto type;
        if (v && (v->num != (double)v->i || v->i < f->min || v->i > f->max)) { snprintf(err, cap, "%s: must be a whole number from %d to %d", path, f->min, f->max); return false; }
        AT(o, f->off, int) = v ? (int)v->i : f->def;
        return true;
    case CF_ENUM: {
        if (v && v->type != J_STR) goto type;
        int k = v ? enum_find(f->sdef, v->str) : f->def;
        if (k < 0) { snprintf(err, cap, "%s: \"%s\" is not one of %s", path, v->str, f->sdef); return false; }
        AT(o, f->off, int) = k;
        return true;
    }
    case CF_INTS: {
        if (v && v->type != J_ARR) goto type;
        int n = v ? v->n : 0, i = 0;
        int *a = x_calloc((size_t)n, sizeof *a);
        AT(o, f->off, int *) = a;
        AT(o, f->noff, int) = n;
        J_EACH(e, v) {
            if (e->type != J_NUM || e->num != (double)e->i || e->i < f->min || e->i > f->max) { snprintf(err, cap, "%s[%d]: must be a whole number from %d to %d", path, i, f->min, f->max); return false; }
            a[i++] = (int)e->i;
        }
        return true;
    }
    case CF_OBJ: return one(f->sub, v, (char *)o + f->off, path, err, cap);
    case CF_ARR: {
        if (v && v->type != J_ARR) goto type;
        int n = v ? v->n : 0, i = 0;
        if (f->max && n > f->max) { snprintf(err, cap, "%s: not more than %d entries", path, f->max); return false; }
        char *a = x_calloc((size_t)n, f->sub->size);
        AT(o, f->off, char *) = a;
        AT(o, f->noff, int) = n;
        J_EACH(e, v) {
            char p2[300];
            snprintf(p2, sizeof p2, "%s[%d]", path, i);
            if (!one(f->sub, e, a + (size_t)i++ * f->sub->size, p2, err, cap)) return false;
        }
        return true;
    }
    }
type:
    snprintf(err, cap, "%s: wrong type", path);
    return false;
}

static bool one(const cf_schema *s, const json *j, void *o, const char *at, char *err, size_t cap)
{
    if (j && j->type != J_OBJ) { snprintf(err, cap, "%s: must be an object", *at ? at : "value"); return false; }
    J_EACH(k, j) {
        const cf_field *f = s->f;
        while (f->name && strcmp(f->name, k->key)) f++;
        if (!f->name) { snprintf(err, cap, "%s%sunknown field \"%s\"", at, *at ? ": " : "", k->key); return false; }
    }
    for (const cf_field *f = s->f; f->name; f++) if (!value(f, j_get(j, f->name), o, at, err, cap)) return false;
    return true;
}

bool cf_parse(const cf_schema *s, const json *j, void *o, char *err, size_t cap)
{
    memset(o, 0, s->size);
    if (one(s, j, o, "", err, cap)) return true;
    cf_free(s, o);
    return false;
}

json *cf_dump(const cf_schema *s, const void *o)
{
    json *j = j_new(J_OBJ);
    char b[32];
    for (const cf_field *f = s->f; f->name; f++) switch (f->type) {
    case CF_STR: j_sets(j, f->name, AT(o, f->off, char *const)); break;
    case CF_BOOL: j_setb(j, f->name, AT(o, f->off, const bool)); break;
    case CF_INT: j_seti(j, f->name, AT(o, f->off, const int)); break;
    case CF_ENUM: j_sets(j, f->name, enum_name(f->sdef, AT(o, f->off, const int), b)); break;
    case CF_OBJ: j_set(j, f->name, cf_dump(f->sub, (const char *)o + f->off)); break;
    case CF_INTS: {
        json *a = j_set(j, f->name, j_new(J_ARR));
        for (int i = 0; i < AT(o, f->noff, const int); i++) j_push(a, j_new_int(AT(o, f->off, int *const)[i]));
        break;
    }
    case CF_ARR: {
        json *a = j_set(j, f->name, j_new(J_ARR));
        for (int i = 0; i < AT(o, f->noff, const int); i++) j_push(a, cf_dump(f->sub, AT(o, f->off, char *const) + (size_t)i * f->sub->size));
        break;
    }
    }
    return j;
}

json *cf_describe(const cf_schema *s)
{
    static const char *const tn[] = { "string", "integer", "boolean", "enum", "object", "array", "integers" };
    json *a = j_new(J_ARR);
    char b[32];
    for (const cf_field *f = s->f; f->name; f++) {
        json *e = j_push(a, j_new(J_OBJ));
        j_sets(e, "name", f->name);
        j_sets(e, "type", tn[f->type]);
        if (f->type == CF_INT) { j_seti(e, "default", f->def); j_seti(e, "min", f->min); j_seti(e, "max", f->max); }
        else if (f->type == CF_BOOL) j_setb(e, "default", f->def);
        else if (f->type == CF_STR) j_sets(e, "default", f->sdef ? f->sdef : "");
        else if (f->type == CF_ENUM) {
            json *v = j_set(e, "values", j_new(J_ARR));
            for (const char *p = f->sdef; p; p = strchr(p, '|') ? strchr(p, '|') + 1 : NULL) { size_t l = strcspn(p, "|"); json *x = j_push(v, j_new(J_STR)); x->str = x_strndup(p, l); }
            j_sets(e, "default", enum_name(f->sdef, f->def, b));
        }
        if (f->sub) j_set(e, "fields", cf_describe(f->sub));
    }
    return a;
}

/* ------------------------------------------------------- the descriptions */

#define STR(T, m, n, d) { n, CF_STR, offsetof(T, m), 0, 0, 0, d, NULL, 0 }
#define INT(T, m, n, d, lo, hi) { n, CF_INT, offsetof(T, m), d, lo, hi, NULL, NULL, 0 }
#define BOOL(T, m, n, d) { n, CF_BOOL, offsetof(T, m), d, 0, 1, NULL, NULL, 0 }
#define ENUM(T, m, n, d, names) { n, CF_ENUM, offsetof(T, m), d, 0, 0, names, NULL, 0 }
#define OBJ(T, m, n, s) { n, CF_OBJ, offsetof(T, m), 0, 0, 0, NULL, &s, 0 }
#define ARR(T, m, c, n, s, mx) { n, CF_ARR, offsetof(T, m), 0, 0, mx, NULL, &s, offsetof(T, c) }
#define INTS(T, m, c, n, lo, hi) { n, CF_INTS, offsetof(T, m), 0, lo, hi, NULL, NULL, offsetof(T, c) }
#define END { NULL, CF_STR, 0, 0, 0, 0, NULL, NULL, 0 }

const char source_types[] = "auto|udp|rtp|rtsp|rtmp|hls|dash|http|file";
const char dest_types[] = "auto|udp|rtp|rtsp|rtmp|hls|dash|file";
const char key_modes[] = "none|biss1|biss2|biss2e|csa2|csa3|cissa|aes-cbc";

static const cf_field source_f[] = {
    STR(source_cfg, url, "url", ""), ENUM(source_cfg, type, "type", ST_AUTO, source_types),
    STR(source_cfg, iface, "interface", ""), ENUM(source_cfg, transport, "transport", 0, "auto|tcp|udp"),
    BOOL(source_cfg, listen, "listen", 0), BOOL(source_cfg, verify, "verify_tls", 1),
    INT(source_cfg, jitter_ms, "jitter_ms", 100, 0, 5000), INT(source_cfg, max_bandwidth, "max_bandwidth", 0, 0, 1000000000),
    STR(source_cfg, user_agent, "user_agent", ""), STR(source_cfg, headers, "headers", ""), END };
static const cf_schema source_s = { sizeof(source_cfg), source_f };
static const cf_field descr_f[] = {
    INT(descr_cfg, program, "program", 0, 0, 65535), ENUM(descr_cfg, mode, "mode", 0, key_modes),
    STR(descr_cfg, even, "even_key", ""), STR(descr_cfg, odd, "odd_key", ""), STR(descr_cfg, id, "injected_id", ""),
    STR(descr_cfg, iv, "iv", ""), ENUM(descr_cfg, residue, "residue", 0, "clear|cts"), END };
static const cf_schema descr_s = { sizeof(descr_cfg), descr_f };
static const cf_field input_f[] = {
    STR(input_cfg, id, "id", ""), STR(input_cfg, name, "name", ""), BOOL(input_cfg, enabled, "enabled", 1),
    ARR(input_cfg, src, nsrc, "sources", source_s, 4),
    ENUM(input_cfg, standby, "standby", RED_HOT, "hot|cold"), INT(input_cfg, loss_ms, "loss_ms", 1000, 100, 60000),
    BOOL(input_cfg, on_errors, "switch_on_errors", 0), BOOL(input_cfg, revert, "revert", 1), INT(input_cfg, revert_s, "revert_s", 10, 1, 3600),
    INT(input_cfg, buffer, "buffer_packets", 16384, 4096, 262144),
    ARR(input_cfg, des, ndes, "descramble", descr_s, 256), END };
const cf_schema input_schema = { sizeof(input_cfg), input_f };

static const cf_field stream_f[] = { INT(stream_cfg, pid, "pid", 0, 0, 8190), BOOL(stream_cfg, enabled, "enabled", 1), INTS(stream_cfg, out, nout, "out", 32, 8190), END };
static const cf_schema stream_s = { sizeof(stream_cfg), stream_f };
static const cf_field scr_f[] = {
    ENUM(scr_cfg, mode, "mode", 0, key_modes), STR(scr_cfg, even, "even_key", ""), STR(scr_cfg, odd, "odd_key", ""),
    STR(scr_cfg, id, "injected_id", ""), STR(scr_cfg, iv, "iv", ""), ENUM(scr_cfg, residue, "residue", 0, "clear|cts"),
    INT(scr_cfg, period_s, "crypto_period_s", 10, 1, 86400), ENUM(scr_cfg, what, "scramble", 0, "all|audio_video|video|audio"), END };
static const cf_schema scr_s = { sizeof(scr_cfg), scr_f };
static const cf_field svc_f[] = {
    BOOL(service_cfg, enabled, "enabled", 1), STR(service_cfg, input, "input", ""), INT(service_cfg, program, "program", 0, 0, 65535),
    INT(service_cfg, sid, "sid", 0, 0, 65535), STR(service_cfg, name, "name", ""), STR(service_cfg, provider, "provider", ""),
    INT(service_cfg, type, "service_type", 0, 0, 255), INT(service_cfg, pmt_pid, "pmt_pid", 0, 0, 8190), INT(service_cfg, lcn, "lcn", 0, 0, 1023),
    ARR(service_cfg, streams, nstreams, "streams", stream_s, 256), BOOL(service_cfg, others, "other_streams", 1),
    ENUM(service_cfg, epg, "epg", 0, "input|channel|off"), STR(service_cfg, channel, "epg_channel", ""),
    ENUM(service_cfg, ca, "ca", 0, "auto|pass|strip"), OBJ(service_cfg, scr, "scrambling", scr_s), END };
static const cf_schema svc_s = { sizeof(service_cfg), svc_f };
static const cf_field pid_f[] = { STR(pidmap_cfg, input, "input", ""), INT(pidmap_cfg, pid, "pid", 0, 0, 8190), INTS(pidmap_cfg, out, nout, "out", 1, 8190), END };
static const cf_schema pid_s = { sizeof(pidmap_cfg), pid_f };
static const cf_field inj_f[] = {
    BOOL(inject_cfg, enabled, "enabled", 1), STR(inject_cfg, name, "name", ""), INT(inject_cfg, pid, "pid", 0, 0, 8190), INT(inject_cfg, interval_ms, "interval_ms", 1000, 20, 3600000),
    STR(inject_cfg, data, "data", ""), STR(inject_cfg, file, "file", ""), END };
static const cf_schema inj_s = { sizeof(inject_cfg), inj_f };
#define TBL "regenerate|pass|off"
static const cf_field psi_f[] = {
    INT(psi_cfg, pat_ms, "pat_ms", 100, 20, 500), INT(psi_cfg, pmt_ms, "pmt_ms", 100, 20, 500),
    ENUM(psi_cfg, sdt, "sdt", TB_REGEN, TBL), INT(psi_cfg, sdt_ms, "sdt_ms", 1000, 100, 10000),
    ENUM(psi_cfg, nit, "nit", TB_REGEN, TBL), INT(psi_cfg, nit_ms, "nit_ms", 2000, 100, 10000),
    ENUM(psi_cfg, eit, "eit", TB_REGEN, TBL), INT(psi_cfg, eit_pf_ms, "eit_pf_ms", 1000, 200, 10000),
    INT(psi_cfg, eit_sched_ms, "eit_schedule_ms", 10000, 1000, 120000), INT(psi_cfg, eit_days, "eit_schedule_days", 7, 0, 32),
    ENUM(psi_cfg, tdt, "tdt", TB_REGEN, TBL), INT(psi_cfg, tdt_ms, "tdt_ms", 10000, 500, 30000),
    ENUM(psi_cfg, bat, "bat", TB_OFF, TBL), STR(psi_cfg, si_input, "si_input", ""),
    STR(psi_cfg, tot_country, "tot_country", ""), INT(psi_cfg, tot_offset_min, "tot_offset_min", 0, -720, 840), END };
static const cf_schema psi_s = { sizeof(psi_cfg), psi_f };
static const cf_field dst_f[] = {
    BOOL(dest_cfg, enabled, "enabled", 1), STR(dest_cfg, url, "url", ""), ENUM(dest_cfg, type, "type", 0, dest_types),
    STR(dest_cfg, iface, "interface", ""), INT(dest_cfg, ttl, "ttl", 16, 1, 255), INT(dest_cfg, dscp, "dscp", 0, 0, 63),
    INT(dest_cfg, source_port, "source_port", 0, 0, 65535), BOOL(dest_cfg, loop, "loopback", 1),
    INT(dest_cfg, packet_size, "packet_size", 188, 188, 204), BOOL(dest_cfg, rs, "reed_solomon", 1), INT(dest_cfg, per_datagram, "packets_per_datagram", 7, 1, 7),
    BOOL(dest_cfg, listen, "listen", 0), BOOL(dest_cfg, verify, "verify_tls", 1),
    STR(dest_cfg, dir, "directory", ""), INT(dest_cfg, segment_ms, "segment_ms", 4000, 500, 30000), INT(dest_cfg, segments, "segments", 6, 3, 100),
    INT(dest_cfg, program, "program", 0, 0, 65535), END };
static const cf_schema dst_s = { sizeof(dest_cfg), dst_f };
static const cf_field output_f[] = {
    STR(output_cfg, id, "id", ""), STR(output_cfg, name, "name", ""), BOOL(output_cfg, enabled, "enabled", 1),
    ENUM(output_cfg, mode, "mode", 0, "remux|passthrough"), STR(output_cfg, input, "input", ""), INTS(output_cfg, drop, ndrop, "drop_pids", 0, 8191),
    INT(output_cfg, tsid, "tsid", 1, 0, 65535), INT(output_cfg, onid, "onid", 1, 0, 65535), INT(output_cfg, nid, "network_id", 1, 0, 65535),
    STR(output_cfg, network, "network_name", ""), STR(output_cfg, nit_descriptors, "nit_descriptors", ""),
    ENUM(output_cfg, rate_mode, "rate_mode", 0, "cbr|vbr"), INT(output_cfg, bitrate, "bitrate", 10000000, 0, 1000000000),
    INT(output_cfg, delay_ms, "delay_ms", 300, 50, 5000),
    BOOL(output_cfg, pcr_restamp, "pcr_restamp", 1), INT(output_cfg, pcr_ms, "pcr_interval_ms", 38, 0, 100),
    ARR(output_cfg, svc, nsvc, "services", svc_s, 256), ARR(output_cfg, pids, npids, "pids", pid_s, 1024),
    ARR(output_cfg, inj, ninj, "inject", inj_s, 256), STR(output_cfg, spool_dir, "spool_directory", ""),
    OBJ(output_cfg, psi, "psi", psi_s), ARR(output_cfg, dst, ndst, "destinations", dst_s, 16), END };
const cf_schema output_schema = { sizeof(output_cfg), output_f };

static const cf_field xmltv_f[] = { STR(xmltv_cfg, url, "url", ""), INT(xmltv_cfg, hours, "refresh_hours", 12, 1, 168), END };
static const cf_schema xmltv_s = { sizeof(xmltv_cfg), xmltv_f };
static const cf_field system_f[] = {
    STR(system_cfg, name, "name", "tsremux"),
    STR(system_cfg, web_bind, "web_bind", "0.0.0.0"), INT(system_cfg, web_port, "web_port", 8080, 1, 65535),
    STR(system_cfg, web_cert, "web_certificate", ""), STR(system_cfg, web_key, "web_private_key", ""),
    STR(system_cfg, media_bind, "media_bind", "0.0.0.0"), INT(system_cfg, media_port, "media_port", 8081, 1, 65535),
    INT(system_cfg, rtsp_port, "rtsp_port", 8554, 1, 65535), INT(system_cfg, rtmp_port, "rtmp_port", 1935, 1, 65535),
    ENUM(system_cfg, log_level, "log_level", LOG_INFO, "error|warning|info|debug"), INT(system_cfg, workers, "workers", 0, 0, 64),
    STR(system_cfg, csa3_module, "csa3_module", ""), ARR(system_cfg, xmltv, nxmltv, "xmltv", xmltv_s, 32), END };
const cf_schema system_schema = { sizeof(system_cfg), system_f };

/* ---------------------------------------------------------------- checks */

bool id_valid(const char *s)
{
    size_t n = strlen(s);
    return n >= 1 && n <= 40 && strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == n;
}

int source_type(const source_cfg *s)
{
    url_t u;
    if (s->type) return s->type;
    if (!url_parse(s->url, &u)) return ST_AUTO;
    if (!strcmp(u.scheme, "udp")) return ST_UDP;
    if (!strcmp(u.scheme, "rtp")) return ST_RTP;
    if (!strcmp(u.scheme, "rtsp") || !strcmp(u.scheme, "rtsps")) return ST_RTSP;
    if (!strcmp(u.scheme, "rtmp") || !strcmp(u.scheme, "rtmps")) return ST_RTMP;
    if (!strcmp(u.scheme, "file")) return ST_FILE;
    if (!strcmp(u.scheme, "http") || !strcmp(u.scheme, "https"))
        return str_ends(u.path, ".m3u8") || str_ends(u.path, ".m3u") ? ST_HLS : str_ends(u.path, ".mpd") ? ST_DASH : ST_HTTP;
    return ST_AUTO;
}

int dest_type(const dest_cfg *d)
{
    url_t u;
    if (d->type) return d->type;
    if (!url_parse(d->url, &u)) return DT_AUTO;
    if (!strcmp(u.scheme, "udp")) return DT_UDP;
    if (!strcmp(u.scheme, "rtp")) return DT_RTP;
    if (!strcmp(u.scheme, "rtsp") || !strcmp(u.scheme, "rtsps")) return DT_RTSP;
    if (!strcmp(u.scheme, "rtmp") || !strcmp(u.scheme, "rtmps")) return DT_RTMP;
    if (!strcmp(u.scheme, "hls")) return DT_HLS;
    if (!strcmp(u.scheme, "dash")) return DT_DASH;
    if (!strcmp(u.scheme, "file")) return DT_FILE;
    return DT_AUTO;
}

bool input_check(input_cfg *c, char *err, size_t cap)
{
    if (!id_valid(c->id)) { snprintf(err, cap, "id: 1 to 40 letters, digits, '-' or '_'"); return false; }
    if (!c->nsrc) { snprintf(err, cap, "sources: at least one is needed"); return false; }
    for (int i = 0; i < c->nsrc; i++) {
        source_cfg *s = &c->src[i];
        url_t u;
        int t = source_type(s);
        if (!url_parse(s->url, &u) || !t) { snprintf(err, cap, "sources[%d].url: not an address that can be used", i); return false; }
        if ((t == ST_UDP || t == ST_RTP) && !u.port) { snprintf(err, cap, "sources[%d].url: the port is missing", i); return false; }
        if (s->listen && t != ST_RTMP && t != ST_UDP && t != ST_RTP) { snprintf(err, cap, "sources[%d].listen: only RTMP can wait for a publisher", i); return false; }
        if (!s->listen && !u.host[0] && t != ST_UDP && t != ST_RTP && t != ST_FILE) { snprintf(err, cap, "sources[%d].url: the host is missing", i); return false; }
        if (t == ST_RTMP && (strlen(u.path) < 4 || !strchr(u.path + 1, '/'))) { snprintf(err, cap, "sources[%d].url: needs an application and a stream name, rtmp://host/app/stream", i); return false; }
    }
    return true;
}

bool output_check(output_cfg *c, char *err, size_t cap)
{
    if (!id_valid(c->id)) { snprintf(err, cap, "id: 1 to 40 letters, digits, '-' or '_'"); return false; }
    if (c->rate_mode == RATE_CBR && c->bitrate < 100000) { snprintf(err, cap, "bitrate: at least 100000 bit/s for a constant rate"); return false; }
    if (c->mode == MODE_PASS && !c->input[0]) { snprintf(err, cap, "input: needed in passthrough mode"); return false; }
    bool scr = false;
    for (int i = 0; i < c->nsvc; i++) {
        service_cfg *s = &c->svc[i];
        if (!s->input[0]) { snprintf(err, cap, "services[%d].input: missing", i); return false; }
        if (s->pmt_pid && s->pmt_pid < 32) { snprintf(err, cap, "services[%d].pmt_pid: 32 to 8190", i); return false; }
        for (int k = 0; k < i; k++) if (s->sid && c->svc[k].sid == s->sid && s->enabled && c->svc[k].enabled) { snprintf(err, cap, "services[%d].sid: %d is used twice", i, s->sid); return false; }
        if (s->enabled && s->scr.mode) scr = true;
    }
    if (c->psi.tot_country[0] && strlen(c->psi.tot_country) != 3) { snprintf(err, cap, "psi.tot_country: three letters"); return false; }
    uint8_t tmp[4096];
    if (hex_decode(c->nit_descriptors, tmp, 900) < 0) { snprintf(err, cap, "nit_descriptors: hexadecimal digits"); return false; }
    for (int i = 0; i < c->ninj; i++) if (!c->inj[i].file[0] && hex_decode(c->inj[i].data, tmp, sizeof tmp) < 3) { snprintf(err, cap, "inject[%d]: needs a section in hexadecimal digits or a file", i); return false; }
    for (int i = 0; i < c->ndst; i++) {
        dest_cfg *d = &c->dst[i];
        url_t u;
        int t = dest_type(d);
        if (!d->enabled) continue;
        if (!t || !url_parse(d->url, &u)) { snprintf(err, cap, "destinations[%d].url: not an address that can be used", i); return false; }
        if (d->packet_size != 188 && d->packet_size != 204) { snprintf(err, cap, "destinations[%d].packet_size: 188 or 204", i); return false; }
        if ((t == DT_UDP || t == DT_RTP) && (!u.port || !u.host[0])) { snprintf(err, cap, "destinations[%d].url: needs a host and a port", i); return false; }
        if ((t == DT_HLS || t == DT_DASH) && !id_valid(u.host)) { snprintf(err, cap, "destinations[%d].url: needs a name, %s://name", i, t == DT_HLS ? "hls" : "dash"); return false; }
        if (t == DT_RTMP && (strlen(u.path) < 4 || !strchr(u.path + 1, '/'))) { snprintf(err, cap, "destinations[%d].url: needs an application and a stream name, rtmp://host/app/stream", i); return false; }
        if (t == DT_RTSP && strlen(u.path) < 2) { snprintf(err, cap, "destinations[%d].url: needs a path, rtsp://host/path", i); return false; }
        if ((t == DT_RTSP || t == DT_RTMP) && !d->listen && !u.host[0]) { snprintf(err, cap, "destinations[%d].url: needs a host, or listen", i); return false; }
        if (scr && (t == DT_RTMP || t == DT_DASH)) { snprintf(err, cap, "destinations[%d]: %s carries no scrambled transport stream; the output has scrambled services", i, t == DT_RTMP ? "RTMP" : "MPEG-DASH"); return false; }
    }
    return true;
}
