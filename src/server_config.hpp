#ifndef YANOGAWA_SERVER_CONFIG_HPP
#define YANOGAWA_SERVER_CONFIG_HPP

#include "util/raii.hpp"

#include <cstdlib>
#include <expected>
#include <string>

#include "mbedtls/platform_util.h"
#include "yyjson.h"

namespace yanogawa::server {

/*
 * The slice of yanogawa.json owned by the C++ HTTP thread. Everything else
 * (models, automation flags, GitHub App credentials) is re-read by Lua
 * `config.load()` on every job, so it follows the file without C++ help.
 * Secrets are wiped when the struct dies, so a swapped-out value never lingers.
 */
struct RuntimeConfig {
  std::string webhook_secret;
  std::string ui_token;

  RuntimeConfig() = default;
  ~RuntimeConfig() noexcept {
    mbedtls_platform_zeroize(webhook_secret.data(), webhook_secret.size());
    mbedtls_platform_zeroize(ui_token.data(), ui_token.size());
  }

  RuntimeConfig(RuntimeConfig &&) noexcept = default;
  RuntimeConfig &operator=(RuntimeConfig &&) noexcept = default;

  RuntimeConfig(const RuntimeConfig &) = delete;
  RuntimeConfig &operator=(const RuntimeConfig &) = delete;
};

namespace detail {

inline std::string json_str(yyjson_val *obj, const char *key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return {};
  }
  yyjson_val *v = yyjson_obj_get(obj, key);
  if (v == nullptr || !yyjson_is_str(v)) {
    return {};
  }
  return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

inline void apply_env_override(std::string &dst, const char *env_name) {
  const char *v = std::getenv(env_name);
  if (v != nullptr && v[0] != '\0') {
    mbedtls_platform_zeroize(dst.data(), dst.size());
    dst = v;
  }
}

} // namespace detail

// Same precedence as main.c run_serve_cmd(): environment > yanogawa.json.
inline std::expected<RuntimeConfig, std::string>
load_runtime_config(const char *path) {
  if (path == nullptr || path[0] == '\0') {
    return std::unexpected(std::string("no config path"));
  }

  yyjson_read_err err{};
  yyjson_doc *doc = yyjson_read_file(path, 0, nullptr, &err);
  if (doc == nullptr) {
    return std::unexpected(std::string("failed to read '") + path +
                           "': " + (err.msg != nullptr ? err.msg : "error"));
  }
  auto free_doc = make_scope_exit([doc]() { yyjson_doc_free(doc); });

  yyjson_val *root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    return std::unexpected(std::string("config '") + path +
                           "' must be a JSON object");
  }

  RuntimeConfig cfg;
  cfg.webhook_secret =
      detail::json_str(yyjson_obj_get(root, "github"), "webhook_secret");
  cfg.ui_token = detail::json_str(root, "ui_token");
  detail::apply_env_override(cfg.webhook_secret, "GITHUB_WEBHOOK_SECRET");
  detail::apply_env_override(cfg.ui_token, "YANOGAWA_UI_TOKEN");
  return cfg;
}

} // namespace yanogawa::server

#endif
