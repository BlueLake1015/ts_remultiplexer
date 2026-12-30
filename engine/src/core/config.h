/* The configuration: C structures with a description that reads, checks and
 * writes them as JSON. */
#ifndef TSR_CONFIG_H
#define TSR_CONFIG_H
#include "../base/util.h"

typedef enum { CF_STR, CF_INT, CF_BOOL, CF_ENUM, CF_OBJ, CF_ARR, CF_INTS } cf_type;
typedef struct cf_schema cf_schema;
typedef struct {
    const char *name; cf_type type; size_t off;
    int def, min, max;
    const char *sdef;                 /* CF_STR; CF_ENUM: the names separated by '|' */
    const cf_schema *sub; size_t noff;
} cf_field;
struct cf_schema { size_t size; const cf_field *f; };

/* Fills obj, which needs no preparation. On an error obj is freed. */
bool cf_parse(const cf_schema *s, const json *j, void *obj, char *err, size_t cap);
json *cf_dump(const cf_schema *s, const void *obj);
json *cf_describe(const cf_schema *s);       /* for the documentation and the user interfaces */
void cf_free(const cf_schema *s, void *obj);

/* ---- inputs ---- */
enum { ST_AUTO, ST_UDP, ST_RTP, ST_RTSP, ST_RTMP, ST_HLS, ST_DASH, ST_HTTP, ST_FILE };
typedef struct {
    char *url; int type;
    char *iface, *user_agent, *headers;
    int transport; bool listen, verify;
    int jitter_ms, max_bandwidth;
} source_cfg;
enum { KM_NONE, KM_BISS1, KM_BISS2, KM_BISS2E, KM_CSA2, KM_CSA3, KM_CISSA, KM_AES };
typedef struct { int program, mode; char *even, *odd, *id, *iv; int residue; } descr_cfg;
enum { RED_HOT, RED_COLD };
typedef struct {
    char *id, *name; bool enabled;
    source_cfg *src; int nsrc;
    int standby, loss_ms; bool on_errors, revert; int revert_s;
    int buffer;                       /* packets */
    descr_cfg *des; int ndes;
} input_cfg;

/* ---- outputs ---- */
typedef struct { int pid; bool enabled; int *out; int nout; } stream_cfg;
enum { WHAT_ALL, WHAT_AV, WHAT_VIDEO, WHAT_AUDIO };
typedef struct { int mode; char *even, *odd, *id, *iv; int residue, period_s, what; } scr_cfg;
enum { EPG_INPUT, EPG_CHANNEL, EPG_OFF };
enum { CA_AUTO, CA_PASS, CA_STRIP };
typedef struct {
    bool enabled; char *input; int program;
    int sid; char *name, *provider; int type, pmt_pid, lcn;
    stream_cfg *streams; int nstreams; bool others;
    int epg; char *channel; int ca;
    scr_cfg scr;
} service_cfg;
typedef struct { char *input; int pid; int *out; int nout; } pidmap_cfg;
typedef struct { bool enabled; char *name; int pid, interval_ms; char *data, *file; } inject_cfg;
enum { TB_REGEN, TB_PASS, TB_OFF };
typedef struct {
    int pat_ms, pmt_ms;
    int sdt, sdt_ms, nit, nit_ms, eit, eit_pf_ms, eit_sched_ms, eit_days, tdt, tdt_ms, bat;
    char *si_input;                   /* where tables in passing mode come from */
    char *tot_country; int tot_offset_min;
} psi_cfg;
enum { DT_AUTO, DT_UDP, DT_RTP, DT_RTSP, DT_RTMP, DT_HLS, DT_DASH, DT_FILE };
typedef struct {
    bool enabled; char *url; int type;
    char *iface; int ttl, dscp, source_port; bool loop;
    int packet_size; bool rs; int per_datagram;
    bool listen, verify;
    char *dir; int segment_ms, segments, program;
} dest_cfg;
enum { MODE_REMUX, MODE_PASS };
enum { RATE_CBR, RATE_VBR };
typedef struct {
    char *id, *name; bool enabled;
    int mode; char *input; int *drop; int ndrop;     /* passing mode */
    int tsid, onid, nid; char *network, *nit_descriptors;
    int rate_mode, bitrate, delay_ms;
    bool pcr_restamp; int pcr_ms;
    service_cfg *svc; int nsvc;
    pidmap_cfg *pids; int npids;
    inject_cfg *inj; int ninj;
    char *spool_dir;
    psi_cfg psi;
    dest_cfg *dst; int ndst;
} output_cfg;

/* ---- system ---- */
typedef struct { char *url; int hours; } xmltv_cfg;
typedef struct {
    char *name;
    char *web_bind; int web_port; char *web_cert, *web_key;
    char *media_bind; int media_port, rtsp_port, rtmp_port;
    int log_level, workers;
    char *csa3_module;
    xmltv_cfg *xmltv; int nxmltv;
} system_cfg;

extern const cf_schema input_schema, output_schema, system_schema;

/* Checks that go beyond single values. */
bool input_check(input_cfg *c, char *err, size_t cap);
bool output_check(output_cfg *c, char *err, size_t cap);
int source_type(const source_cfg *s);
int dest_type(const dest_cfg *d);
const char *enum_name(const char *names, int v, char buf[32]);
extern const char source_types[], dest_types[], key_modes[];
bool id_valid(const char *s);
#endif
