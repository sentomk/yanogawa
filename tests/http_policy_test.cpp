#include "mod_http_policy.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #expr);                                                     \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

namespace {

using yanogawa::http::is_blocked_ipv4;
using yanogawa::http::is_blocked_ipv6;
using yanogawa::http::resolve_redirect;

std::array<std::uint8_t, 4> v4(std::uint8_t a, std::uint8_t b, std::uint8_t c,
                               std::uint8_t d) {
  return {a, b, c, d};
}

void test_ipv4_ssrf() {
  // Blocked ranges
  CHECK(is_blocked_ipv4(v4(0, 0, 0, 0)));
  CHECK(is_blocked_ipv4(v4(10, 0, 0, 1)));
  CHECK(is_blocked_ipv4(v4(100, 64, 0, 1)));
  CHECK(is_blocked_ipv4(v4(100, 127, 255, 254)));
  CHECK(is_blocked_ipv4(v4(127, 0, 0, 1)));
  CHECK(is_blocked_ipv4(v4(127, 255, 255, 254)));
  CHECK(is_blocked_ipv4(v4(169, 254, 169, 254)));
  CHECK(is_blocked_ipv4(v4(172, 16, 0, 1)));
  CHECK(is_blocked_ipv4(v4(172, 31, 255, 254)));
  CHECK(is_blocked_ipv4(v4(192, 168, 1, 1)));
  CHECK(is_blocked_ipv4(v4(224, 0, 0, 1)));
  CHECK(is_blocked_ipv4(v4(255, 255, 255, 255)));

  // Public addresses must be allowed
  CHECK(!is_blocked_ipv4(v4(1, 1, 1, 1)));
  CHECK(!is_blocked_ipv4(v4(8, 8, 8, 8)));
  CHECK(!is_blocked_ipv4(v4(100, 63, 255, 255)));
  CHECK(!is_blocked_ipv4(v4(100, 128, 0, 1)));
  CHECK(!is_blocked_ipv4(v4(172, 15, 255, 255)));
  CHECK(!is_blocked_ipv4(v4(172, 32, 0, 1)));
  CHECK(!is_blocked_ipv4(v4(140, 82, 121, 4)));
}

void test_ipv6_ssrf() {
  // :: and ::1
  std::array<std::uint8_t, 16> unspec{};
  CHECK(is_blocked_ipv6(unspec));

  std::array<std::uint8_t, 16> loopback{};
  loopback[15] = 1;
  CHECK(is_blocked_ipv6(loopback));

  // fc00::/7 (ULA) and fe80::/10 (link-local)
  std::array<std::uint8_t, 16> ula{};
  ula[0] = 0xFD;
  ula[15] = 1;
  CHECK(is_blocked_ipv6(ula));

  std::array<std::uint8_t, 16> ll{};
  ll[0] = 0xFE;
  ll[1] = 0x80;
  ll[15] = 1;
  CHECK(is_blocked_ipv6(ll));

  // IPv4-mapped ::ffff:169.254.169.254 (blocked) vs ::ffff:1.1.1.1 (allowed)
  std::array<std::uint8_t, 16> mapped_meta = {
      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 169, 254, 169, 254};
  CHECK(is_blocked_ipv6(mapped_meta));

  std::array<std::uint8_t, 16> mapped_pub = {0, 0, 0,    0,    0, 0, 0, 0,
                                             0, 0, 0xFF, 0xFF, 1, 1, 1, 1};
  CHECK(!is_blocked_ipv6(mapped_pub));

  // NAT64 64:ff9b::10.0.0.1 (blocked)
  std::array<std::uint8_t, 16> nat64_priv = {
      0x00, 0x64, 0xFF, 0x9B, 0, 0, 0, 0, 0, 0, 0, 0, 10, 0, 0, 1};
  CHECK(is_blocked_ipv6(nat64_priv));

  // Public IPv6 2606:4700:4700::1111
  std::array<std::uint8_t, 16> pub6 = {
      0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11};
  CHECK(!is_blocked_ipv6(pub6));
}

void test_redirects() {
  // Block HTTPS -> HTTP downgrade
  auto down = resolve_redirect("https://api.github.com/repos",
                               "http://api.github.com/repos");
  CHECK(!down.has_value());

  // Allow HTTPS -> HTTPS
  auto ok_abs = resolve_redirect("https://api.github.com/a",
                                 "https://objects.githubusercontent.com/b");
  CHECK(ok_abs.has_value() &&
        *ok_abs == "https://objects.githubusercontent.com/b");

  // Allow HTTP -> HTTPS upgrade
  auto up = resolve_redirect("http://example.com/a", "https://example.com/a");
  CHECK(up.has_value() && *up == "https://example.com/a");

  // Protocol-relative preserves https
  auto proto_rel =
      resolve_redirect("https://example.com/a", "//cdn.example.com/b");
  CHECK(proto_rel.has_value() && *proto_rel == "https://cdn.example.com/b");

  // Root-relative and path-relative preserve origin + port
  auto rel1 = resolve_redirect("https://example.com:8443/a/b", "/c?x=1");
  CHECK(rel1.has_value() && *rel1 == "https://example.com:8443/c?x=1");

  auto rel2 = resolve_redirect("https://example.com/a", "next");
  CHECK(rel2.has_value() && *rel2 == "https://example.com/next");

  // Block non-http(s) schemes and CRLF
  CHECK(!resolve_redirect("https://example.com/", "file:///etc/passwd")
             .has_value());
  CHECK(!resolve_redirect("https://example.com/", "gopher://127.0.0.1/")
             .has_value());
  CHECK(!resolve_redirect("https://example.com/", "/ok\r\nX-Evil: 1")
             .has_value());
}

} // namespace

int main() {
  test_ipv4_ssrf();
  test_ipv6_ssrf();
  test_redirects();
  std::puts("http policy C++23 tests ok");
  return 0;
}
