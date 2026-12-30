/* The parts of the engine and how they hang together.
 *
 *   source threads -> timeline -> probe -> descrambler -> ring of the input
 *   ring -> output (remultiplexer, in a worker thread) -> scrambler -> sinks
 *
 * Every packet in a ring carries the time at which it belongs into the stream, in
 * 27 MHz ticks of the monotonic clock. An output sends it "delay" later. */
#ifndef TSR_CORE_H
#define TSR_CORE_H
#include "../crypto/scramble.h"
#include "../net/fan.h"
#include "../net/http.h"
#include "../net/rtmp.h"
#include "../net/rtp.h"
#include "../net/rtsp.h"
#include "../ts/probe.h"
#include "config.h"

typedef struct engine engine;
typedef struct input input;
typedef struct output output;

/* ---------------------------------------------------------------- ring */
enum { SF_PCR = 1, SF_DISC = 2 };
typedef struct {
    int64_t t;          /* time of the packet */
    int64_t pcr_t;      /* SF_PCR: exact time of the PCR, free of jitter */
    uint32_t flags;
    uint8_t d[TS_SIZE];
} slot;
typedef struct { volatile int refs; uint32_t mask; volatile int64_t wr; slot *s; } ring;
ring *ring_new(int packets);
ring *ring_ref(ring *r);
void ring_unref(ring *r);

/* ------------------------------------------------------------ timeline */
/* Gives every packet its time. Live: the clock of the sender is recovered from
 * the arrival of the PCRs. Paced: data comes in bursts, the PCRs say when to play. */
typedef struct { uint8_t d[TS_SIZE]; int64_t arrival, t, pcr_t; uint32_t flags; } tpkt;
typedef struct timeline timeline;
typedef void (*timeline_cb)(void *ctx, tpkt *p, int n);
timeline *timeline_new(bool paced, timeline_cb cb, void *ctx);
void timeline_free(timeline *t);
void timeline_push(timeline *t, const uint8_t *pkt, int64_t arrival);
void timeline_poll(timeline *t, int64_t now);         /* when nothing arrives */
void timeline_restart(timeline *t);
int64_t timeline_last(const timeline *t);             /* time of the last packet given out */
double timeline_jitter_ms(const timeline *t);
double timeline_drift_ppm(const timeline *t);

/* --------------------------------------------------------------- source */
enum { SRC_IDLE, SRC_CONNECTING, SRC_RUNNING, SRC_ERROR };
typedef struct source source;
struct source {
    engine *e; input *in; int idx;
    const source_cfg *cfg; int type;
    thr_t th; bool started;
    volatile int stop;
    mutex_t m;                       /* guards what follows up to the probe */
    int state; char info[256];
    probe *pr;
    rtp_stats rtp;
    volatile int64_t last_pkt;       /* arrival of the last packet, monotonic */
    int64_t line_t; double jitter_ms, drift_ppm;  /* from the timeline */
    int64_t bytes, connects;
    volatile int pkt_size;
    timeline *tl;
    bool paced, disc;
    int64_t ok_since;
    /* framing, used by the feeding thread only */
    uint8_t part[408]; int npart; bool sync; int bad;
    /* descrambling keys by PID */
    scr_key **key_e, **key_o; uint8_t pid_key[8192]; int64_t key_gen; bool has_keys;
    /* queue of paced sources */
    struct pq *q;
    mutex_t ing_m; bool ingesting;   /* a publisher on the RTMP server */
};
void source_start(source *s);
void source_stop(source *s);
void source_state(source *s, int state, const char *fmt, ...) PRINTF_FMT(3, 4);
void source_bytes(source *s, const uint8_t *d, int n, int64_t arrival);  /* live */
void source_queue(source *s, const uint8_t *d, size_t n);                /* paced; waits when full */
void source_queue_disc(source *s);
size_t source_backlog(source *s);                                        /* bytes in the queue */
bool source_sleep(source *s, int ms);                                    /* false: stop */
void src_hls(source *s);
void src_dash(source *s);
/* a publisher on the RTMP server */
void *source_rtmp_attach(source *s, const char *peer);
bool source_rtmp_tag(void *h, int type, uint32_t ts, const uint8_t *d, int n);  /* false: the source has gone */
void source_rtmp_detach(void *h);

struct input {
    engine *e;
    volatile int refs;
    input_cfg cfg;
    json *cfg_json;
    mutex_t ctl; bool closed;        /* starting, stopping and switching of sources */
    mutex_t m;                       /* the active source and writing into the ring */
    ring *r;
    source *src; int nsrc;
    volatile int active;
    int64_t lost_at, better_since, switches;
    bool alarm;
    volatile int64_t gen;            /* changes with the tables of the active source */
};
input *input_new(engine *e, input_cfg *cfg, json *j, ring *keep);   /* takes both */
void input_close(input *i);
void input_unref(input *i);
void input_tick(input *i, int64_t now);
ts_info *input_info(input *i);       /* reference */
bool input_switch(input *i, int src, const char *why);
json *input_status(input *i, bool detail);
json *input_tables(input *i);
bool input_sections(input *i, int pid, int table, buf_t *out);
void input_reset(input *i);          /* counters */
bool input_receiving(input *i);

/* ----------------------------------------------------------------- EPG */
typedef struct { int id, dur, running, free_ca; int64_t start; uint8_t *desc; int dlen; } epg_event;
typedef struct { epg_event *e; int n; int64_t gen; epg_event pf[2]; bool has_pf; } epg_list;
typedef struct epg epg;
epg *epg_new(void);
void epg_free(epg *g);
void epg_section(epg *g, const char *input, const uint8_t *s, int len);        /* EIT of an input */
int64_t epg_gen(epg *g, const char *key);
void epg_key_input(char *out, size_t cap, const char *input, int sid);
void epg_key_channel(char *out, size_t cap, const char *channel);
bool epg_copy(epg *g, const char *key, int64_t from, int64_t to, epg_list *out);
void epg_list_free(epg_list *l);
void epg_expire(epg *g);
int epg_import_xmltv(epg *g, const char *text, size_t n, char *err, size_t cap); /* events, -1 */
json *epg_channels(epg *g);
json *epg_events_json(epg *g, const char *key, int64_t from, int64_t to);
bool epg_put_event(epg *g, const char *channel, const json *ev, char *err, size_t cap);
bool epg_del_event(epg *g, const char *channel, int id);
bool epg_del_channel(epg *g, const char *channel);
json *epg_save(epg *g);
void epg_load(epg *g, const json *j);
bool epg_dirty(epg *g);              /* own events changed since the last call */

/* ------------------------------------------------- tables of an output */
/* One entry of the carousel: packets of one or more sections of a PID. */
typedef struct {
    uint64_t key;
    int pid, lane;                   /* lane 0: PSI and SI, 1: EIT */
    buf_t pk; int n, pos;
    int64_t interval, due, not_before;
    int live;                        /* 1 TDT, 2 TOT: made at the moment of sending */
    bool mark;
} item;
typedef struct { item *it; int n, cap; int cur[2]; int64_t next_t[2], first[2]; int last_pid[2]; int64_t space; } carousel;
void car_free(carousel *c);
/* Replaces or adds; keeps the rhythm of an entry that exists. */
item *car_put(carousel *c, uint64_t key, int pid, int lane, int64_t interval_ms, int64_t now);
void car_mark(carousel *c);          /* before a rebuild ... */
void car_sweep(carousel *c);         /* ... and after it: removes what was not put again */
/* The packet to send at time t, or NULL. */
uint8_t *car_next(carousel *c, int64_t t, int *pid, const psi_cfg *tot);
int64_t car_due(const carousel *c);

/* -------------------------------------------------------------- output */
typedef struct sink sink;
typedef struct { uint16_t next, out; int16_t svc; uint8_t fl, cc_in; bool have_cc; } mapent;
enum { MF_PCR = 1, MF_PCR_ONLY = 2, MF_SCRAMBLE = 4 };
typedef struct {
    input *in; ring *r; int64_t rd; int64_t gen; ts_info *info;
    uint16_t head[8192]; mapent *ent; int nent, cent;
    int pending;                     /* next entry for the packet at rd */
    int64_t lost;
} reader;
typedef struct { uint64_t key, svc; int kind, type, out; char lang[4]; bool used; } pidkeep;
typedef struct { uint64_t key, hash; int version; } verkeep;
typedef struct {
    const service_cfg *c;
    int rd; ts_info *info; const prog_info *pg;
    int sid, pmt_pid, pcr_out;
    scr_key *even, *odd; bool strip_ca;
    int64_t pcr_t, pcr_v;            /* time and value of the last PCR sent */
    char epg_key[300]; int64_t epg_gen, epg_t; int epg_day;
} svc;
struct output {
    engine *e;
    output_cfg cfg; json *cfg_json;
    mutex_t m;
    int worker;
    volatile int dirty;
    int64_t t_next, t_rem, t_last;   /* time of the next packet; remainder of the division */
    int64_t delay;
    reader *rd; int nrd;
    svc *sv; int nsv;
    pidkeep *keep; int nkeep;
    verkeep *ver; int nver;
    uint8_t cc[8192];
    carousel car;
    int64_t eit_t, si_t; uint64_t spool_hash; uint8_t drop[1024];
    uint8_t *batch; int64_t *bt; int nb, cb;
    scr_job *jobs; int nj, cj;
    sink **sk; int nsk;
    probe *pr;
    int64_t tick_t, late_drop, overflow_t, null_n, pkt_n, started;
    char problem[256];
    bool ovf;
};
output *output_new(engine *e, output_cfg *cfg, json *j, output *old);
void output_free(output *o);
void output_make(output *o, int64_t now);     /* fills the batch; the worker holds the lock */
void output_send(output *o, int64_t now);
void output_tick(output *o, int64_t now);
json *output_status(output *o, bool detail);
json *output_tables(output *o);
void output_plan(output *o, int64_t now);     /* tables and maps from the configuration */
void output_plan_free(output *o);
void output_epg(output *o, int64_t now);      /* EIT, spooled files; once a second */

/* ---------------------------------------------------------------- sink */
struct sink {
    engine *e; const char *owner;    /* id of the output */
    dest_cfg *c; int type; url_t u;
    void (*packets)(sink *s, const uint8_t *d, const int64_t *t, int n);
    void (*tick)(sink *s, int64_t now);
    void (*close)(sink *s);
    void (*status)(sink *s, json *o);
    mutex_t m; char state[200]; bool ok;
    int64_t bytes, errors;
    void *p;
};
sink *sink_new(engine *e, const char *owner, dest_cfg *c);
void sink_free(sink *s);
void sink_state(sink *s, bool ok, const char *fmt, ...) PRINTF_FMT(3, 4);
bool sink_hls_init(sink *s);
bool sink_dash_init(sink *s);

/* -------------------------------------------------------------- engine */
#define MAX_CHANNELS 128
typedef struct mfile { struct mfile *next; char *path; blk *b; char ctype[48]; bool live; } mfile;
struct engine {
    char *dir;                       /* data directory, or NULL: nothing is stored */
    mutex_t cfg_m;                   /* serialises changes of the configuration */
    mutex_t m;                       /* the lists below */
    system_cfg sys; json *sys_json;
    input *in[MAX_CHANNELS]; int nin;
    output *out[MAX_CHANNELS]; int nout;
    json *users;
    epg *g;
    cipher_mod *csa3; char csa3_err[256];
    struct { mutex_t m; output *o[MAX_CHANNELS]; int n; thr_t th; double load; volatile int permille; } *w; int nw;
    thr_t house; volatile int stop;
    /* files of HLS and DASH in memory */
    mutex_t files_m; mfile *files;
    /* fans by path for the RTSP and RTMP servers */
    struct { char path[256]; fan *f; int kind; } fans[MAX_CHANNELS * 4]; int nfans; mutex_t fans_m;
    rtsp_server *rtsp; rtmp_server *rtmp; http_server *web, *media;
    volatile int restart_web; bool serve_web;
    char *bind_override; int port_override;
    thr_t guide;                     /* loads and stores the programme guide */
    char web_err[256], media_err[256], rtsp_err[256], rtmp_err[256];     /* used by the housekeeper only ... */
    struct { bool running; char err[256]; } srv_rtsp, srv_rtmp, srv_media; /* ... and this copy by requests, under m */
    /* events */
    mutex_t ev_m; struct ev { int64_t seq, time; int level; char src[48]; char text[256]; } *ev; int64_t ev_seq;
    /* sessions */
    mutex_t ses_m; struct { char token[65]; char user[64]; char role[16]; int64_t seen; } ses[64];
    struct { char peer[64]; int n; int64_t t; } fails[64];
    int64_t started;
    uint8_t salt[16];                /* for the handles that stand for secrets */
};
#define EV_MAX 2000
void engine_event(engine *e, int level, const char *src, const char *fmt, ...) PRINTF_FMT(4, 5);
input *engine_input(engine *e, const char *id);   /* reference */
bool engine_fan_add(engine *e, int kind, const char *path, fan *f);  /* kind: DT_RTSP or DT_RTMP */
void engine_fan_del(engine *e, fan *f);
void engine_file_put(engine *e, const char *path, blk *b, const char *ctype, bool live);
void engine_file_del(engine *e, const char *path);
/* The interface for control: used by the web server and the desktop program. */
char *engine_api(engine *e, const char *role, const char *method, const char *path, const char *query, const char *body, size_t n, int *status, char ctype[64], size_t *len);
/* Changes of the configuration; the JSON is taken over on success. */
int engine_set_input(engine *e, json *j, const char *id, char *err, size_t cap);    /* id NULL: a new one; returns an HTTP status */
int engine_set_output(engine *e, json *j, const char *id, char *err, size_t cap);
int engine_set_system(engine *e, json *j, char *err, size_t cap);
int engine_del_input(engine *e, const char *id, char *err, size_t cap);
int engine_del_output(engine *e, const char *id, char *err, size_t cap);
json *engine_config(engine *e);
int engine_replace(engine *e, const json *cfg, char *err, size_t cap);
void engine_web(void *ctx, const http_req *rq, http_res *rs);
void engine_media(void *ctx, const http_req *rq, http_res *rs);
bool engine_save(engine *e);
bool engine_users_save(engine *e);
json *user_new(const char *name, const char *role, const char *password);
bool user_check(const json *u, const char *password);
scr_key *key_from_cfg(engine *e, int mode, const char *key, const char *id, const char *iv, int residue, char *err, size_t cap);
#endif
