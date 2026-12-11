#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#elif !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "server.h"

#include <cstdio>

#if !defined(_WIN32)
#include "lua_env.h"
#include "server_auth.hpp"
#include "server_config.hpp"
#include "util/raii.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <limits.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include "mbedtls/md.h"
#include "mongoose.h"

extern "C" {
#include "lauxlib.h"
}
#endif

#if defined(_WIN32)
extern "C" int yg_server_run(const YgServerOpts *opts) {
  (void)opts;
  std::fprintf(stderr,
               "yanogawa: webhook server is not implemented on Windows yet\n");
  return 1;
}
#else

namespace {

namespace yg = yanogawa;
using yg::make_scope_exit;
using yg::UniqueDir;
using yg::server::BoundedQueue;
using yg::server::ct_str_eq;
using yg::server::extract_cookie_value;
using yg::server::fill_random_bytes;
using yg::server::http_reason_phrase;
using yg::server::is_safe_header_token;
using yg::server::load_runtime_config;
using yg::server::LoginRateLimiter;
using yg::server::QueueStats;
using yg::server::SessionManager;

constexpr std::size_t kMaxQueue = 256;
constexpr std::size_t kMaxBodyBytes = 4u * 1024u * 1024u;
constexpr int kDefaultWorkers = 4;
constexpr int kMaxWorkers = 16;

volatile std::sig_atomic_t g_stop_requested = 0;
volatile std::sig_atomic_t g_reload_requested = 0;

void handle_stop_signal(int sig) {
  (void)sig;
  g_stop_requested = 1;
}

void handle_reload_signal(int sig) {
  (void)sig;
  g_reload_requested = 1;
}

void server_log(const char *level, std::string_view msg) {
  const std::time_t now = std::time(nullptr);
  struct tm utc;
  gmtime_r(&now, &utc);
  char ts[32];
  if (std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    std::strcpy(ts, "0000-00-00T00:00:00Z");
  }
  std::fprintf(stderr, "[%s] [%s] %.*s\n", ts, level,
               static_cast<int>(msg.size()), msg.data());
  std::fflush(stderr);
}

std::uint64_t monotonic_ms_now() noexcept {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000u +
         static_cast<std::uint64_t>(ts.tv_nsec) / 1000000u;
}

std::string_view to_sv(struct mg_str s) noexcept {
  return s.buf != nullptr ? std::string_view(s.buf, s.len) : std::string_view{};
}

// Constant-time GitHub X-Hub-Signature-256 verification.
bool verify_webhook_sig(std::string_view secret, std::string_view body,
                        std::string_view sig_hdr) noexcept {
  if (sig_hdr.size() != 71 || !sig_hdr.starts_with("sha256=")) {
    return false;
  }
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (md == nullptr) {
    return false;
  }
  unsigned char mac[32];
  if (mbedtls_md_hmac(
          md, reinterpret_cast<const unsigned char *>(secret.data()),
          secret.size(), reinterpret_cast<const unsigned char *>(body.data()),
          body.size(), mac) != 0) {
    return false;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  unsigned char diff = 0;
  for (std::size_t i = 0; i < 32; ++i) {
    const char e0 = kHex[(mac[i] >> 4) & 0x0Fu];
    const char e1 = kHex[mac[i] & 0x0Fu];
    const char p0 = static_cast<char>(
        std::tolower(static_cast<unsigned char>(sig_hdr[7 + i * 2])));
    const char p1 = static_cast<char>(
        std::tolower(static_cast<unsigned char>(sig_hdr[7 + i * 2 + 1])));
    diff |= static_cast<unsigned char>(e0 ^ p0);
    diff |= static_cast<unsigned char>(e1 ^ p1);
  }
  const bool ok = (diff == 0);
  mbedtls_platform_zeroize(mac, sizeof(mac));
  return ok;
}

// Recursive *.lua mtime stamp for zero-restart per-worker hot reload.
struct LuaDirStamp {
  std::uint64_t max_mtime_ns = 0;
  std::uint64_t file_count = 0;
  std::uint64_t total_size = 0;

  bool operator==(const LuaDirStamp &) const noexcept = default;
};

void scan_lua_dir_rec(const std::string &dir_path, int depth,
                      LuaDirStamp &out) {
  if (depth > 4) {
    return;
  }
  UniqueDir dir(::opendir(dir_path.c_str()));
  if (!dir) {
    return;
  }
  struct dirent *ent = nullptr;
  while ((ent = ::readdir(dir.get())) != nullptr) {
    if (ent->d_name[0] == '.') {
      continue;
    }
    const std::string_view name(ent->d_name);
    std::string full;
    full.reserve(dir_path.size() + 1 + name.size());
    full.append(dir_path);
    full.push_back('/');
    full.append(name);

    struct stat st;
    if (::stat(full.c_str(), &st) != 0) {
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      scan_lua_dir_rec(full, depth + 1, out);
    } else if (S_ISREG(st.st_mode) && name.ends_with(".lua")) {
#if defined(__APPLE__)
      const std::uint64_t mt =
          static_cast<std::uint64_t>(st.st_mtimespec.tv_sec) * 1000000000ULL +
          static_cast<std::uint64_t>(st.st_mtimespec.tv_nsec);
#else
      const std::uint64_t mt =
          static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
          static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
#endif
      if (mt > out.max_mtime_ns) {
        out.max_mtime_ns = mt;
      }
      ++out.file_count;
      out.total_size += static_cast<std::uint64_t>(st.st_size);
    }
  }
}

LuaDirStamp scan_lua_dir(const std::string &lua_dir) {
  LuaDirStamp st;
  scan_lua_dir_rec(lua_dir, 0, st);
  return st;
}

struct WebhookJob {
  std::string event;
  std::string delivery_id;
  std::string body;
};

struct ServerState {
  BoundedQueue<WebhookJob> queue{kMaxQueue};
  std::string lua_dir;
  std::string web_dir;
  std::string config_path;
  // Only the Mongoose thread reads webhook_secret / sessions / ui_lua, and the
  // SIGHUP reload also runs on that thread, so swapping them needs no lock.
  std::string webhook_secret;
  SessionManager sessions;
  LoginRateLimiter login_limiter;
  bool allow_unsigned = false;
  int workers = kDefaultWorkers;

  // Bumped on every successful reload; workers rebuild their Lua VM on change
  // so module-level caches built from the old config are dropped.
  std::atomic<std::uint64_t> config_gen{1};

  // Dedicated Lua state used by the HTTP thread for fast UI API requests.
  lua_State *ui_lua = nullptr;
  LuaDirStamp ui_lua_stamp{};

  ServerState(std::string ui_token, std::array<std::uint8_t, 16> salt)
      : sessions(std::move(ui_token), salt) {}

  ~ServerState() noexcept {
    mbedtls_platform_zeroize(webhook_secret.data(), webhook_secret.size());
    if (ui_lua != nullptr) {
      yg_lua_close(ui_lua);
      ui_lua = nullptr;
    }
  }
};

int worker_traceback(lua_State *L) {
  const char *msg = lua_tostring(L, 1);
  if (msg == nullptr) {
    if (luaL_callmeta(L, 1, "__tostring") && lua_type(L, -1) == LUA_TSTRING) {
      return 1;
    }
    msg =
        lua_pushfstring(L, "(error object is a %s value)", luaL_typename(L, 1));
  }
  luaL_traceback(L, L, msg, 1);
  return 1;
}

void run_job_in_lua(lua_State *L, int worker_id, const WebhookJob &job) {
  lua_settop(L, 0);
  lua_pushcfunction(L, worker_traceback);
  const int errfunc = lua_gettop(L);

  lua_getglobal(L, "require");
  lua_pushliteral(L, "webhook");
  if (lua_pcall(L, 1, 1, errfunc) != LUA_OK) {
    const char *emsg = lua_tostring(L, -1);
    server_log("ERROR", "worker " + std::to_string(worker_id) +
                            " failed loading webhook module (delivery=" +
                            job.delivery_id +
                            "): " + (emsg != nullptr ? emsg : "unknown error"));
    lua_settop(L, 0);
    return;
  }

  if (!lua_istable(L, -1)) {
    server_log("ERROR", "worker " + std::to_string(worker_id) +
                            ": webhook module did not return a table");
    lua_settop(L, 0);
    return;
  }

  lua_getfield(L, -1, "handle");
  lua_remove(L, -2);
  if (!lua_isfunction(L, -1)) {
    server_log("ERROR", "worker " + std::to_string(worker_id) +
                            ": webhook.handle is not a function");
    lua_settop(L, 0);
    return;
  }

  lua_createtable(L, 0, 3);
  lua_pushlstring(L, job.event.data(), job.event.size());
  lua_setfield(L, -2, "event");
  lua_pushlstring(L, job.delivery_id.data(), job.delivery_id.size());
  lua_setfield(L, -2, "delivery_id");
  lua_pushlstring(L, job.body.data(), job.body.size());
  lua_setfield(L, -2, "body");

  const std::uint64_t t0 = monotonic_ms_now();
  if (lua_pcall(L, 1, 0, errfunc) != LUA_OK) {
    const char *emsg = lua_tostring(L, -1);
    server_log("ERROR", "worker " + std::to_string(worker_id) +
                            " webhook error (event=" + job.event +
                            " delivery=" + job.delivery_id +
                            "): " + (emsg != nullptr ? emsg : "unknown error"));
  } else {
    const std::uint64_t dt = monotonic_ms_now() - t0;
    server_log("INFO", "worker " + std::to_string(worker_id) +
                           " processed event=" + job.event +
                           " delivery=" + job.delivery_id + " in " +
                           std::to_string(dt) + " ms");
  }
  lua_settop(L, 0);
}

void worker_main(ServerState *st, int wid) {
  lua_State *L = nullptr;
  auto close_lua = make_scope_exit([&L]() {
    if (L != nullptr) {
      yg_lua_close(L);
      L = nullptr;
    }
  });
  LuaDirStamp loaded_stamp{};
  std::uint64_t loaded_gen = 0;

  while (auto job = st->queue.pop()) {
    auto finish_guard = make_scope_exit([st]() { st->queue.finish_one(); });

    const LuaDirStamp cur_stamp = scan_lua_dir(st->lua_dir);
    const std::uint64_t cur_gen =
        st->config_gen.load(std::memory_order_acquire);
    if (L == nullptr || cur_stamp != loaded_stamp || cur_gen != loaded_gen) {
      const bool was_reload = (L != nullptr);
      const bool scripts_changed = (cur_stamp != loaded_stamp);
      if (L != nullptr) {
        yg_lua_close(L);
      }
      L = yg_lua_new(st->lua_dir.c_str());
      loaded_stamp = cur_stamp;
      loaded_gen = cur_gen;
      if (L == nullptr) {
        server_log("ERROR", "worker " + std::to_string(wid) +
                                " failed to create Lua state");
        continue;
      }
      if (was_reload) {
        const std::string why = scripts_changed
                                    ? "scripts changed in " + st->lua_dir
                                    : "config gen " + std::to_string(cur_gen);
        server_log("INFO", "worker " + std::to_string(wid) +
                               " rebuilt Lua state (" + why + ")");
      }
    }

    run_job_in_lua(L, wid, *job);
  }
}

bool is_webhook_uri(struct mg_str uri) noexcept {
  return mg_match(uri, mg_str("/api/v1/github_webhooks"), nullptr) ||
         mg_match(uri, mg_str("/webhook"), nullptr);
}

std::string extract_client_ip(struct mg_connection *c,
                              struct mg_http_message *hm) {
  if (struct mg_str *real_ip = mg_http_get_header(hm, "X-Real-IP")) {
    std::string_view sv = to_sv(*real_ip);
    if (!sv.empty() && sv.size() <= 64) {
      return std::string(sv);
    }
  }
  if (struct mg_str *xff = mg_http_get_header(hm, "X-Forwarded-For")) {
    std::string_view sv = to_sv(*xff);
    const std::size_t comma = sv.find(',');
    if (comma != std::string_view::npos) {
      sv = sv.substr(0, comma);
    }
    while (!sv.empty() && sv.front() == ' ') {
      sv.remove_prefix(1);
    }
    while (!sv.empty() && sv.back() == ' ') {
      sv.remove_suffix(1);
    }
    if (!sv.empty() && sv.size() <= 64) {
      return std::string(sv);
    }
  }
  char buf[64] = {};
  mg_snprintf(buf, sizeof(buf), "%M", mg_print_ip, &c->rem);
  return buf[0] != '\0' ? std::string(buf) : std::string("unknown");
}

bool is_ui_authenticated(const ServerState &st, struct mg_http_message *hm) {
  if (!st.sessions.enabled()) {
    return st.allow_unsigned;
  }

  // 1. Check Authorization: Bearer <token>.
  if (struct mg_str *auth = mg_http_get_header(hm, "Authorization")) {
    const std::string_view sv = to_sv(*auth);
    if (sv.size() > 7 &&
        mg_strcasecmp(mg_str_n(auth->buf, 7), mg_str("Bearer ")) == 0) {
      if (st.sessions.verify_bearer_token(sv.substr(7))) {
        return true;
      }
    }
  }

  // 2. Check HttpOnly revocable yg_session cookie.
  if (struct mg_str *cookie = mg_http_get_header(hm, "Cookie")) {
    if (auto val = extract_cookie_value(to_sv(*cookie), "yg_session")) {
      const auto now_unix = static_cast<std::int64_t>(std::time(nullptr));
      if (st.sessions.verify_cookie(*val, now_unix)) {
        return true;
      }
    }
  }
  return false;
}

bool serve_static_file(struct mg_connection *c, const std::string &web_dir,
                       std::string_view rel_name, const char *content_type) {
  if (web_dir.empty()) {
    return false;
  }
  std::string full;
  full.reserve(web_dir.size() + 1 + rel_name.size());
  full.append(web_dir);
  full.push_back('/');
  full.append(rel_name);

  std::FILE *fp = std::fopen(full.c_str(), "rb");
  if (fp == nullptr) {
    return false;
  }
  auto close_fp = make_scope_exit([fp]() { std::fclose(fp); });

  if (std::fseek(fp, 0, SEEK_END) != 0) {
    return false;
  }
  const long sz = std::ftell(fp);
  if (sz < 0 || sz > 2L * 1024L * 1024L) {
    return false;
  }
  if (std::fseek(fp, 0, SEEK_SET) != 0) {
    return false;
  }

  std::string buf(static_cast<std::size_t>(sz), '\0');
  const std::size_t nr =
      buf.empty() ? 0 : std::fread(buf.data(), 1, buf.size(), fp);

  mg_printf(c,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Cache-Control: no-cache\r\n"
            "X-Content-Type-Options: nosniff\r\n"
            "Content-Length: %lu\r\n\r\n",
            content_type, static_cast<unsigned long>(nr));
  if (nr > 0) {
    mg_send(c, buf.data(), nr);
  }
  return true;
}

bool ensure_ui_lua(ServerState &st) {
  const LuaDirStamp cur = scan_lua_dir(st.lua_dir);
  if (st.ui_lua == nullptr || cur != st.ui_lua_stamp) {
    if (st.ui_lua != nullptr) {
      yg_lua_close(st.ui_lua);
    }
    st.ui_lua = yg_lua_new(st.lua_dir.c_str());
    st.ui_lua_stamp = cur;
  }
  return st.ui_lua != nullptr;
}

void send_json_response(struct mg_connection *c, int status,
                        std::string_view body) {
  mg_printf(c,
            "HTTP/1.1 %d %s\r\n"
            "Content-Type: application/json\r\n"
            "Cache-Control: no-store\r\n"
            "Content-Length: %lu\r\n\r\n",
            status, http_reason_phrase(status),
            static_cast<unsigned long>(body.size()));
  if (!body.empty()) {
    mg_send(c, body.data(), body.size());
  }
}

void handle_ui_api(struct mg_connection *c, ServerState &st,
                   struct mg_http_message *hm) {
  if (mg_match(hm->uri, mg_str("/api/ui/session"), nullptr)) {
    const bool authed = is_ui_authenticated(st, hm);
    const bool required = st.sessions.enabled();
    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"authenticated\":%s,\"auth_required\":%s}\n",
                  authed ? "true" : "false", required ? "true" : "false");
    return;
  }

  if (mg_match(hm->uri, mg_str("/api/ui/logout"), nullptr)) {
    if (is_ui_authenticated(st, hm)) {
      st.sessions.revoke_all();
    }
    mg_http_reply(c, 200,
                  "Content-Type: application/json\r\n"
                  "Set-Cookie: yg_session=; HttpOnly; SameSite=Lax; Path=/; "
                  "Max-Age=0\r\n",
                  "{\"ok\":true}\n");
    return;
  }

  if (mg_match(hm->uri, mg_str("/api/ui/login"), nullptr)) {
    if (mg_strcasecmp(hm->method, mg_str("POST")) != 0) {
      mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                    "{\"error\":\"method not allowed\"}\n");
      return;
    }
    if (!st.sessions.enabled()) {
      if (st.allow_unsigned) {
        mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                      "{\"ok\":true}\n");
      } else {
        mg_http_reply(c, 503, "Content-Type: application/json\r\n",
                      "{\"error\":\"YANOGAWA_UI_TOKEN is not configured\"}\n");
      }
      return;
    }

    const std::string client_ip = extract_client_ip(c, hm);
    const std::uint64_t now_ms = monotonic_ms_now();
    if (const std::uint64_t wait_ms =
            st.login_limiter.retry_after_ms(client_ip, now_ms);
        wait_ms > 0) {
      const unsigned long retry_secs =
          static_cast<unsigned long>((wait_ms + 999u) / 1000u);
      server_log("WARN", "rate-limited console UI login from " + client_ip);
      char hdrs[128];
      std::snprintf(hdrs, sizeof(hdrs),
                    "Content-Type: application/json\r\n"
                    "Retry-After: %lu\r\n",
                    retry_secs);
      mg_http_reply(c, 429, hdrs,
                    "{\"error\":\"too many failed login attempts\"}\n");
      return;
    }

    char *tok = mg_json_get_str(hm->body, "$.token");
    auto free_tok = make_scope_exit([tok]() { mg_free(tok); });
    const bool ok = tok != nullptr &&
                    st.sessions.verify_bearer_token(std::string_view(tok));
    if (!ok) {
      st.login_limiter.record_failure(client_ip, now_ms);
      server_log("WARN", "rejected console UI login with invalid token from " +
                             client_ip);
      mg_http_reply(c, 401, "Content-Type: application/json\r\n",
                    "{\"error\":\"invalid token\"}\n");
      return;
    }

    st.login_limiter.record_success(client_ip);
    const auto now_unix = static_cast<std::int64_t>(std::time(nullptr));
    auto cookie_val = st.sessions.issue(now_unix);
    if (!cookie_val) {
      mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                    "{\"error\":\"failed to sign session\"}\n");
      return;
    }

    struct mg_str *proto = mg_http_get_header(hm, "X-Forwarded-Proto");
    const bool is_https =
        proto != nullptr && mg_strcasecmp(*proto, mg_str("https")) == 0;
    std::string hdrs = "Content-Type: application/json\r\n"
                       "Set-Cookie: yg_session=";
    hdrs.append(*cookie_val);
    hdrs.append("; HttpOnly; SameSite=Lax; Path=/; Max-Age=");
    hdrs.append(std::to_string(st.sessions.ttl_secs()));
    if (is_https) {
      hdrs.append("; Secure");
    }
    hdrs.append("\r\n");
    mg_http_reply(c, 200, hdrs.c_str(), "{\"ok\":true}\n");
    return;
  }

  if (!is_ui_authenticated(st, hm)) {
    mg_http_reply(c, 401, "Content-Type: application/json\r\n",
                  "{\"error\":\"unauthorized\"}\n");
    return;
  }

  if (!ensure_ui_lua(st)) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"failed to initialize Lua UI runtime\"}\n");
    return;
  }

  lua_State *L = st.ui_lua;
  lua_settop(L, 0);
  auto clear_stack = make_scope_exit([L]() { lua_settop(L, 0); });
  lua_pushcfunction(L, worker_traceback);
  const int errfunc = lua_gettop(L);

  lua_getglobal(L, "require");
  lua_pushliteral(L, "ui_api");
  if (lua_pcall(L, 1, 1, errfunc) != LUA_OK || !lua_istable(L, -1)) {
    const char *emsg = lua_tostring(L, -1);
    server_log("ERROR", emsg != nullptr ? emsg : "failed loading ui_api");
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"ui_api module load failed\"}\n");
    return;
  }

  lua_getfield(L, -1, "handle");
  lua_remove(L, -2);
  if (!lua_isfunction(L, -1)) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"ui_api.handle missing\"}\n");
    return;
  }

  const QueueStats qstats = st.queue.stats();

  lua_createtable(L, 0, 7);
  lua_pushlstring(L, hm->method.buf, hm->method.len);
  lua_setfield(L, -2, "method");
  lua_pushlstring(L, hm->uri.buf, hm->uri.len);
  lua_setfield(L, -2, "uri");
  lua_pushlstring(L, hm->query.buf, hm->query.len);
  lua_setfield(L, -2, "query");
  lua_pushlstring(L, hm->body.buf, hm->body.len);
  lua_setfield(L, -2, "body");
  lua_pushinteger(L, st.workers);
  lua_setfield(L, -2, "workers");
  lua_pushinteger(L, static_cast<lua_Integer>(qstats.queued));
  lua_setfield(L, -2, "queued");
  lua_pushinteger(L, static_cast<lua_Integer>(qstats.inflight));
  lua_setfield(L, -2, "inflight");

  if (lua_pcall(L, 1, 3, errfunc) != LUA_OK) {
    const char *emsg = lua_tostring(L, -1);
    server_log("ERROR", emsg != nullptr ? emsg : "ui_api.handle failed");
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":\"internal UI API error\"}\n");
    return;
  }

  const int status = static_cast<int>(luaL_optinteger(L, -3, 200));
  std::size_t resp_len = 0;
  const char *resp_body = lua_tolstring(L, -2, &resp_len);
  const std::string_view resp_sv =
      resp_body != nullptr ? std::string_view(resp_body, resp_len) : "{}";

  // Optional 3rd return value: job_id string to enqueue onto worker pool.
  if (lua_type(L, -1) == LUA_TSTRING) {
    std::size_t jid_len = 0;
    const char *jid = lua_tolstring(L, -1, &jid_len);
    WebhookJob job{"__ui_job", std::string(jid, jid_len), "{}"};
    if (!st.queue.push(std::move(job))) {
      mg_http_reply(c, 503, "Content-Type: application/json\r\n",
                    "{\"error\":\"worker queue full\"}\n");
      return;
    }
  }

  send_json_response(c, status, resp_sv);
}

void http_server_ev(struct mg_connection *c, int ev, void *ev_data) {
  auto *st = static_cast<ServerState *>(c->fn_data);
  if (ev != MG_EV_HTTP_MSG || st == nullptr) {
    return;
  }

  auto *hm = static_cast<struct mg_http_message *>(ev_data);

  if (mg_match(hm->uri, mg_str("/healthz"), nullptr)) {
    if (mg_strcasecmp(hm->method, mg_str("GET")) != 0 &&
        mg_strcasecmp(hm->method, mg_str("HEAD")) != 0) {
      mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                    "{\"error\":\"method not allowed\"}\n");
      return;
    }
    const QueueStats qstats = st->queue.stats();
    mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                  "{\"ok\":true,\"workers\":%d,\"queued\":%lu,"
                  "\"inflight\":%lu,\"config_gen\":%llu}\n",
                  st->workers, static_cast<unsigned long>(qstats.queued),
                  static_cast<unsigned long>(qstats.inflight),
                  static_cast<unsigned long long>(
                      st->config_gen.load(std::memory_order_relaxed)));
    return;
  }

  if (mg_match(hm->uri, mg_str("/api/ui/#"), nullptr)) {
    handle_ui_api(c, *st, hm);
    return;
  }

  if (mg_strcasecmp(hm->method, mg_str("GET")) == 0 ||
      mg_strcasecmp(hm->method, mg_str("HEAD")) == 0) {
    if (mg_match(hm->uri, mg_str("/"), nullptr) ||
        mg_match(hm->uri, mg_str("/index.html"), nullptr)) {
      if (serve_static_file(c, st->web_dir, "index.html",
                            "text/html; charset=utf-8")) {
        return;
      }
    } else if (mg_match(hm->uri, mg_str("/style.css"), nullptr)) {
      if (serve_static_file(c, st->web_dir, "style.css",
                            "text/css; charset=utf-8")) {
        return;
      }
    } else if (mg_match(hm->uri, mg_str("/app.js"), nullptr)) {
      if (serve_static_file(c, st->web_dir, "app.js",
                            "application/javascript; charset=utf-8")) {
        return;
      }
    } else if (mg_match(hm->uri, mg_str("/logo.png"), nullptr) ||
               mg_match(hm->uri, mg_str("/favicon.png"), nullptr)) {
      if (serve_static_file(c, st->web_dir, "logo.png", "image/png")) {
        return;
      }
    }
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

  if (hm->body.len > kMaxBodyBytes) {
    mg_http_reply(c, 413, "Content-Type: application/json\r\n",
                  "{\"error\":\"payload too large\"}\n");
    return;
  }

  struct mg_str *ev_hdr = mg_http_get_header(hm, "X-GitHub-Event");
  struct mg_str *deliv_hdr = mg_http_get_header(hm, "X-GitHub-Delivery");
  if (ev_hdr == nullptr || deliv_hdr == nullptr ||
      !is_safe_header_token(to_sv(*ev_hdr)) ||
      !is_safe_header_token(to_sv(*deliv_hdr))) {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"error\":\"missing or invalid X-GitHub-Event or "
                  "X-GitHub-Delivery\"}\n");
    return;
  }

  if (!st->webhook_secret.empty()) {
    struct mg_str *sig_hdr = mg_http_get_header(hm, "X-Hub-Signature-256");
    if (sig_hdr == nullptr ||
        !verify_webhook_sig(st->webhook_secret, to_sv(hm->body),
                            to_sv(*sig_hdr))) {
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

  WebhookJob job{
      std::string(to_sv(*ev_hdr)),
      std::string(to_sv(*deliv_hdr)),
      std::string(to_sv(hm->body)),
  };
  if (!st->queue.push(std::move(job))) {
    server_log("WARN", "webhook queue full; returning 503");
    mg_http_reply(c, 503, "Content-Type: application/json\r\n",
                  "{\"error\":\"worker queue full\"}\n");
    return;
  }

  mg_http_reply(c, 202, "Content-Type: application/json\r\n",
                "{\"accepted\":true,\"delivery_id\":\"%.*s\"}\n",
                static_cast<int>(deliv_hdr->len), deliv_hdr->buf);
}

// SIGHUP: re-read yanogawa.json and swap the HTTP-thread secrets in place.
// Runs on the Mongoose thread between polls, so no request sees a half-applied
// config. Any failure keeps the previous config untouched.
void reload_config(ServerState &st) {
  if (st.config_path.empty()) {
    server_log("WARN", "SIGHUP ignored: server was started without a config "
                       "file (--config / YANOGAWA_CONFIG)");
    return;
  }

  auto cfg = load_runtime_config(st.config_path.c_str());
  if (!cfg) {
    server_log("ERROR",
               "config reload failed; keeping previous config: " + cfg.error());
    return;
  }
  if (cfg->webhook_secret.empty() && !st.allow_unsigned) {
    server_log("ERROR", "config reload rejected: github.webhook_secret is "
                        "empty; keeping previous config");
    return;
  }

  // swap() hands the old secret to cfg, whose destructor wipes it.
  const bool secret_changed =
      !ct_str_eq(cfg->webhook_secret, st.webhook_secret);
  if (secret_changed) {
    st.webhook_secret.swap(cfg->webhook_secret);
  }
  const bool token_changed = st.sessions.rotate_token(std::move(cfg->ui_token));

  // Drop the UI Lua VM now; ensure_ui_lua() rebuilds it on the next request.
  if (st.ui_lua != nullptr) {
    yg_lua_close(st.ui_lua);
    st.ui_lua = nullptr;
  }
  const std::uint64_t gen =
      st.config_gen.fetch_add(1, std::memory_order_acq_rel) + 1;

  server_log("INFO",
             "config reloaded from " + st.config_path +
                 " (gen=" + std::to_string(gen) + " webhook_secret=" +
                 (secret_changed ? "changed" : "unchanged") + " ui_token=" +
                 (token_changed ? "rotated, sessions revoked" : "unchanged") +
                 "); listen_addr/workers/web_dir need a restart");
}

int run_server_impl(const YgServerOpts *opts) {
  if (opts == nullptr || opts->listen_addr == nullptr ||
      opts->lua_dir == nullptr) {
    server_log("ERROR", "invalid server options");
    return 1;
  }

  const std::string webhook_secret =
      opts->webhook_secret != nullptr ? opts->webhook_secret : "";
  if (webhook_secret.empty() && !opts->allow_unsigned) {
    server_log("ERROR",
               "GITHUB_WEBHOOK_SECRET is required (set "
               "YANOGAWA_ALLOW_UNSIGNED_WEBHOOK=1 only for local dev)");
    return 1;
  }

  int workers = opts->workers > 0 ? opts->workers : kDefaultWorkers;
  if (workers > kMaxWorkers) {
    workers = kMaxWorkers;
  }

  std::array<std::uint8_t, 16> salt{};
  if (!fill_random_bytes(salt)) {
    server_log("ERROR", "failed to generate random session salt");
    return 1;
  }

  g_stop_requested = 0;
  g_reload_requested = 0;
  (void)std::signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_stop_signal;
  (void)sigaction(SIGINT, &sa, nullptr);
  (void)sigaction(SIGTERM, &sa, nullptr);
  sa.sa_handler = handle_reload_signal;
  (void)sigaction(SIGHUP, &sa, nullptr);

  const char *debug_env = std::getenv("YG_HTTP_DEBUG");
  mg_log_set((debug_env != nullptr && debug_env[0] == '1') ? MG_LL_DEBUG
                                                           : MG_LL_NONE);

  ServerState st(opts->ui_token != nullptr ? opts->ui_token : "", salt);
  st.lua_dir = opts->lua_dir;
  st.web_dir = opts->web_dir != nullptr ? opts->web_dir : "";
  st.config_path = opts->config_path != nullptr ? opts->config_path : "";
  st.webhook_secret = webhook_secret;
  st.allow_unsigned = opts->allow_unsigned;
  st.workers = workers;

  struct mg_mgr mgr;
  mg_mgr_init(&mgr);
  auto free_mgr = make_scope_exit([&mgr]() { mg_mgr_free(&mgr); });

  struct mg_connection *listener =
      mg_http_listen(&mgr, opts->listen_addr, http_server_ev, &st);
  if (listener == nullptr) {
    server_log("ERROR",
               std::string("failed to listen on ") + opts->listen_addr);
    return 1;
  }

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(workers));
  for (int i = 0; i < workers; ++i) {
    threads.emplace_back(worker_main, &st, i + 1);
  }

  server_log("INFO", "Yanogawa webhook server listening on " +
                         std::string(opts->listen_addr) +
                         " (workers=" + std::to_string(workers) +
                         " lua_dir=" + st.lua_dir + ")");

  while (!g_stop_requested) {
    mg_mgr_poll(&mgr, 100);
    if (g_reload_requested) {
      g_reload_requested = 0;
      reload_config(st);
    }
  }

  server_log("INFO", "shutdown signal received; draining worker queue");
  free_mgr.dismiss();
  mg_mgr_free(&mgr);

  st.queue.stop();
  for (auto &t : threads) {
    if (t.joinable()) {
      t.join();
    }
  }

  server_log("INFO", "Yanogawa webhook server stopped cleanly");
  return 0;
}

} // namespace

extern "C" int yg_server_run(const YgServerOpts *opts) {
  return run_server_impl(opts);
}

#endif // !defined(_WIN32)
