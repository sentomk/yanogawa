#ifndef YANOGAWA_SERVER_H
#define YANOGAWA_SERVER_H

#include <stdbool.h>

typedef struct {
  const char *listen_addr;    /* e.g. "http://127.0.0.1:3000" */
  const char *lua_dir;        /* e.g. "./lua" */
  const char *webhook_secret; /* GitHub HMAC-SHA256 webhook secret */
  int workers;                /* worker thread count (1..16, default 4) */
  bool allow_unsigned;        /* allow empty secret only for local dev/tests */
} YgServerOpts;

/* Run the HTTP webhook server and worker pool until SIGINT/SIGTERM.
 * Returns 0 on clean shutdown, non-zero on startup error. */
int yg_server_run(const YgServerOpts *opts);

#endif
