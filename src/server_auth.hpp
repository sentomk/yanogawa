#ifndef YANOGAWA_SERVER_AUTH_HPP
#define YANOGAWA_SERVER_AUTH_HPP

#include <array>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#if defined(__APPLE__)
#include <stdlib.h>
#elif defined(__linux__)
#include <sys/random.h>
#endif

namespace yanogawa::server {

inline bool ct_str_eq(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

inline bool is_safe_header_token(std::string_view s) noexcept {
  if (s.empty() || s.size() > 128) {
    return false;
  }
  for (char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    if (!(std::isalnum(u) || ch == '-' || ch == '_' || ch == '.')) {
      return false;
    }
  }
  return true;
}

inline const char *http_reason_phrase(int status) noexcept {
  switch (status) {
  case 200:
    return "OK";
  case 201:
    return "Created";
  case 202:
    return "Accepted";
  case 204:
    return "No Content";
  case 301:
    return "Moved Permanently";
  case 302:
    return "Found";
  case 304:
    return "Not Modified";
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 409:
    return "Conflict";
  case 413:
    return "Payload Too Large";
  case 422:
    return "Unprocessable Content";
  case 429:
    return "Too Many Requests";
  case 500:
    return "Internal Server Error";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  case 504:
    return "Gateway Timeout";
  default:
    if (status >= 200 && status < 300) {
      return "OK";
    }
    if (status >= 400 && status < 500) {
      return "Client Error";
    }
    if (status >= 500 && status < 600) {
      return "Server Error";
    }
    return "OK";
  }
}

inline std::optional<std::string_view>
extract_cookie_value(std::string_view cookie_hdr,
                     std::string_view name) noexcept {
  std::size_t pos = 0;
  while (pos < cookie_hdr.size()) {
    while (pos < cookie_hdr.size() &&
           (cookie_hdr[pos] == ' ' || cookie_hdr[pos] == ';' ||
            cookie_hdr[pos] == '\t')) {
      ++pos;
    }
    const std::size_t semi = cookie_hdr.find(';', pos);
    const std::size_t end =
        semi == std::string_view::npos ? cookie_hdr.size() : semi;
    std::string_view item = cookie_hdr.substr(pos, end - pos);
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
      item.remove_suffix(1);
    }
    const std::size_t eq = item.find('=');
    if (eq != std::string_view::npos && item.substr(0, eq) == name) {
      return item.substr(eq + 1);
    }
    pos = end;
  }
  return std::nullopt;
}

inline std::string bytes_to_hex(std::span<const std::uint8_t> bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(bytes.size() * 2);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    out[i * 2] = kHex[(bytes[i] >> 4) & 0x0Fu];
    out[i * 2 + 1] = kHex[bytes[i] & 0x0Fu];
  }
  return out;
}

inline bool fill_random_bytes(std::span<std::uint8_t> out) noexcept {
#if defined(__APPLE__)
  arc4random_buf(out.data(), out.size());
  return true;
#elif defined(__linux__)
  std::size_t off = 0;
  while (off < out.size()) {
    const ssize_t n = ::getrandom(out.data() + off, out.size() - off, 0);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
      continue;
    }
    break;
  }
  if (off == out.size()) {
    return true;
  }
#endif
  std::FILE *fp = std::fopen("/dev/urandom", "rb");
  if (fp == nullptr) {
    return false;
  }
  const std::size_t nr = std::fread(out.data(), 1, out.size(), fp);
  std::fclose(fp);
  return nr == out.size();
}

struct QueueStats {
  std::size_t queued = 0;
  std::size_t inflight = 0;
};

template <typename T> class BoundedQueue {
public:
  explicit BoundedQueue(std::size_t max_size) noexcept : max_size_(max_size) {}

  BoundedQueue(const BoundedQueue &) = delete;
  BoundedQueue &operator=(const BoundedQueue &) = delete;

  bool push(T item) {
    std::lock_guard<std::mutex> lock(mu_);
    if (stopping_ || items_.size() >= max_size_) {
      return false;
    }
    items_.push_back(std::move(item));
    cv_.notify_one();
    return true;
  }

  std::optional<T> pop() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this]() { return !items_.empty() || stopping_; });
    if (items_.empty()) {
      return std::nullopt;
    }
    T item = std::move(items_.front());
    items_.pop_front();
    ++inflight_;
    return item;
  }

  void finish_one() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    if (inflight_ > 0) {
      --inflight_;
    }
  }

  void stop() noexcept {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stopping_ = true;
    }
    cv_.notify_all();
  }

  QueueStats stats() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return QueueStats{items_.size(), inflight_};
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<T> items_;
  std::size_t max_size_ = 256;
  std::size_t inflight_ = 0;
  bool stopping_ = false;
};

/*
 * In-memory sliding-window failed-login rate limiter keyed by client IP.
 */
class LoginRateLimiter {
public:
  LoginRateLimiter(std::size_t max_failures = 5,
                   std::uint64_t window_ms = 60000,
                   std::size_t max_buckets = 1024) noexcept
      : max_failures_(max_failures), window_ms_(window_ms),
        max_buckets_(max_buckets) {}

  // Returns remaining lockout milliseconds if blocked, or 0 if allowed.
  std::uint64_t retry_after_ms(std::string_view key, std::uint64_t now_ms) {
    auto it = buckets_.find(std::string(key));
    if (it == buckets_.end()) {
      return 0;
    }
    prune_bucket(it->second, now_ms);
    if (it->second.empty()) {
      buckets_.erase(it);
      return 0;
    }
    if (it->second.size() < max_failures_) {
      return 0;
    }
    const std::uint64_t oldest = it->second.front();
    const std::uint64_t expire_at = oldest + window_ms_;
    return expire_at > now_ms ? (expire_at - now_ms) : 1;
  }

  void record_failure(std::string_view key, std::uint64_t now_ms) {
    if (buckets_.size() >= max_buckets_) {
      prune_all(now_ms);
      if (buckets_.size() >= max_buckets_) {
        buckets_.erase(buckets_.begin());
      }
    }
    auto &dq = buckets_[std::string(key)];
    prune_bucket(dq, now_ms);
    dq.push_back(now_ms);
  }

  void record_success(std::string_view key) {
    buckets_.erase(std::string(key));
  }

  std::size_t bucket_count() const noexcept { return buckets_.size(); }

private:
  void prune_bucket(std::deque<std::uint64_t> &dq,
                    std::uint64_t now_ms) const noexcept {
    while (!dq.empty() && now_ms >= dq.front() &&
           (now_ms - dq.front()) >= window_ms_) {
      dq.pop_front();
    }
  }

  void prune_all(std::uint64_t now_ms) {
    for (auto it = buckets_.begin(); it != buckets_.end();) {
      prune_bucket(it->second, now_ms);
      if (it->second.empty()) {
        it = buckets_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::size_t max_failures_;
  std::uint64_t window_ms_;
  std::size_t max_buckets_;
  std::unordered_map<std::string, std::deque<std::uint64_t>> buckets_;
};

/*
 * Revocable signed console UI session manager.
 * Cookie format: "<gen_dec>.<exp_unix>.<hmac_sha256_hex>"
 * Signed with HMAC-SHA256(ui_token,
 * "yanogawa-ui-session-v2:<salt>:<gen>:<exp>"). Restarting the process rotates
 * the 128-bit random salt; calling revoke_all() bumps the generation so logout
 * immediately invalidates existing cookies.
 */
class SessionManager {
public:
  static constexpr std::int64_t kDefaultTtlSecs = 30LL * 24 * 3600;

  SessionManager(std::string token, std::array<std::uint8_t, 16> salt,
                 std::int64_t ttl_secs = kDefaultTtlSecs)
      : token_(std::move(token)), salt_(salt), salt_hex_(bytes_to_hex(salt_)),
        ttl_secs_(ttl_secs) {}

  ~SessionManager() noexcept {
    if (!token_.empty()) {
      mbedtls_platform_zeroize(token_.data(), token_.size());
    }
    mbedtls_platform_zeroize(salt_.data(), salt_.size());
    if (!salt_hex_.empty()) {
      mbedtls_platform_zeroize(salt_hex_.data(), salt_hex_.size());
    }
  }

  SessionManager(const SessionManager &) = delete;
  SessionManager &operator=(const SessionManager &) = delete;

  bool enabled() const noexcept { return !token_.empty(); }
  std::int64_t ttl_secs() const noexcept { return ttl_secs_; }
  std::uint64_t generation() const noexcept { return generation_; }

  bool verify_bearer_token(std::string_view candidate) const noexcept {
    return !token_.empty() && ct_str_eq(candidate, token_);
  }

  void revoke_all() noexcept { ++generation_; }

  // Swap in a new console token (SIGHUP reload). Returns true if changed.
  // A change also bumps the generation, so cookies signed under the old token
  // stay dead even if the operator later reverts to it. Old bytes are wiped.
  bool rotate_token(std::string token) noexcept {
    if (ct_str_eq(token, token_)) {
      mbedtls_platform_zeroize(token.data(), token.size());
      return false;
    }
    token_.swap(token);
    ++generation_;
    mbedtls_platform_zeroize(token.data(), token.size());
    return true;
  }

  std::optional<std::string> issue(std::int64_t now_unix) const {
    if (token_.empty()) {
      return std::nullopt;
    }
    const std::int64_t exp = now_unix + ttl_secs_;
    const std::string gen_str = std::to_string(generation_);
    const std::string exp_str = std::to_string(exp);
    auto sig = sign_fields(gen_str, exp_str);
    if (!sig) {
      return std::nullopt;
    }
    return gen_str + "." + exp_str + "." + *sig;
  }

  bool verify_cookie(std::string_view value, std::int64_t now_unix) const {
    if (token_.empty()) {
      return false;
    }
    const std::size_t dot1 = value.find('.');
    if (dot1 == std::string_view::npos || dot1 == 0) {
      return false;
    }
    const std::size_t dot2 = value.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos || dot2 <= dot1 + 1) {
      return false;
    }

    const std::string_view gen_sv = value.substr(0, dot1);
    const std::string_view exp_sv = value.substr(dot1 + 1, dot2 - dot1 - 1);
    const std::string_view sig_sv = value.substr(dot2 + 1);
    if (sig_sv.size() != 64) {
      return false;
    }

    std::uint64_t gen = 0;
    auto [gptr, gec] =
        std::from_chars(gen_sv.data(), gen_sv.data() + gen_sv.size(), gen);
    if (gec != std::errc{} || gptr != gen_sv.data() + gen_sv.size()) {
      return false;
    }
    if (gen != generation_) {
      return false;
    }

    std::int64_t exp = 0;
    auto [eptr, eec] =
        std::from_chars(exp_sv.data(), exp_sv.data() + exp_sv.size(), exp);
    if (eec != std::errc{} || eptr != exp_sv.data() + exp_sv.size()) {
      return false;
    }
    if (now_unix >= exp) {
      return false;
    }

    auto expected = sign_fields(gen_sv, exp_sv);
    if (!expected) {
      return false;
    }
    return ct_str_eq(sig_sv, *expected);
  }

private:
  std::optional<std::string> sign_fields(std::string_view gen_sv,
                                         std::string_view exp_sv) const {
    std::string payload = "yanogawa-ui-session-v2:";
    payload.append(salt_hex_);
    payload.push_back(':');
    payload.append(gen_sv);
    payload.push_back(':');
    payload.append(exp_sv);

    // RFC 2104 HMAC-SHA256 using Mbed TLS SHA-256 directly.
    std::array<std::uint8_t, 64> key_block{};
    if (token_.size() > key_block.size()) {
      if (mbedtls_sha256(reinterpret_cast<const unsigned char *>(token_.data()),
                         token_.size(), key_block.data(), 0) != 0) {
        return std::nullopt;
      }
    } else {
      std::memcpy(key_block.data(), token_.data(), token_.size());
    }

    std::array<std::uint8_t, 64> ipad{};
    std::array<std::uint8_t, 64> opad{};
    for (std::size_t i = 0; i < 64; ++i) {
      ipad[i] = static_cast<std::uint8_t>(key_block[i] ^ 0x36u);
      opad[i] = static_cast<std::uint8_t>(key_block[i] ^ 0x5Cu);
    }

    std::array<std::uint8_t, 32> inner_hash{};
    std::array<std::uint8_t, 32> mac{};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    const bool ok =
        mbedtls_sha256_starts(&ctx, 0) == 0 &&
        mbedtls_sha256_update(&ctx, ipad.data(), ipad.size()) == 0 &&
        mbedtls_sha256_update(
            &ctx, reinterpret_cast<const unsigned char *>(payload.data()),
            payload.size()) == 0 &&
        mbedtls_sha256_finish(&ctx, inner_hash.data()) == 0 &&
        mbedtls_sha256_starts(&ctx, 0) == 0 &&
        mbedtls_sha256_update(&ctx, opad.data(), opad.size()) == 0 &&
        mbedtls_sha256_update(&ctx, inner_hash.data(), inner_hash.size()) ==
            0 &&
        mbedtls_sha256_finish(&ctx, mac.data()) == 0;
    mbedtls_sha256_free(&ctx);

    mbedtls_platform_zeroize(key_block.data(), key_block.size());
    mbedtls_platform_zeroize(ipad.data(), ipad.size());
    mbedtls_platform_zeroize(opad.data(), opad.size());
    mbedtls_platform_zeroize(inner_hash.data(), inner_hash.size());

    if (!ok) {
      return std::nullopt;
    }
    return bytes_to_hex(mac);
  }

  std::string token_;
  std::array<std::uint8_t, 16> salt_{};
  std::string salt_hex_;
  std::uint64_t generation_ = 1;
  std::int64_t ttl_secs_ = kDefaultTtlSecs;
};

} // namespace yanogawa::server

#endif // YANOGAWA_SERVER_AUTH_HPP
