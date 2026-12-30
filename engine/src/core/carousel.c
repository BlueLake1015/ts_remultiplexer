#include "core.h"
#include <stdlib.h>
#include <string.h>

/* The carousel of tables. Packets of one PID keep a distance of 1.6 ms, as the
 * transport buffer of a decoder empties at 1 Mbit/s for tables. */

#define SPACE (CLK27 * 16 / 10000)

void car_free(carousel *c) { for (int i = 0; i < c->n; i++) buf_free(&c->it[i].pk); free(c->it); memset(c, 0, sizeof *c); }

static void refresh(carousel *c, int lane)
{
    c->first[lane] = INT64_MAX;
    for (int i = 0; i < c->n; i++) if (c->it[i].lane == lane && c->it[i].n && c->it[i].due < c->first[lane]) c->first[lane] = c->it[i].due;
}

item *car_put(carousel *c, uint64_t key, int pid, int lane, int64_t ms, int64_t now)
{
    item *t = NULL;
    if (!c->n) c->cur[0] = c->cur[1] = -1;
    for (int i = 0; i < c->n; i++) if (c->it[i].key == key) { t = &c->it[i]; break; }
    if (!t) {
        if (c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 32; c->it = x_realloc(c->it, (size_t)c->cap * sizeof *c->it); }
        t = &c->it[c->n++];
        memset(t, 0, sizeof *t);
        t->key = key;
        t->due = now;
    }
    t->pid = pid; t->lane = lane; t->interval = MS27(ms);
    t->pk.len = 0;
    t->n = 0;
    t->live = 0;
    t->mark = false;
    c->first[lane] = 0; /* looked up anew at the next packet */
    return t;
}

void car_mark(carousel *c) { for (int i = 0; i < c->n; i++) c->it[i].mark = true; }

void car_sweep(carousel *c)
{
    int n = 0, cur[2] = { -1, -1 };
    for (int i = 0; i < c->n; i++) {
        item *t = &c->it[i];
        if (t->mark) { buf_free(&t->pk); continue; }
        t->n = (int)(t->pk.len / TS_SIZE);
        /* an entry on its way out goes on if it still has the same number of packets, else it begins again */
        for (int l = 0; l < 2; l++) if (c->cur[l] == i) { if (t->pos < t->n) cur[l] = n; else t->pos = 0; }
        if (n != i) c->it[n] = *t;
        n++;
    }
    c->n = n;
    c->cur[0] = cur[0]; c->cur[1] = cur[1];
    double load = 0;
    for (int i = 0; i < n; i++) if (c->it[i].lane == 1) load += (double)c->it[i].n * SPACE / (double)c->it[i].interval;
    c->space = load > 0.8 ? (int64_t)(SPACE * 0.8 / load) : SPACE; /* a large EIT needs more than 1 Mbit/s */
    refresh(c, 0);
    refresh(c, 1);
}

int64_t car_due(const carousel *c)
{
    int64_t d = INT64_MAX;
    if (!c->n) return d;
    for (int l = 0; l < 2; l++) {
        int64_t v = c->cur[l] >= 0 ? c->next_t[l] : c->first[l];
        if (v < d) d = v;
    }
    return d;
}

static void live_table(item *t, const psi_cfg *cf)
{
    uint8_t s[32];
    int64_t now = wall_ms() / 1000;
    t->pk.len = 0;
    if (t->live == 1) {
        s[0] = 0x70; s[1] = 0x70; s[2] = 5;
        si_time_put(s + 3, now);
        sec_packetize(&t->pk, PID_TDT, s, 8);
    } else {
        int off = abs(cf->tot_offset_min);
        s[0] = 0x73; s[1] = 0x70; s[2] = 7 + 15 + 4;
        si_time_put(s + 3, now);
        wr16(s + 8, 0xF000 | 15);
        s[10] = 0x58; s[11] = 13;
        for (int i = 0; i < 3; i++) s[12 + i] = (uint8_t)cf->tot_country[i];
        s[15] = (uint8_t)(0x02 | (cf->tot_offset_min < 0));
        s[16] = (uint8_t)bcd_enc(off / 60); s[17] = (uint8_t)bcd_enc(off % 60);
        si_time_put(s + 18, now + 31536000); /* no change of the offset is known */
        s[23] = s[16]; s[24] = s[17];
        wr32(s + 25, crc32_mpeg(s, 25));
        sec_packetize(&t->pk, PID_TDT, s, 29);
    }
    t->n = (int)(t->pk.len / TS_SIZE);
}

uint8_t *car_next(carousel *c, int64_t now, int *pid, const psi_cfg *cf)
{
    if (!c->n) return NULL;
    for (int l = 0; l < 2; l++) {
        if (c->cur[l] < 0) {
            if (c->first[l] > now) continue;
            int best = -1;
            for (int i = 0; i < c->n; i++) if (c->it[i].lane == l && c->it[i].n && c->it[i].due <= now && (best < 0 || c->it[i].due < c->it[best].due)) best = i;
            if (best < 0) { refresh(c, l); continue; }
            item *t = &c->it[best];
            if (t->pid == c->last_pid[l] && now < c->next_t[l]) continue;
            if (t->live) live_table(t, cf);
            t->pos = 0;
            c->cur[l] = best;
        } else if (now < c->next_t[l]) continue;
        item *t = &c->it[c->cur[l]];
        uint8_t *p = t->pk.p + (size_t)t->pos * TS_SIZE;
        *pid = t->pid;
        c->last_pid[l] = t->pid;
        c->next_t[l] = now + (l ? c->space : SPACE);
        if (++t->pos >= t->n) {
            t->pos = 0;
            t->due += t->interval;
            if (t->due <= now) t->due = now + t->interval;
            c->cur[l] = -1;
            refresh(c, l);
        }
        return p;
    }
    return NULL;
}
