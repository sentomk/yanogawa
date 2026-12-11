#include "server_config.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <utility>

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #expr);                                                     \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

namespace {

using yanogawa::server::load_runtime_config;

std::string write_temp(const char *content) {
  char path[] = "/tmp/yg_server_config_test_XXXXXX";
  const int fd = ::mkstemp(path);
  CHECK(fd >= 0);
  std::FILE *fp = ::fdopen(fd, "wb");
  CHECK(fp != nullptr);
  std::fputs(content, fp);
  std::fclose(fp);
  return path;
}

void test_reads_file() {
  ::unsetenv("GITHUB_WEBHOOK_SECRET");
  ::unsetenv("YANOGAWA_UI_TOKEN");
  const std::string p =
      write_temp(R"({"ui_token":"ui-1","github":{"webhook_secret":"wh-1"}})");
  auto cfg = load_runtime_config(p.c_str());
  CHECK(cfg.has_value());
  CHECK(cfg->ui_token == "ui-1");
  CHECK(cfg->webhook_secret == "wh-1");
  ::unlink(p.c_str());
}

void test_env_overrides_file() {
  const std::string p =
      write_temp(R"({"ui_token":"ui-1","github":{"webhook_secret":"wh-1"}})");
  ::setenv("GITHUB_WEBHOOK_SECRET", "wh-env", 1);
  ::setenv("YANOGAWA_UI_TOKEN", "", 1); // empty env does not override
  auto cfg = load_runtime_config(p.c_str());
  CHECK(cfg.has_value());
  CHECK(cfg->webhook_secret == "wh-env");
  CHECK(cfg->ui_token == "ui-1");
  ::unsetenv("GITHUB_WEBHOOK_SECRET");
  ::unsetenv("YANOGAWA_UI_TOKEN");
  ::unlink(p.c_str());
}

void test_missing_fields_are_empty() {
  const std::string p = write_temp(R"({"github":{"webhook_secret":42}})");
  auto cfg = load_runtime_config(p.c_str());
  CHECK(cfg.has_value());
  CHECK(cfg->webhook_secret.empty());
  CHECK(cfg->ui_token.empty());
  ::unlink(p.c_str());
}

void test_errors() {
  CHECK(!load_runtime_config(nullptr).has_value());
  CHECK(!load_runtime_config("").has_value());
  CHECK(!load_runtime_config("/nonexistent/yanogawa.json").has_value());

  const std::string bad = write_temp("{ not json");
  auto r1 = load_runtime_config(bad.c_str());
  CHECK(!r1.has_value());
  CHECK(!r1.error().empty());
  ::unlink(bad.c_str());

  const std::string arr = write_temp("[1,2,3]");
  CHECK(!load_runtime_config(arr.c_str()).has_value());
  ::unlink(arr.c_str());
}

} // namespace

void test_move_transfers_secrets() {
  ::unsetenv("GITHUB_WEBHOOK_SECRET");
  ::unsetenv("YANOGAWA_UI_TOKEN");
  const std::string p =
      write_temp(R"({"ui_token":"ui-1","github":{"webhook_secret":"wh-1"}})");
  auto cfg = load_runtime_config(p.c_str());
  CHECK(cfg.has_value());
  // Moving out (as reload_config does) must leave the destination intact;
  // the moved-from source is still zeroized safely by its destructor.
  yanogawa::server::RuntimeConfig moved = std::move(*cfg);
  CHECK(moved.ui_token == "ui-1");
  CHECK(moved.webhook_secret == "wh-1");
  yanogawa::server::RuntimeConfig assigned;
  assigned = std::move(moved);
  CHECK(assigned.ui_token == "ui-1");
  CHECK(assigned.webhook_secret == "wh-1");
  ::unlink(p.c_str());
}

int main() {
  test_reads_file();
  test_env_overrides_file();
  test_missing_fields_are_empty();
  test_errors();
  test_move_transfers_secrets();
  std::puts("server config C++23 tests ok");
  return 0;
}
