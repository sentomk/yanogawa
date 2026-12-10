#ifndef YANOGAWA_MOD_HTTP_POLICY_HPP
#define YANOGAWA_MOD_HTTP_POLICY_HPP

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace yanogawa::http {

inline bool has_crlf(std::string_view s) noexcept {
  return s.find_first_of("\r\n") != std::string_view::npos;
}

inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

inline bool is_blocked_ipv4(std::span<const std::uint8_t, 4> ip) noexcept {
  const std::uint8_t a = ip[0];
  const std::uint8_t b = ip[1];
  const std::uint8_t c = ip[2];

  if (a == 0) {
    return true; // 0.0.0.0/8 (unspecified)
  }
  if (a == 10) {
    return true; // 10.0.0.0/8 (RFC 1918)
  }
  if (a == 100 && (b & 0xC0u) == 64u) {
    return true; // 100.64.0.0/10 (CGNAT)
  }
  if (a == 127) {
    return true; // 127.0.0.0/8 (loopback)
  }
  if (a == 169 && b == 254) {
    return true; // 169.254.0.0/16 (link-local & cloud metadata)
  }
  if (a == 172 && b >= 16 && b <= 31) {
    return true; // 172.16.0.0/12 (RFC 1918)
  }
  if (a == 192 && b == 0 && c == 0) {
    return true; // 192.0.0.0/24 (IETF protocol assignments)
  }
  if (a == 192 && b == 168) {
    return true; // 192.168.0.0/16 (RFC 1918)
  }
  if (a == 198 && (b == 18 || b == 19)) {
    return true; // 198.18.0.0/15 (benchmarking)
  }
  if (a >= 224) {
    return true; // 224.0.0.0/4 (multicast) & 240.0.0.0/4 (reserved/broadcast)
  }
  return false;
}

inline bool is_blocked_ipv6(std::span<const std::uint8_t, 16> ip) noexcept {
  bool all_zero = true;
  for (std::size_t i = 0; i < 15; ++i) {
    if (ip[i] != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero && (ip[15] == 0 || ip[15] == 1)) {
    return true; // ::/128 (unspecified) and ::1/128 (loopback)
  }

  // IPv4-mapped IPv6: ::ffff:0:0/96
  bool v4_mapped = true;
  for (std::size_t i = 0; i < 10; ++i) {
    if (ip[i] != 0) {
      v4_mapped = false;
      break;
    }
  }
  if (v4_mapped && ip[10] == 0xFF && ip[11] == 0xFF) {
    return is_blocked_ipv4(ip.subspan<12, 4>());
  }

  // NAT64 well-known prefix: 64:ff9b::/96
  if (ip[0] == 0x00 && ip[1] == 0x64 && ip[2] == 0xFF && ip[3] == 0x9B) {
    bool mid_zero = true;
    for (std::size_t i = 4; i < 12; ++i) {
      if (ip[i] != 0) {
        mid_zero = false;
        break;
      }
    }
    if (mid_zero) {
      return is_blocked_ipv4(ip.subspan<12, 4>());
    }
  }

  if ((ip[0] & 0xFEu) == 0xFCu) {
    return true; // fc00::/7 (ULA private)
  }
  if (ip[0] == 0xFE && (ip[1] & 0xC0u) == 0x80u) {
    return true; // fe80::/10 (link-local)
  }
  if (ip[0] == 0xFF) {
    return true; // ff00::/8 (multicast)
  }
  return false;
}

inline bool is_https_url(std::string_view url) noexcept {
  return url.size() >= 8 && ascii_ieq(url.substr(0, 8), "https://");
}

inline bool is_http_url(std::string_view url) noexcept {
  return url.size() >= 7 && ascii_ieq(url.substr(0, 7), "http://");
}

inline bool has_explicit_scheme(std::string_view loc) noexcept {
  if (loc.empty() || !std::isalpha(static_cast<unsigned char>(loc[0]))) {
    return false;
  }
  for (std::size_t i = 1; i < loc.size(); ++i) {
    unsigned char ch = static_cast<unsigned char>(loc[i]);
    if (ch == ':') {
      return true;
    }
    if (!std::isalnum(ch) && ch != '+' && ch != '-' && ch != '.') {
      return false;
    }
  }
  return false;
}

inline std::string_view extract_origin(std::string_view url) noexcept {
  const std::size_t sep = url.find("://");
  if (sep == std::string_view::npos) {
    return {};
  }
  const std::size_t host_start = sep + 3;
  const std::size_t path_start = url.find_first_of("/?#", host_start);
  if (path_start == std::string_view::npos) {
    return url;
  }
  return url.substr(0, path_start);
}

inline std::expected<std::string, const char *>
resolve_redirect(std::string_view base_url, std::string_view location) {
  if (location.empty() || has_crlf(location)) {
    return std::unexpected("invalid redirect Location header");
  }

  const bool base_https = is_https_url(base_url);
  std::string next;

  if (is_https_url(location) || is_http_url(location)) {
    next.assign(location);
  } else if (location.starts_with("//")) {
    next = base_https ? "https:" : "http:";
    next.append(location);
  } else if (has_explicit_scheme(location)) {
    return std::unexpected("redirect to unsupported URL scheme");
  } else {
    const std::string_view origin = extract_origin(base_url);
    if (origin.empty()) {
      return std::unexpected("invalid base URL for redirect");
    }
    next.assign(origin);
    if (!location.starts_with('/')) {
      next.push_back('/');
    }
    next.append(location);
  }

  if (base_https && !is_https_url(next)) {
    return std::unexpected("refused redirect downgrade from https to http");
  }
  return next;
}

} // namespace yanogawa::http

#endif // YANOGAWA_MOD_HTTP_POLICY_HPP
