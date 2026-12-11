#include "server_auth.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #expr);                                                     \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

namespace {

using yanogawa::server::BoundedQueue;
using yanogawa::server::ct_str_eq;
using yanogawa::server::extract_cookie_value;
using yanogawa::server::http_reason_phrase;
using yanogawa::server::is_safe_header_token;
using yanogawa::server::LoginRateLimiter;
using yanogawa::server::SessionManager;

void test_http_helpers() {
  CHECK(std::strcmp(http_reason_phrase(200), "OK") == 0);
  CHECK(std::strcmp(http_reason_phrase(401), "Unauthorized") == 0);
  CHECK(std::strcmp(http_reason_phrase(404), "Not Found") == 0);
  CHECK(std::strcmp(http_reason_phrase(429), "Too Many Requests") == 0);
  CHECK(std::strcmp(http_reason_phrase(500), "Internal Server Error") == 0);
  CHECK(std::strcmp(http_reason_phrase(503), "Service Unavailable") == 0);

  CHECK(ct_str_eq("secret-token", "secret-token"));
  CHECK(!ct_str_eq("secret-token", "secret-tokeN"));
  CHECK(!ct_str_eq("secret", "secret2"));

  auto c1 = extract_cookie_value("foo=1; yg_session=abc.123.def; bar=2",
                                 "yg_session");
  CHECK(c1.has_value() && *c1 == "abc.123.def");
  auto c2 = extract_cookie_value("yg_session=only", "yg_session");
  CHECK(c2.has_value() && *c2 == "only");
  CHECK(!extract_cookie_value("other=1; yg_session_x=2", "yg_session")
             .has_value());

  CHECK(is_safe_header_token("pull_request"));
  CHECK(is_safe_header_token("abc-123.def_456"));
  CHECK(!is_safe_header_token(""));
  CHECK(!is_safe_header_token("bad\r\nheader"));
}

void test_bounded_queue() {
  BoundedQueue<int> q(4);
  CHECK(q.push(1));
  CHECK(q.push(2));
  CHECK(q.push(3));
  CHECK(q.push(4));
  CHECK(!q.push(5)); // bounded

  auto st = q.stats();
  CHECK(st.queued == 4 && st.inflight == 0);

  std::atomic<int> sum{0};
  std::thread consumer([&]() {
    while (auto v = q.pop()) {
      sum.fetch_add(*v);
      q.finish_one();
    }
  });

  q.stop();
  CHECK(!q.push(6));
  consumer.join();

  CHECK(sum.load() == 10);
  st = q.stats();
  CHECK(st.queued == 0 && st.inflight == 0);
}

void test_login_rate_limiter() {
  LoginRateLimiter lim(3, 10000, 4);
  CHECK(lim.retry_after_ms("1.2.3.4", 1000) == 0);

  lim.record_failure("1.2.3.4", 1000);
  lim.record_failure("1.2.3.4", 2000);
  CHECK(lim.retry_after_ms("1.2.3.4", 2500) == 0);

  lim.record_failure("1.2.3.4", 3000);
  const std::uint64_t wait_ms = lim.retry_after_ms("1.2.3.4", 3500);
  CHECK(wait_ms == 7500); // oldest (1000) + 10000 - 3500

  // Independent IP is unaffected
  CHECK(lim.retry_after_ms("5.6.7.8", 3500) == 0);

  // After oldest expires out of window, allowed again
  CHECK(lim.retry_after_ms("1.2.3.4", 11001) == 0);

  // Success clears failures
  lim.record_failure("9.9.9.9", 100);
  lim.record_failure("9.9.9.9", 200);
  lim.record_failure("9.9.9.9", 300);
  CHECK(lim.retry_after_ms("9.9.9.9", 400) > 0);
  lim.record_success("9.9.9.9");
  CHECK(lim.retry_after_ms("9.9.9.9", 400) == 0);

  // Bounded bucket table stays within max_buckets
  for (int i = 0; i < 10; ++i) {
    lim.record_failure("10.0.0." + std::to_string(i), 20000);
  }
  CHECK(lim.bucket_count() <= 4);
}

void test_session_manager() {
  const std::array<std::uint8_t, 16> salt1 = {1, 2,  3,  4,  5,  6,  7,  8,
                                              9, 10, 11, 12, 13, 14, 15, 16};
  const std::array<std::uint8_t, 16> salt2 = {16, 15, 14, 13, 12, 11, 10, 9,
                                              8,  7,  6,  5,  4,  3,  2,  1};

  SessionManager sm("top-secret-ui-token", salt1, 3600);
  CHECK(sm.enabled());
  CHECK(sm.verify_bearer_token("top-secret-ui-token"));
  CHECK(!sm.verify_bearer_token("wrong-token"));

  auto cookie = sm.issue(10000);
  CHECK(cookie.has_value());
  CHECK(sm.verify_cookie(*cookie, 10000));
  CHECK(sm.verify_cookie(*cookie, 13599));
  // Expired
  CHECK(!sm.verify_cookie(*cookie, 13600));

  // Tampered signature rejected
  std::string tampered = *cookie;
  tampered.back() = (tampered.back() == '0') ? '1' : '0';
  CHECK(!sm.verify_cookie(tampered, 10001));

  // Different process salt rejects old cookie (simulates restart)
  SessionManager restarted("top-secret-ui-token", salt2, 3600);
  CHECK(!restarted.verify_cookie(*cookie, 10001));

  // Explicit logout revokes current generation
  sm.revoke_all();
  CHECK(!sm.verify_cookie(*cookie, 10001));

  auto cookie2 = sm.issue(10002);
  CHECK(cookie2.has_value());
  CHECK(sm.verify_cookie(*cookie2, 10002));
}

void test_session_rotate_token() {
  const std::array<std::uint8_t, 16> salt = {1, 2,  3,  4,  5,  6,  7,  8,
                                             9, 10, 11, 12, 13, 14, 15, 16};
  SessionManager sm("token-a", salt, 3600);
  auto cookie = sm.issue(10000);
  CHECK(cookie.has_value());
  const auto gen0 = sm.generation();

  // Same token: no-op, existing sessions survive.
  CHECK(!sm.rotate_token("token-a"));
  CHECK(sm.generation() == gen0);
  CHECK(sm.verify_cookie(*cookie, 10001));

  // New token: old bearer + old cookies rejected, new token works.
  CHECK(sm.rotate_token("token-b"));
  CHECK(sm.generation() == gen0 + 1);
  CHECK(!sm.verify_bearer_token("token-a"));
  CHECK(sm.verify_bearer_token("token-b"));
  CHECK(!sm.verify_cookie(*cookie, 10001));
  auto fresh = sm.issue(10002);
  CHECK(fresh.has_value());
  CHECK(sm.verify_cookie(*fresh, 10003));

  // Reverting to the old token does not resurrect old cookies.
  CHECK(sm.rotate_token("token-a"));
  CHECK(!sm.verify_cookie(*cookie, 10001));
  CHECK(!sm.verify_cookie(*fresh, 10003)); // issued under token-b

  // Empty token disables console auth.
  CHECK(sm.rotate_token(""));
  CHECK(!sm.enabled());
}

} // namespace

int main() {
  test_http_helpers();
  test_bounded_queue();
  test_login_rate_limiter();
  test_session_manager();
  test_session_rotate_token();
  std::puts("server auth C++23 tests ok");
  return 0;
}
