#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "server.h"

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)

int yg_server_run(const YgServerOpts *opts) {
  (void)opts;
  fprintf(stderr, "yanogawa: webhook server is not implemented on Windows yet\n");
  return 1;
}

#else

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>

#include "lauxlib.h"
#include "lua_env.h"
#include "mbedtls/md.h"
#include "mongoose.h"

#define YG_SERVER_MAX_QUEUE 256
#define YG_SERVER_MAX_BODY (4u * 1024u * 1024u)
#define YG_SERVER_DEFAULT_WORKERS 4
#define YG_SERVER_MAX_WORKERS 16

static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int sig) {
  (void)sig;
  g_stop_requested = 1;
}

static void server_log(const char *level, const char *msg) {
  time_t now = time(NULL);
  struct tm utc;
  gmtime_r(&now, &utc);
  char ts[32];
  if (strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    strcpy(ts, "0000-00-00T00:00:00Z");
  }
  fprintf(stderr, "[%s] [%s] %s\n", ts, level, msg);
  fflush(stderr);
}

static uint64_t monotonic_ms_now(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Constant-time GitHub X-Hub-Signature-256 verification. */
static bool verify_webhook_sig(const char *secret, size_t secret_len,
                               const char *body, size_t body_len,
                               struct mg_str sig_hdr) {
  if (sig_hdr.len != 71 || memcmp(sig_hdr.buf, "sha256=", 7) != 0) {
    return false;
  }
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!md) {
    return false;
  }
  unsigned char mac[32];
  if (mbedtls_md_hmac(md, (const unsigned char *)secret, secret_len,
                      (const unsigned char *)body, body_len, mac) != 0) {
    return false;
  }
  static const char hex[] = "0123456789abcdef";
  unsigned char diff = 0;
  for (size_t i = 0; i < 32; i++) {
    char e0 = hex[(mac[i] >> 4) & 0x0f];
    char e1 = hex[mac[i] & 0x0f];
    char p0 = (char)tolower((unsigned char)sig_hdr.buf[7 + i * 2]);
    char p1 = (char)tolower((unsigned char)sig_hdr.buf[7 + i * 2 + 1]);
    diff |= (unsigned char)(e0 ^ p0);
    diff |= (unsigned char)(e1 ^ p1);
  }
  return diff == 0;
}

/*
 * Recursive *.lua mtime stamp for zero-restart per-worker hot reload.
 */

typedef struct {
  uint64_t max_mtime_ns;
  uint64_t file_count;
  uint64_t total_size;
} LuaDirStamp;

static bool stamp_equal(LuaDirStamp a, LuaDirStamp b) {
  return a.max_mtime_ns == b.max_mtime_ns && a.file_count == b.file_count &&
         a.total_size == b.total_size;
}

static void scan_lua_dir_rec(const char *dir_path, int depth,
                             LuaDirStamp *out) {
  if (depth > 4) {
    return;
  }
  DIR *d = opendir(dir_path);
  if (!d) {
    return;
  }
  struct dirent *ent = NULL;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') {
      continue;
    }
    char full[PATH_MAX];
    int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
      continue;
    }
    struct stat st;
    if (stat(full, &st) != 0) {
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      scan_lua_dir_rec(full, depth + 1, out);
    } else if (S_ISREG(st.st_mode)) {
      size_t nlen = strlen(ent->d_name);
      if (nlen >= 4 && strcmp(ent->d_name + nlen - 4, ".lua") == 0) {
#if defined(__APPLE__)
        uint64_t mt = (uint64_t)st.st_mtimespec.tv_sec * 1000000000ULL +
                      (uint64_t)st.st_mtimespec.tv_nsec;
#else
        uint64_t mt = (uint64_t)st.st_mtim.tv_sec * 1000000000ULL +
                      (uint64_t)st.st_mtim.tv_nsec;
#endif
        if (mt > out->max_mtime_ns) {
          out->max_mtime_ns = mt;
        }
        out->file_count++;
        out->total_size += (uint64_t)st.st_size;
      }
    }
  }
  closedir(d);
}

static LuaDirStamp scan_lua_dir(const char *lua_dir) {
  LuaDirStamp st = {0, 0, 0};
  scan_lua_dir_rec(lua_dir, 0, &st);
  return st;
}

/*
 * Bounded FIFO job queue shared between the Mongoose loop and worker threads.
 */

typedef struct {
  char *event;
  char *delivery_id;
  char *body;
  size_t body_len;
} WebhookJob;

static void job_free(WebhookJob *job) {
  if (!job) {
    return;
  }
  free(job->event);
  free(job->delivery_id);
  free(job->body);
  free(job);
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  WebhookJob *ring[YG_SERVER_MAX_QUEUE];
  size_t head;
  size_t count;
  size_t inflight;
  bool stopping;

  const char *lua_dir;
  const char *webhook_secret;
  size_t webhook_secret_len;
  bool allow_unsigned;
  int workers;
} ServerState;

static bool queue_push(ServerState *st, WebhookJob *job) {
  pthread_mutex_lock(&st->mu);
  if (st->stopping || st->count >= YG_SERVER_MAX_QUEUE) {
    pthread_mutex_unlock(&st->mu);
    return false;
  }
  size_t tail = (st->head + st->count) % YG_SERVER_MAX_QUEUE;
  st->ring[tail] = job;
  st->count++;
  pthread_cond_signal(&st->cv);
  pthread_mutex_unlock(&st->mu);
  return true;
}

static WebhookJob *queue_pop(ServerState *st) {
  pthread_mutex_lock(&st->mu);
  while (st->count == 0 && !st->stopping) {
    pthread_cond_wait(&st->cv, &st->mu);
  }
  if (st->count == 0) {
    pthread_mutex_unlock(&st->mu);
    return NULL;
  }
  WebhookJob *job = st->ring[st->head];
  st->ring[st->head] = NULL;
  st->head = (st->head + 1) % YG_SERVER_MAX_QUEUE;
  st->count--;
  st->inflight++;
  pthread_mutex_unlock(&st->mu);
  return job;
}

static void queue_finish_one(ServerState *st) {
  pthread_mutex_lock(&st->mu);
  if (st->inflight > 0) {
    st->inflight--;
  }
  pthread_mutex_unlock(&st->mu);
}

static int worker_traceback(lua_State *L) {
  const char *msg = lua_tostring(L, 1);
  if (!msg) {
    if (luaL_callmeta(L, 1, "__tostring") && lua_type(L, -1) == LUA_TSTRING) {
      return 1;
    }
    msg = lua_pushfstring(L, "(error object is a %s value)",
                          luaL_typename(L, 1));
  }
  luaL_traceback(L, L, msg, 1);
  return 1;
}

static void run_job_in_lua(lua_State *L, int worker_id, const WebhookJob *job) {
  lua_settop(L, 0);
  lua_pushcfunction(L, worker_traceback);
  int errfunc = lua_gettop(L);

  /* Load require("webhook").handle via Lua so package.loaded caching works. */
  lua_getglobal(L, "require");
  lua_pushliteral(L, "webhook");
  if (lua_pcall(L, 1, 1, errfunc) != LUA_OK) {
    const char *emsg = lua_tostring(L, -1);
    char logbuf[1024];
    snprintf(logbuf, sizeof(logbuf),
             "worker %d failed loading webhook module (delivery=%s): %s",
             worker_id, job->delivery_id, emsg ? emsg : "unknown error");
    server_log("ERROR", logbuf);
    lua_settop(L, 0);
    return;
  }

  if (!lua_istable(L, -1)) {
    char logbuf[256];
    snprintf(logbuf, sizeof(logbuf),
             "worker %d: webhook module did not return a table", worker_id);
    server_log("ERROR", logbuf);
    lua_settop(L, 0);
    return;
  }

  lua_getfield(L, -1, "handle");
  lua_remove(L, -2); /* drop module table */
  if (!lua_isfunction(L, -1)) {
    char logbuf[256];
    snprintf(logbuf, sizeof(logbuf),
             "worker %d: webhook.handle is not a function", worker_id);
    server_log("ERROR", logbuf);
    lua_settop(L, 0);
    return;
  }

  lua_createtable(L, 0, 3);
  lua_pushstring(L, job->event);
  lua_setfield(L, -2, "event");
  lua_pushstring(L, job->delivery_id);
  lua_setfield(L, -2, "delivery_id");
  lua_pushlstring(L, job->body, job->body_len);
  lua_setfield(L, -2, "body");

  uint64_t t0 = monotonic_ms_now();
  if (lua_pcall(L, 1, 0, errfunc) != LUA_OK) {
    const char *emsg = lua_tostring(L, -1);
    char logbuf[1024];
    snprintf(logbuf, sizeof(logbuf),
             "worker %d webhook error (event=%s delivery=%s): %s", worker_id,
             job->event, job->delivery_id, emsg ? emsg : "unknown error");
    server_log("ERROR", logbuf);
  } else {
    uint64_t dt = monotonic_ms_now() - t0;
    char logbuf[256];
    snprintf(logbuf, sizeof(logbuf),
             "worker %d processed event=%s delivery=%s in %llu ms", worker_id,
             job->event, job->delivery_id, (unsigned long long)dt);
    server_log("INFO", logbuf);
  }
  lua_settop(L, 0);
}

typedef struct {
  ServerState *st;
  int id;
} WorkerArg;

static void *worker_main(void *arg) {
  WorkerArg *wa = (WorkerArg *)arg;
  ServerState *st = wa->st;
  int wid = wa->id;
  free(wa);

  lua_State *L = NULL;
  LuaDirStamp loaded_stamp = {0, 0, 0};

  for (;;) {
    WebhookJob *job = queue_pop(st);
    if (!job) {
      break;
    }

    LuaDirStamp cur_stamp = scan_lua_dir(st->lua_dir);
    if (!L || !stamp_equal(cur_stamp, loaded_stamp)) {
      bool was_reload = (L != NULL);
      if (L) {
        lua_close(L);
      }
      L = yg_lua_new(st->lua_dir);
      loaded_stamp = cur_stamp;
      if (!L) {
        char logbuf[256];
        snprintf(logbuf, sizeof(logbuf),
                 "worker %d failed to create Lua state", wid);
        server_log("ERROR", logbuf);
        job_free(job);
        queue_finish_one(st);
        continue;
      }
      if (was_reload) {
        char logbuf[256];
        snprintf(logbuf, sizeof(logbuf),
                 "worker %d hot-reloaded Lua scripts from %s", wid,
                 st->lua_dir);
        server_log("INFO", logbuf);
      }
    }

    run_job_in_lua(L, wid, job);
    job_free(job);
    queue_finish_one(st);
  }

  if (L) {
    lua_close(L);
  }
  return NULL;
}

static char *dup_mg_str(struct mg_str s) {
  char *p = malloc(s.len + 1);
  if (!p) {
    return NULL;
  }
  if (s.len > 0) {
    memcpy(p, s.buf, s.len);
  }
  p[s.len] = '\0';
  return p;
}

static bool is_safe_header_token(struct mg_str s) {
  if (s.len == 0 || s.len > 128) {
    return false;
  }
  for (size_t i = 0; i < s.len; i++) {
    unsigned char ch = (unsigned char)s.buf[i];
    if (!(isalnum(ch) || ch == '-' || ch == '_' || ch == '.')) {
      return false;
    }
  }
  return true;
}

static bool is_webhook_uri(struct mg_str uri) {
  return mg_match(uri, mg_str("/api/v1/github_webhooks"), NULL) ||
         mg_match(uri, mg_str("/webhook"), NULL);
}

static void http_server_ev(struct mg_connection *c, int ev, void *ev_data) {
  ServerState *st = (ServerState *)c->fn_data;
  if (ev != MG_EV_HTTP_MSG || !st) {
    return;
  }

  struct mg_http_message *hm = (struct mg_http_message *)ev_data;

  if (mg_match(hm->uri, mg_str("/healthz"), NULL)) {
    if (mg_strcasecmp(hm->method, mg_str("GET")) != 0 &&
        mg_strcasecmp(hm->method, mg_str("HEAD")) != 0) {
      mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                    "{\"error\":\"method not allowed\"}\n");
      return;
    }
    pthread_mutex_lock(&st->mu);
    size_t queued = st->count;
    size_t inflight = st->inflight;
    pthread_mutex_unlock(&st->mu);
    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"ok\":true,\"workers\":%d,\"queued\":%lu,\"inflight\":%lu}\n",
                  st->workers, (unsigned long)queued, (unsigned long)inflight);
    return;
  }

  if (!is_webhook_uri(hm->uri)) {
    mg_http_reply(c, 404, "Content-Type: application/json\r\n",
                  "{\"error\":\"not found\"}\n");
    return;
  }

  if (mg_strcasecmp(hm->method, mg_str("POST")) != 0) {
    mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                  "{\"error\":\"method not allowed\"}\n");
    return;
  }

  if (hm->body.len > YG_SERVER_MAX_BODY) {
    mg_http_reply(c, 413, "Content-Type: application/json\r\n",
                  "{\"error\":\"payload too large\"}\n");
    return;
  }

  struct mg_str *ev_hdr = mg_http_get_header(hm, "X-GitHub-Event");
  struct mg_str *deliv_hdr = mg_http_get_header(hm, "X-GitHub-Delivery");
  if (!ev_hdr || !deliv_hdr || !is_safe_header_token(*ev_hdr) ||
      !is_safe_header_token(*deliv_hdr)) {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"error\":\"missing or invalid X-GitHub-Event or X-GitHub-Delivery\"}\n");
    return;
  }

  if (st->webhook_secret_len > 0) {
    struct mg_str *sig_hdr = mg_http_get_header(hm, "X-Hub-Signature-256");
    if (!sig_hdr || !verify_webhook_sig(st->webhook_secret,
                                        st->webhook_secret_len, hm->body.buf,
                                        hm->body.len, *sig_hdr)) {
      server_log("WARN", "rejected webhook with invalid signature");
      mg_http_reply(c, 401, "Content-Type: application/json\r\n",
                    "{\"error\":\"invalid webhook signature\"}\n");
      return;
    }
  } else if (!st->allow_unsigned) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"webhook secret not configured\"}\n");
    return;
  }

  WebhookJob *job = calloc(1, sizeof(WebhookJob));
  if (!job) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"out of memory\"}\n");
    return;
  }
  job->event = dup_mg_str(*ev_hdr);
  job->delivery_id = dup_mg_str(*deliv_hdr);
  job->body = dup_mg_str(hm->body);
  job->body_len = hm->body.len;

  if (!job->event || !job->delivery_id || !job->body) {
    job_free(job);
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"out of memory\"}\n");
    return;
  }

  if (!queue_push(st, job)) {
    job_free(job);
    server_log("WARN", "webhook queue full; returning 503");
    mg_http_reply(c, 503, "Content-Type: application/json\r\n",
                  "{\"error\":\"worker queue full\"}\n");
    return;
  }

  mg_http_reply(c, 202, "Content-Type: application/json\r\n",
                "{\"accepted\":true,\"delivery_id\":\"%.*s\"}\n",
                (int)deliv_hdr->len, deliv_hdr->buf);
}

int yg_server_run(const YgServerOpts *opts) {
  if (!opts || !opts->listen_addr || !opts->lua_dir) {
    server_log("ERROR", "invalid server options");
    return 1;
  }

  size_t secret_len = opts->webhook_secret ? strlen(opts->webhook_secret) : 0;
  if (secret_len == 0 && !opts->allow_unsigned) {
    server_log("ERROR",
               "GITHUB_WEBHOOK_SECRET is required (set "
               "YANOGAWA_ALLOW_UNSIGNED_WEBHOOK=1 only for local dev)");
    return 1;
  }

  int workers = opts->workers > 0 ? opts->workers : YG_SERVER_DEFAULT_WORKERS;
  if (workers > YG_SERVER_MAX_WORKERS) {
    workers = YG_SERVER_MAX_WORKERS;
  }

  g_stop_requested = 0;
  (void)signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_stop_signal;
  (void)sigaction(SIGINT, &sa, NULL);
  (void)sigaction(SIGTERM, &sa, NULL);

  const char *debug_env = getenv("YG_HTTP_DEBUG");
  mg_log_set((debug_env && debug_env[0] == '1') ? MG_LL_DEBUG : MG_LL_NONE);

  ServerState st;
  memset(&st, 0, sizeof(st));
  pthread_mutex_init(&st.mu, NULL);
  pthread_cond_init(&st.cv, NULL);
  st.lua_dir = opts->lua_dir;
  st.webhook_secret = opts->webhook_secret;
  st.webhook_secret_len = secret_len;
  st.allow_unsigned = opts->allow_unsigned;
  st.workers = workers;

  struct mg_mgr mgr;
  mg_mgr_init(&mgr);

  struct mg_connection *listener =
      mg_http_listen(&mgr, opts->listen_addr, http_server_ev, &st);
  if (!listener) {
    char msg[256];
    snprintf(msg, sizeof(msg), "failed to listen on %s", opts->listen_addr);
    server_log("ERROR", msg);
    mg_mgr_free(&mgr);
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    return 1;
  }

  pthread_t tids[YG_SERVER_MAX_WORKERS];
  int spawned = 0;
  for (int i = 0; i < workers; i++) {
    WorkerArg *wa = malloc(sizeof(WorkerArg));
    if (!wa) {
      break;
    }
    wa->st = &st;
    wa->id = i + 1;
    if (pthread_create(&tids[spawned], NULL, worker_main, wa) != 0) {
      free(wa);
      break;
    }
    spawned++;
  }
  if (spawned == 0) {
    server_log("ERROR", "failed to spawn any worker threads");
    mg_mgr_free(&mgr);
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    return 1;
  }

  {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "Yanogawa webhook server listening on %s (workers=%d lua_dir=%s)",
             opts->listen_addr, spawned, opts->lua_dir);
    server_log("INFO", msg);
  }

  while (!g_stop_requested) {
    mg_mgr_poll(&mgr, 100);
  }

  server_log("INFO", "shutdown signal received; draining worker queue");
  mg_mgr_free(&mgr);

  pthread_mutex_lock(&st.mu);
  st.stopping = true;
  pthread_cond_broadcast(&st.cv);
  pthread_mutex_unlock(&st.mu);

  for (int i = 0; i < spawned; i++) {
    (void)pthread_join(tids[i], NULL);
  }

  /* Free any unconsumed items (defensive). */
  for (size_t i = 0; i < YG_SERVER_MAX_QUEUE; i++) {
    if (st.ring[i]) {
      job_free(st.ring[i]);
    }
  }

  pthread_cond_destroy(&st.cv);
  pthread_mutex_destroy(&st.mu);
  server_log("INFO", "Yanogawa webhook server stopped cleanly");
  return 0;
}

#endif /* !defined(_WIN32) */
