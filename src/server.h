#ifndef YANOGAWA_SERVER_H
#define YANOGAWA_SERVER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

typedef struct {
  const char *listen_addr;    /* e.g. "http://127.0.0.1:3000" */
  const char *lua_dir;        /* e.g. "./lua" */
  const char *web_dir;        /* e.g. "./web" (optional static console UI) */
  const char *webhook_secret; /* GitHub HMAC-SHA256 webhook secret */
  const char *ui_token;       /* Optional Console UI login / bearer token */
  const char *config_path;    /* yanogawa.json re-read on SIGHUP, or NULL */
  int workers;                /* worker thread count (1..16, default 4) */
  bool allow_unsigned;        /* allow empty secrets only for local dev/tests */
} YgServerOpts;

/* Run the HTTP webhook + console server and worker pool until SIGINT/SIGTERM.
 * SIGHUP re-reads config_path and swaps webhook_secret / ui_token in place.
 * Returns 0 on clean shutdown, non-zero on startup error. */
int yg_server_run(const YgServerOpts *opts);

#ifdef __cplusplus
}
#endif

#endif
