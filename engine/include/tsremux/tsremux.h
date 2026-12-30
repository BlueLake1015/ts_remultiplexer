/* tsremux: an MPEG-2 transport stream remultiplexer as a library.
 *
 * The engine is controlled by requests with JSON bodies, the same that the web
 * server of the service takes under /api (see docs/API.md). */
#ifndef TSREMUX_H
#define TSREMUX_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct engine tsr_engine;

typedef struct {
    const char *data_dir;   /* configuration, users and guide are kept here; created when missing */
    int serve_web;          /* 1: administration over HTTP; 0: only tsr_request */
    int log_stderr;         /* 1: messages also go to the standard error output */
    /* Override the settings for this run when not NULL or 0. */
    const char *web_bind;
    int web_port;
} tsr_options;

/* Loads the configuration and starts all channels. NULL and a message on failure. */
tsr_engine *tsr_open(const tsr_options *opt, char *err, size_t err_size);
void tsr_close(tsr_engine *e);

/* Carries out a request, for example "GET", "/api/status", with the rights of an
 * administrator. query and body may be NULL. Returns the answer (JSON unless the
 * path says otherwise), zero-terminated, to be released with tsr_free. Safe from any thread. */
char *tsr_request(tsr_engine *e, const char *method, const char *path, const char *query,
                  const char *body, size_t body_size, int *status, size_t *answer_size);
void tsr_free(void *p);

/* Sets the password of a user and creates an administrator when the user is new.
 * For use while the service is not running. */
int tsr_set_password(const char *data_dir, const char *user, const char *password, char *err, size_t err_size);

const char *tsr_version(void);

#ifdef __cplusplus
}
#endif
#endif
