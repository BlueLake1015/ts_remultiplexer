#include "core.h"
#include <stdlib.h>
#include <string.h>

/* Events by service: those an input carries in its EIT, and those of XMLTV files
 * or entered by hand ("channels"). */

typedef struct { char *key, *name; bool own; epg_list l; int64_t pf_t[2]; uint32_t *crc; } chan; /* crc: sections seen, by table and number */
struct epg { mutex_t m; chan *c; int n, cap; int64_t gen; bool dirty; };

epg *epg_new(void) { epg *g = x_calloc(1, sizeof *g); mtx_init(&g->m); return g; }

static void ev_clear(epg_event *e) { free(e->desc); memset(e, 0, sizeof *e); }
void epg_list_free(epg_list *l) { for (int i = 0; i < l->n; i++) free(l->e[i].desc); free(l->e); ev_clear(&l->pf[0]); ev_clear(&l->pf[1]); memset(l, 0, sizeof *l); }

void epg_free(epg *g)
{
    if (!g) return;
    for (int i = 0; i < g->n; i++) { free(g->c[i].key); free(g->c[i].name); free(g->c[i].crc); epg_list_free(&g->c[i].l); }
    free(g->c);
    mtx_free(&g->m);
    free(g);
}

void epg_key_input(char *o, size_t cap, const char *input, int sid) { snprintf(o, cap, "in:%s:%d", input, sid); }
void epg_key_channel(char *o, size_t cap, const char *ch) { snprintf(o, cap, "ch:%s", ch); }

static chan *find(epg *g, const char *key, bool create)
{
    for (int i = 0; i < g->n; i++) if (!strcmp(g->c[i].key, key)) return &g->c[i];
    if (!create || g->n >= 8192) return NULL;
    if (g->n == g->cap) { g->cap = g->cap ? g->cap * 2 : 64; g->c = x_realloc(g->c, (size_t)g->cap * sizeof *g->c); }
    chan *c = &g->c[g->n++];
    memset(c, 0, sizeof *c);
    c->key = x_strdup(key);
    c->name = x_strdup("");
    c->own = !strncmp(key, "ch:", 3);
    return c;
}

static bool same(const epg_event *a, const epg_event *b)
{
    return a->id == b->id && a->start == b->start && a->dur == b->dur && a->running == b->running && a->free_ca == b->free_ca
        && a->dlen == b->dlen && (!a->dlen || !memcmp(a->desc, b->desc, (size_t)a->dlen));
}
static epg_event ev_dup(const epg_event *e) { epg_event r = *e; r.desc = x_malloc((size_t)e->dlen + 1); if (e->dlen) memcpy(r.desc, e->desc, (size_t)e->dlen); return r; }

/* Puts an event into the list by time; one with the same id or in the same place gives way. */
static bool put(chan *c, const epg_event *e)
{
    epg_list *l = &c->l;
    int o = 0;
    for (int i = 0; i < l->n; i++) if (same(&l->e[i], e)) return false;
    for (int i = 0; i < l->n; i++) {
        epg_event *x = &l->e[i];
        bool overlap = x->start < e->start + e->dur && e->start < x->start + x->dur;
        if (x->id == e->id || x->start == e->start || overlap) { ev_clear(x); continue; }
        if (o != i) l->e[o] = *x;
        o++;
    }
    l->n = o;
    if (l->n >= 20000) return false;
    l->e = x_realloc(l->e, (size_t)(l->n + 1) * sizeof *l->e);
    int at = l->n;
    while (at > 0 && l->e[at - 1].start > e->start) at--;
    memmove(l->e + at + 1, l->e + at, (size_t)(l->n - at) * sizeof *l->e);
    l->e[at] = ev_dup(e);
    l->n++;
    return true;
}

void epg_section(epg *g, const char *input, const uint8_t *s, int len)
{
    int tid = s[0];
    if ((tid != 0x4E && (tid < 0x50 || tid > 0x5F)) || len < 18 || !(s[5] & 1)) return;
    char key[96];
    epg_key_input(key, sizeof key, input, (int)rd16(s + 3));
    mtx_lock(&g->m);
    chan *c = find(g, key, true);
    int pf = tid == 0x4E && s[6] < 2 ? s[6] : -1;
    if (c && !c->crc) c->crc = x_calloc(17 * 256, sizeof *c->crc);
    uint32_t *seen = c ? &c->crc[(tid == 0x4E ? 16 : tid - 0x50) * 256 + s[6]] : NULL;
    if (c && *seen == rd32(s + len - 4)) { if (pf >= 0) c->pf_t[pf] = now_ms(); }
    else if (c) {
        bool ch = false;
        *seen = rd32(s + len - 4);
        for (int o = 14; o + 12 <= len - 4;) {
            int dl = (int)rd16(s + o + 10) & 0xfff;
            if (o + 12 + dl > len - 4) break;
            epg_event e = { (int)rd16(s + o), bcd_dec(s[o + 7]) * 3600 + bcd_dec(s[o + 8]) * 60 + bcd_dec(s[o + 9]), s[o + 10] >> 5, s[o + 10] >> 4 & 1,
                            si_time_parse(s + o + 2), (uint8_t *)s + o + 12, dl };
            if (pf >= 0) {
                if (!same(&c->l.pf[pf], &e)) { ev_clear(&c->l.pf[pf]); c->l.pf[pf] = ev_dup(&e); ch = true; }
                c->pf_t[pf] = now_ms();
                pf = -1;
            } else if (e.start > 0 && e.dur > 0) ch = put(c, &e) || ch;
            o += 12 + dl;
        }
        if (pf >= 0) { c->pf_t[pf] = now_ms(); if (c->l.pf[pf].id || c->l.pf[pf].dlen) { ev_clear(&c->l.pf[pf]); ch = true; } } /* an empty section */
        if (ch) c->l.gen = ++g->gen;
    }
    mtx_unlock(&g->m);
}

int64_t epg_gen(epg *g, const char *key)
{
    mtx_lock(&g->m);
    chan *c = find(g, key, false);
    int64_t v = c ? c->l.gen : 0;
    mtx_unlock(&g->m);
    return v;
}

bool epg_copy(epg *g, const char *key, int64_t from, int64_t to, epg_list *o)
{
    memset(o, 0, sizeof *o);
    mtx_lock(&g->m);
    chan *c = find(g, key, false);
    if (c) {
        o->e = x_malloc(sizeof *o->e * (size_t)(c->l.n + 1));
        for (int i = 0; i < c->l.n; i++) if (c->l.e[i].start + c->l.e[i].dur > from && c->l.e[i].start < to) o->e[o->n++] = ev_dup(&c->l.e[i]);
        o->gen = c->l.gen;
        /* what the input says about present and following counts while it is fresh */
        if (!c->own && now_ms() - c->pf_t[0] < 15000 && c->pf_t[0]) {
            o->has_pf = true;
            for (int i = 0; i < 2; i++) if (c->l.pf[i].desc) o->pf[i] = ev_dup(&c->l.pf[i]);
        }
    }
    mtx_unlock(&g->m);
    return c != NULL;
}

void epg_expire(epg *g)
{
    int64_t now = wall_ms() / 1000;
    mtx_lock(&g->m);
    for (int k = 0; k < g->n; k++) {
        epg_list *l = &g->c[k].l;
        int n = 0;
        while (n < l->n && l->e[n].start + l->e[n].dur < now - 3 * 3600) free(l->e[n++].desc);
        if (n) { memmove(l->e, l->e + n, (size_t)(l->n - n) * sizeof *l->e); l->n -= n; if (g->c[k].own) g->dirty = true; }
    }
    mtx_unlock(&g->m);
}

/* ------------------------------------------------- events from people */

static const char *str_or(const char *a, const char *b) { return a && *a ? a : b; }

static void put_desc(buf_t *b, int tag, const uint8_t *d, int n) { buf_u8(b, (unsigned)tag); buf_u8(b, (unsigned)n); buf_put(b, d, (size_t)n); }

/* Cuts UTF-8 text into pieces of at most max bytes without splitting a character. */
static int piece(const char *s, int max)
{
    int n = (int)strlen(s);
    if (n <= max) return n;
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

static void describe(buf_t *b, const char *lang, const char *title, const char *sub, const char *text, int genre, int age)
{
    uint8_t d[256];
    char l[4];
    x_strlcpy(l, strlen(str_or(lang, "")) == 3 ? lang : "und", 4);
    int n = 3, k;
    memcpy(d, l, 3);
    k = dvb_put_text(d + 4, 110, title); d[3] = (uint8_t)k; n = 4 + k;
    k = dvb_put_text(d + n + 1, 250 - n, str_or(sub, "")); d[n] = (uint8_t)k; n += 1 + k;
    put_desc(b, 0x4D, d, n);
    if (text && *text) {
        int total = 0, no = 0;
        for (const char *p = text; *p && total < 16; total++) p += piece(p, 240);
        for (const char *p = text; no < total; no++) {
            int m = piece(p, 240);
            char *t = x_strndup(p, (size_t)m);
            d[0] = (uint8_t)(no << 4 | (total - 1));
            memcpy(d + 1, l, 3);
            d[4] = 0;
            k = dvb_put_text(d + 6, 249, t);
            d[5] = (uint8_t)k;
            put_desc(b, 0x4E, d, 6 + k);
            free(t);
            p += m;
        }
    }
    if (genre > 0) { d[0] = (uint8_t)genre; d[1] = 0; put_desc(b, 0x54, d, 2); }
    if (age >= 4 && age <= 18) { /* by country; that of the language is the best guess */
        for (int i = 0; i < 3; i++) d[i] = (uint8_t)(!strcmp(l, "eng") ? "GBR"[i] : l[i] & ~32);
        d[3] = (uint8_t)(age - 3);
        put_desc(b, 0x55, d, 4);
    }
}

static int event_id(int64_t start) { int v = (int)(start / 60 % 65535); return v + 1; } /* stable for a start time */

static int genre_of(const char *s)
{
    static const struct { const char *w; int g; } k[] = {
        { "movie", 0x10 }, { "film", 0x10 }, { "drama", 0x15 }, { "news", 0x20 }, { "documentary", 0x23 }, { "discussion", 0x24 }, { "show", 0x30 }, { "game", 0x31 },
        { "sport", 0x40 }, { "football", 0x43 }, { "child", 0x50 }, { "kid", 0x50 }, { "music", 0x60 }, { "art", 0x70 }, { "culture", 0x70 },
        { "social", 0x80 }, { "education", 0x90 }, { "science", 0x90 }, { "nature", 0x91 }, { "travel", 0xA1 }, { "cook", 0xA5 } };
    char t[64];
    x_strlcpy(t, s, sizeof t);
    for (char *p = t; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    for (int i = 0; i < ARRAY_LEN(k); i++) if (strstr(t, k[i].w)) return k[i].g;
    return 0;
}

int epg_import_xmltv(epg *g, const char *text, size_t n, char *err, size_t cap)
{
    xnode *x = x_parse(text, n);
    if (!x || strcmp(x->name, "tv")) { snprintf(err, cap, "not an XMLTV file"); x_node_free(x); return -1; }
    int count = 0;
    int64_t now = wall_ms() / 1000;
    mtx_lock(&g->m);
    char key[300];
    for (xnode *c = x_child(x, "channel"); c; c = x_next(c, "channel")) {
        const char *id = x_attr(c, "id");
        xnode *dn = x_child(c, "display-name");
        if (!id) continue;
        epg_key_channel(key, sizeof key, id);
        chan *h = find(g, key, true);
        if (h && dn && dn->text) { free(h->name); h->name = x_strdup(dn->text); }
    }
    for (xnode *p = x_child(x, "programme"); p; p = x_next(p, "programme")) {
        const char *id = x_attr(p, "channel");
        int64_t a = time_parse(x_attr(p, "start")), z = time_parse(x_attr(p, "stop"));
        xnode *t = x_child(p, "title"), *st = x_child(p, "sub-title"), *ds = x_child(p, "desc"), *cat = x_child(p, "category"), *rt = x_child(p, "rating");
        if (!id || a < 0 || !t || !t->text) continue;
        if (z < 0) { xnode *nx = x_next(p, "programme"); if (nx && !strcmp(str_or(x_attr(nx, "channel"), ""), id)) z = time_parse(x_attr(nx, "start")); }
        if (z <= a || z < now - 3 * 3600 || z - a > 86400) continue;
        epg_key_channel(key, sizeof key, id);
        chan *h = find(g, key, true);
        if (!h) continue;
        static const struct { const char *a, *b; } iso[] = { { "en","eng" },{ "de","deu" },{ "fr","fra" },{ "es","spa" },{ "it","ita" },{ "pt","por" },{ "nl","nld" },{ "pl","pol" },{ "ru","rus" },{ "tr","tur" },{ "ar","ara" },{ "sv","swe" },{ "da","dan" },{ "no","nor" },{ "fi","fin" },{ "cs","ces" },{ "hu","hun" },{ "el","ell" },{ "ro","ron" },{ "zh","zho" },{ "ja","jpn" },{ "ko","kor" },{ "uk","ukr" } };
        const char *lang = str_or(x_attr(t, "lang"), "und");
        for (int i = 0; i < ARRAY_LEN(iso); i++) if (!strncmp(lang, iso[i].a, 2) && (!lang[2] || lang[2] == '-' || lang[2] == '_')) { lang = iso[i].b; break; }
        int genre = 0, age = 0;
        for (; cat && !genre; cat = x_next(cat, "category")) if (cat->text) genre = genre_of(cat->text);
        xnode *rv = rt ? x_child(rt, "value") : NULL;
        if (rv && rv->text) age = atoi(rv->text);
        buf_t b = { 0 };
        describe(&b, lang, t->text, st ? st->text : NULL, ds ? ds->text : NULL, genre, age);
        epg_event e = { event_id(a), (int)(z - a), 0, 0, a, b.p, (int)b.len };
        if (put(h, &e)) h->l.gen = ++g->gen;
        count++;
        buf_free(&b);
    }
    g->dirty = true;
    mtx_unlock(&g->m);
    x_node_free(x);
    return count;
}

bool epg_put_event(epg *g, const char *channel, const json *j, char *err, size_t cap)
{
    int64_t a = time_parse(j_str(j, "start", NULL));
    int dur = (int)j_int(j, "duration", 0);
    const char *title = j_str(j, "title", "");
    if (a < 0 || dur < 1 || dur > 86400 || !*title || !*channel || strlen(channel) > 200) { snprintf(err, cap, "an event needs a channel, a start (ISO 8601), a duration in seconds up to 86400, and a title"); return false; }
    buf_t b = { 0 };
    describe(&b, j_str(j, "lang", "und"), title, j_str(j, "subtitle", ""), j_str(j, "description", ""), (int)j_int(j, "genre", 0) & 255, (int)j_int(j, "age", 0));
    epg_event e = { (int)j_int(j, "id", event_id(a)) & 0xffff, dur, 0, 0, a, b.p, (int)b.len };
    char key[300];
    epg_key_channel(key, sizeof key, channel);
    mtx_lock(&g->m);
    chan *c = find(g, key, true);
    if (c && put(c, &e)) c->l.gen = ++g->gen;
    if (c && j_get(j, "channel_name")) { free(c->name); c->name = x_strdup(j_str(j, "channel_name", "")); }
    g->dirty = true;
    mtx_unlock(&g->m);
    buf_free(&b);
    return true;
}

bool epg_del_event(epg *g, const char *channel, int id)
{
    char key[300];
    bool ok = false;
    epg_key_channel(key, sizeof key, channel);
    mtx_lock(&g->m);
    chan *c = find(g, key, false);
    for (int i = 0; c && i < c->l.n; i++) if (c->l.e[i].id == id) {
        free(c->l.e[i].desc);
        memmove(c->l.e + i, c->l.e + i + 1, (size_t)(c->l.n - i - 1) * sizeof *c->l.e);
        c->l.n--;
        c->l.gen = ++g->gen;
        g->dirty = ok = true;
        break;
    }
    mtx_unlock(&g->m);
    return ok;
}

bool epg_del_channel(epg *g, const char *channel)
{
    char key[300];
    epg_key_channel(key, sizeof key, channel);
    mtx_lock(&g->m);
    chan *c = find(g, key, false);
    if (c) {
        free(c->key); free(c->name);
        epg_list_free(&c->l);
        int i = (int)(c - g->c);
        memmove(c, c + 1, (size_t)(g->n - i - 1) * sizeof *c);
        g->n--;
        g->gen++;
        g->dirty = true;
    }
    mtx_unlock(&g->m);
    return c != NULL;
}

/* ----------------------------------------------------------------- JSON */

static json *ev_json(const epg_event *e)
{
    json *o = j_new(J_OBJ);
    char t[32];
    j_seti(o, "id", e->id);
    time_format(e->start, t, sizeof t);
    j_sets(o, "start", t);
    j_seti(o, "duration", e->dur);
    buf_t text = { 0 };
    DESC_EACH(p, e->desc, e->dlen) {
        const uint8_t *b = p + 2;
        int l = p[1];
        if (p[0] == 0x4D && l >= 5 && 5 + b[3] <= l && 5 + b[3] + b[4 + b[3]] <= l && !j_get(o, "title")) {
            char lang[4] = { (char)b[0], (char)b[1], (char)b[2], 0 }, *s = dvb_text(b + 4, b[3]);
            j_sets(o, "lang", lang);
            j_sets(o, "title", s);
            free(s);
            s = dvb_text(b + 5 + b[3], b[4 + b[3]]);
            j_sets(o, "subtitle", s);
            free(s);
        } else if (p[0] == 0x4E && l >= 6) {
            int il = b[4];
            if (6 + il <= l && 6 + il + b[5 + il] <= l) { char *s = dvb_text(b + 6 + il, b[5 + il]); buf_puts(&text, s); free(s); }
        } else if (p[0] == 0x54 && l >= 2) j_seti(o, "genre", b[0]);
        else if (p[0] == 0x55 && l >= 4 && b[3] > 0 && b[3] < 16) j_seti(o, "age", b[3] + 3);
    }
    char *s = buf_str(&text);
    if (*s) j_sets(o, "description", s);
    free(s);
    return o;
}

json *epg_channels(epg *g)
{
    json *a = j_new(J_ARR);
    mtx_lock(&g->m);
    for (int i = 0; i < g->n; i++) {
        chan *c = &g->c[i];
        json *o = j_push(a, j_new(J_OBJ));
        j_sets(o, "key", c->key);
        j_sets(o, "source", c->own ? "channel" : "input");
        if (c->own) { j_sets(o, "channel", c->key + 3); j_sets(o, "name", c->name); }
        else {
            char *p = x_strdup(c->key + 3), *q = strrchr(p, ':');
            if (q) { *q++ = 0; j_sets(o, "input", p); j_seti(o, "sid", atoi(q)); }
            free(p);
        }
        j_seti(o, "events", c->l.n);
        if (c->l.n) {
            char t[32];
            time_format(c->l.e[0].start, t, sizeof t); j_sets(o, "first", t);
            time_format(c->l.e[c->l.n - 1].start + c->l.e[c->l.n - 1].dur, t, sizeof t); j_sets(o, "last", t);
        }
    }
    mtx_unlock(&g->m);
    return a;
}

json *epg_events_json(epg *g, const char *key, int64_t from, int64_t to)
{
    epg_list l;
    json *a = j_new(J_ARR);
    epg_copy(g, key, from, to, &l);
    for (int i = 0; i < l.n; i++) j_push(a, ev_json(&l.e[i]));
    epg_list_free(&l);
    return a;
}

json *epg_save(epg *g)
{
    json *a = j_new(J_ARR);
    mtx_lock(&g->m);
    for (int i = 0; i < g->n; i++) {
        chan *c = &g->c[i];
        if (!c->own) continue;
        json *o = j_push(a, j_new(J_OBJ));
        j_sets(o, "channel", c->key + 3);
        j_sets(o, "name", c->name);
        json *v = j_set(o, "events", j_new(J_ARR));
        for (int k = 0; k < c->l.n; k++) {
            epg_event *e = &c->l.e[k];
            json *x = j_push(v, j_new(J_OBJ));
            char *h = x_malloc((size_t)e->dlen * 2 + 1);
            hex_encode(e->desc, (size_t)e->dlen, h);
            j_seti(x, "id", e->id); j_seti(x, "start", e->start); j_seti(x, "duration", e->dur); j_sets(x, "descriptors", h);
            free(h);
        }
    }
    mtx_unlock(&g->m);
    return a;
}

void epg_load(epg *g, const json *j)
{
    mtx_lock(&g->m);
    char key[300];
    J_EACH(o, j) {
        epg_key_channel(key, sizeof key, j_str(o, "channel", ""));
        chan *c = find(g, key, true);
        if (!c) break;
        free(c->name);
        c->name = x_strdup(j_str(o, "name", ""));
        J_EACH(x, j_get(o, "events")) {
            uint8_t *d = x_malloc(4096);
            int n = hex_decode(j_str(x, "descriptors", ""), d, 4096);
            epg_event e = { (int)j_int(x, "id", 1), (int)j_int(x, "duration", 0), 0, 0, j_int(x, "start", 0), d, TSR_MAX(n, 0) };
            if (e.dur > 0) put(c, &e);
            free(d);
        }
        c->l.gen = ++g->gen;
    }
    mtx_unlock(&g->m);
}

bool epg_dirty(epg *g) { mtx_lock(&g->m); bool d = g->dirty; g->dirty = false; mtx_unlock(&g->m); return d; }
