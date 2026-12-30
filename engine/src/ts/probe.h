/* Reads the PSI/SI of a transport stream and measures it by ETSI TR 101 290.
 * Inputs and outputs both have one. Not thread-safe: the owner locks. */
#ifndef TSR_PROBE_H
#define TSR_PROBE_H

#include "ts.h"

typedef struct { int pid, type; uint8_t *desc; int desc_len; es_desc d; } es_info;

typedef struct {
    int sid, pmt_pid, pcr_pid, pmt_version;
    bool has_pmt, has_sdt, scrambled;
    uint8_t *info; int info_len;              /* programme descriptors */
    es_info *es; int nes;
    int stype, eit_flags, running, free_ca;   /* from the SDT */
    uint8_t *sdt_desc; int sdt_desc_len;
    char *name, *provider;
} prog_info;

/* An immutable picture of the tables, shared by reference. */
typedef struct {
    volatile int refs;
    int64_t gen;
    bool has_pat;
    int tsid, onid, nid, nit_pid;
    char *network;
    prog_info *progs; int nprogs;
    uint8_t *cat; int cat_len;                /* descriptors of the CAT */
} ts_info;

ts_info *ts_info_ref(ts_info *i);
void ts_info_unref(ts_info *i);
const prog_info *ts_info_prog(const ts_info *i, int sid); /* sid 0: the first one with a PMT */

enum {
    /* first priority */
    TR_SYNC_LOSS, TR_SYNC_BYTE, TR_PAT, TR_CC, TR_PMT, TR_PID,
    /* second priority */
    TR_TRANSPORT, TR_CRC, TR_PCR_REP, TR_PCR_DISC, TR_PCR_ACC, TR_PTS, TR_CAT,
    /* third priority */
    TR_NIT_ACTUAL, TR_NIT_OTHER, TR_SI_REP, TR_BUFFER, TR_UNREF, TR_SDT_ACTUAL, TR_SDT_OTHER,
    TR_EIT_ACTUAL, TR_EIT_OTHER, TR_EIT_PF, TR_RST, TR_TDT, TR_EMPTY_BUFFER, TR_DATA_DELAY,
    TR_COUNT
};
typedef struct { const char *no, *name; int prio; } tr_def;
extern const tr_def tr_defs[TR_COUNT];

typedef struct probe probe;
typedef struct {
    void *ctx;
    void (*section)(void *ctx, int pid, const uint8_t *sec, int len);              /* every valid section */
    void (*alarm)(void *ctx, int indicator, bool raised, const char *detail);
    void (*tables)(void *ctx);                                                     /* the picture changed */
} probe_cb;

probe *probe_new(const probe_cb *cb);
void probe_free(probe *p);
void probe_reset(probe *p);            /* new stream: forgets everything but the counters */
void probe_reset_counters(probe *p);
/* The time is that of the stream in 27 MHz ticks of now27(). */
void probe_packet(probe *p, const uint8_t *pkt, int64_t t);
void probe_sync(probe *p, bool lost, int bad_bytes, int64_t t);
void probe_tick(probe *p, int64_t now);
ts_info *probe_info(probe *p);         /* a reference, never NULL */
double probe_bitrate(const probe *p);  /* bit/s with 188-byte packets */
double probe_null_share(const probe *p);
uint64_t probe_cc_errors(const probe *p);
bool probe_prio1(const probe *p);      /* an error of the first priority is active */
int probe_active(const probe *p, int prio);
void probe_json_tr(const probe *p, json *o);
void probe_json_programs(const probe *p, json *o);
void probe_json_pids(const probe *p, json *o);
void probe_json_tables(const probe *p, json *o);
/* Raw sections of a PID (-1: all) one after another. */
void probe_raw_sections(const probe *p, int pid, int table_id, buf_t *out);

/* One section, decoded. */
json *psi_section_json(int pid, const uint8_t *s, int len);
json *psi_descriptors_json(const uint8_t *d, int n);

#endif
