#include "flv.h"
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------- in */

struct flv_in {
    esmux *m;
    vparam v; int ls; int vt; bool v_ok;
    aframe a; int at; bool a_ok;
    buf_t tmp;
    int64_t base; uint32_t last; bool have;
};

flv_in *flv_in_new(const char *name, ts_out_cb cb, void *ctx)
{
    flv_in *f = x_calloc(1, sizeof *f);
    f->m = esmux_new(name, cb, ctx);
    f->vt = f->at = -1;
    return f;
}

void flv_in_free(flv_in *f)
{
    if (!f) return;
    esmux_free(f->m); vparam_free(&f->v); buf_free(&f->tmp); free(f);
}

static int64_t flv_time(flv_in *f, uint32_t ts)
{
    if (!f->have) { f->have = true; f->last = ts; f->base = ts; }
    f->base += (int32_t)(ts - f->last); /* 32-bit milliseconds wrap after 49 days */
    f->last = ts;
    return f->base * 90 + 90000;
}

static void video_cfg(flv_in *f, int codec, const uint8_t *d, int n)
{
    if (f->vt >= 0 && f->v.codec != codec) return;
    f->v_ok = vparam_from_config(&f->v, codec, d, n, &f->ls);
    if (f->v_ok && f->vt < 0) f->vt = esmux_add(f->m, codec, NULL);
}

static void video_frame(flv_in *f, bool key, int64_t dts, int32_t cts, const uint8_t *d, int n)
{
    if (!f->v_ok || n <= 0) return;
    f->tmp.len = 0;
    if (key) vparam_annexb(&f->v, &f->tmp);
    if (len_to_annexb(d, n, f->ls, &f->tmp))
        esmux_write(f->m, f->vt, dts + (int64_t)cts * 90, dts, key, f->tmp.p, (int)f->tmp.len);
}

void flv_in_tag(flv_in *f, int type, uint32_t ts, const uint8_t *d, int n)
{
    if (n < 2) return;
    if (type == FLV_VIDEO) {
        if (d[0] & 0x80) {
            if (n < 5) return;
            int pt = d[0] & 15, ft = d[0] >> 4 & 7, codec = !memcmp(d + 1, "hvc1", 4) ? CODEC_HEVC : !memcmp(d + 1, "avc1", 4) ? CODEC_H264 : 0;
            if (!codec) return;
            if (pt == 0) video_cfg(f, codec, d + 5, n - 5);
            else if (pt == 1 && n > 8) video_frame(f, ft == 1, flv_time(f, ts), (int32_t)(rd24(d + 5) << 8) >> 8, d + 8, n - 8);
            else if (pt == 3) video_frame(f, ft == 1, flv_time(f, ts), 0, d + 5, n - 5);
            return;
        }
        int codec = (d[0] & 15) == 7 ? CODEC_H264 : (d[0] & 15) == 12 ? CODEC_HEVC : 0;
        if (!codec || n < 5) return;
        if (d[1] == 0) video_cfg(f, codec, d + 5, n - 5);
        else if (d[1] == 1) video_frame(f, d[0] >> 4 == 1, flv_time(f, ts), (int32_t)(rd24(d + 2) << 8) >> 8, d + 5, n - 5);
        return;
    }
    if (type != FLV_AUDIO) return;
    int fmt = d[0] >> 4;
    if (fmt == 10) {
        if (d[1] == 0) {
            f->a_ok = aac_parse_asc(d + 2, n - 2, &f->a);
            if (f->a_ok && f->at < 0) f->at = esmux_add(f->m, CODEC_AAC, NULL);
        } else if (f->a_ok) {
            uint8_t h[7];
            aac_adts(&f->a, n - 2, h);
            f->tmp.len = 0;
            buf_put(&f->tmp, h, 7);
            buf_put(&f->tmp, d + 2, (size_t)(n - 2));
            int64_t t = flv_time(f, ts);
            esmux_write(f->m, f->at, t, t, true, f->tmp.p, (int)f->tmp.len);
        }
    } else if (fmt == 2 || fmt == 14) {
        if (f->at < 0) f->at = esmux_add(f->m, CODEC_MPA, NULL);
        int64_t t = flv_time(f, ts);
        esmux_write(f->m, f->at, t, t, true, d + 1, n - 1);
    }
}

/* ------------------------------------------------------------------ out */

struct flv_out {
    tsdemux *d;
    flv_tag_cb cb; void *ctx;
    int gen, vt, at;
    vparam v; bool v_sent;
    aframe a; bool a_sent;
    int64_t base; bool started;
    buf_t tmp;
    char problem[96];
};

static void put_header(flv_out *f, bool video, flv_tag_cb cb, void *ctx, uint32_t ts)
{
    buf_t b = { 0 };
    if (video) {
        if (f->v.codec == CODEC_HEVC) { buf_u8(&b, 0x90); buf_puts(&b, "hvc1"); }
        else { buf_u8(&b, 0x17); buf_be32(&b, 0); }
        vparam_config(&f->v, &b);
    } else {
        uint8_t asc[2];
        aac_asc(&f->a, asc);
        buf_u8(&b, 0xAF); buf_u8(&b, 0);
        buf_put(&b, asc, 2);
    }
    cb(ctx, video ? FLV_VIDEO : FLV_AUDIO, ts, true, video, b.p, (int)b.len);
    buf_free(&b);
}

static void pick(flv_out *f)
{
    const es_track *t;
    int n = tsdemux_tracks(f->d, &t);
    f->vt = f->at = -1;
    f->problem[0] = 0;
    for (int i = 0; i < n; i++) {
        if (f->vt < 0 && (t[i].codec == CODEC_H264 || t[i].codec == CODEC_HEVC)) f->vt = i;
        else if (f->at < 0 && (t[i].codec == CODEC_AAC || (t[i].codec == CODEC_MPA))) f->at = i;
    }
    for (int i = 0; i < n && !f->problem[0]; i++) {
        if (t[i].kind == ES_VIDEO && f->vt < 0) snprintf(f->problem, sizeof f->problem, "RTMP carries H.264 and HEVC video only");
        if (t[i].kind == ES_AUDIO && f->at < 0) snprintf(f->problem, sizeof f->problem, "RTMP carries AAC and MP3 audio only");
    }
    vparam_free(&f->v);
    f->v.codec = f->vt >= 0 ? t[f->vt].codec : 0;
    f->v_sent = f->a_sent = false;
}

static void on_frame(void *ctx, const es_frame *e)
{
    flv_out *f = ctx;
    if (tsdemux_generation(f->d) != f->gen) { f->gen = tsdemux_generation(f->d); pick(f); }
    if (e->track == f->vt) {
        vparam_scan(&f->v, e->data, e->len);
        if (!f->v.ready) return;
        if (!f->started) { if (!e->key) return; f->started = true; f->base = e->dts; }
        if (e->dts < f->base) return;
        uint32_t ts = (uint32_t)((e->dts - f->base) / 90);
        if (f->v.changed || !f->v_sent) {
            if (!e->key) return;
            f->v.changed = false; f->v_sent = true;
            put_header(f, true, f->cb, f->ctx, ts);
        }
        int cts = (int)((e->pts - e->dts) / 90);
        f->tmp.len = 0;
        if (e->codec == CODEC_HEVC) { buf_u8(&f->tmp, e->key ? 0x91 : 0xA1); buf_puts(&f->tmp, "hvc1"); }
        else { buf_u8(&f->tmp, e->key ? 0x17 : 0x27); buf_u8(&f->tmp, 1); }
        buf_be24(&f->tmp, (unsigned)cts & 0xffffff);
        annexb_to_len(e->data, e->len, true, e->codec, &f->tmp);
        f->cb(f->ctx, FLV_VIDEO, ts, false, e->key, f->tmp.p, (int)f->tmp.len);
    } else if (e->track == f->at) {
        if (!f->started) { if (f->vt >= 0) return; f->started = true; f->base = e->dts; }
        if (e->dts < f->base) return;
        uint32_t ts = (uint32_t)((e->dts - f->base) / 90);
        f->tmp.len = 0;
        if (e->codec == CODEC_AAC) {
            if (!f->a_sent || e->af->rate_idx != f->a.rate_idx || e->af->channels != f->a.channels || e->af->aot != f->a.aot) {
                f->a = *e->af; f->a_sent = true;
                put_header(f, false, f->cb, f->ctx, ts);
            }
            buf_u8(&f->tmp, 0xAF); buf_u8(&f->tmp, 1);
            buf_put(&f->tmp, e->data + e->af->hdr, (size_t)(e->len - e->af->hdr));
        } else {
            if (e->af->aot != 3) { snprintf(f->problem, sizeof f->problem, "RTMP does not carry MPEG audio layer %d", e->af->aot); return; }
            buf_u8(&f->tmp, 0x2F);
            buf_put(&f->tmp, e->data, (size_t)e->len);
        }
        f->cb(f->ctx, FLV_AUDIO, ts, false, true, f->tmp.p, (int)f->tmp.len);
    }
}

flv_out *flv_out_new(int sid, flv_tag_cb cb, void *ctx)
{
    flv_out *f = x_calloc(1, sizeof *f);
    f->cb = cb; f->ctx = ctx; f->vt = f->at = -1;
    f->d = tsdemux_new(sid, on_frame, f);
    return f;
}
void flv_out_free(flv_out *f) { if (!f) return; tsdemux_free(f->d); vparam_free(&f->v); buf_free(&f->tmp); free(f); }
void flv_out_ts(flv_out *f, const uint8_t *p) { tsdemux_push(f->d, p); }
const char *flv_out_problem(const flv_out *f) { return f->problem[0] ? f->problem : NULL; }

void flv_out_headers(flv_out *f, flv_tag_cb cb, void *ctx)
{
    if (f->v_sent) put_header(f, true, cb, ctx, 0);
    if (f->a_sent) put_header(f, false, cb, ctx, 0);
}
