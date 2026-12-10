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

#include "mod_http.h"
#include "mod_http_policy.hpp"
#include "util/raii.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

extern "C" {
#include "lauxlib.h"
}

#include "mbedtls/x509_crt.h"
#include "mongoose.h"

namespace {

namespace yg = yanogawa;

using yg::make_scope_exit;
using yg::http::ascii_ieq;
using yg::http::has_crlf;
using yg::http::is_blocked_ipv4;
using yg::http::is_blocked_ipv6;
using yg::http::is_http_url;
using yg::http::is_https_url;
using yg::http::resolve_redirect;

constexpr std::uint32_t kDefaultTimeoutMs = 30000u;
constexpr std::size_t kDefaultMaxBody = 4u * 1024u * 1024u;
constexpr int kMaxRedirects = 5;

/*
 * Thread-safe cached CA bundle loader.
 * Mongoose's MG_TLS_MBED wrapper treats any non-zero return from
 * mbedtls_x509_crt_parse as a fatal error, whereas system CA bundles often
 * include legacy certificates that Mbed TLS skips (returning > 0). Filtering
 * each PEM block once keeps only valid certificates and guarantees rc == 0.
 */
std::mutex g_ca_mutex;
std::string g_default_ca_pem;
bool g_default_ca_tried = false;

std::optional<std::string> read_entire_file(const char *path) {
  std::FILE *fp = std::fopen(path, "rb");
  if (fp == nullptr) {
    return std::nullopt;
  }
  auto close_fp = make_scope_exit([fp]() { std::fclose(fp); });

  if (std::fseek(fp, 0, SEEK_END) != 0) {
    return std::nullopt;
  }
  const long sz = std::ftell(fp);
  if (sz <= 0 || sz > 32L * 1024L * 1024L) {
    return std::nullopt;
  }
  if (std::fseek(fp, 0, SEEK_SET) != 0) {
    return std::nullopt;
  }

  std::string out(static_cast<std::size_t>(sz), '\0');
  const std::size_t n = std::fread(out.data(), 1, out.size(), fp);
  out.resize(n);
  return out;
}

std::optional<std::string> filter_pem_bundle(std::string_view raw) {
  constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
  constexpr std::string_view kEnd = "-----END CERTIFICATE-----";

  std::string clean;
  clean.reserve(raw.size() + 2);

  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t b = raw.find(kBegin, pos);
    if (b == std::string_view::npos) {
      break;
    }
    const std::size_t e_tag = raw.find(kEnd, b);
    if (e_tag == std::string_view::npos) {
      break;
    }
    std::size_t e = e_tag + kEnd.size();
    while (e < raw.size() && (raw[e] == '\r' || raw[e] == '\n')) {
      ++e;
    }

    std::string block(raw.substr(b, e - b));
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    const int rc = mbedtls_x509_crt_parse(
        &crt, reinterpret_cast<const unsigned char *>(block.c_str()),
        block.size() + 1);
    mbedtls_x509_crt_free(&crt);

    if (rc == 0) {
      clean.append(block);
      if (!clean.empty() && clean.back() != '\n') {
        clean.push_back('\n');
      }
    }
    pos = e;
  }

  if (clean.empty()) {
    return std::nullopt;
  }
  return clean;
}

std::optional<std::string> load_ca_file(const char *path) {
  auto raw = read_entire_file(path);
  if (!raw) {
    return std::nullopt;
  }
  return filter_pem_bundle(*raw);
}

std::string_view get_default_ca_bundle() {
  std::lock_guard<std::mutex> lock(g_ca_mutex);
  if (!g_default_ca_tried) {
    g_default_ca_tried = true;
    const char *candidates[] = {
        std::getenv("YG_CA_BUNDLE"),          std::getenv("SSL_CERT_FILE"),
        "/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem",
        "/etc/pki/tls/certs/ca-bundle.crt",   "/etc/ssl/ca-bundle.pem",
    };
    for (const char *p : candidates) {
      if (p != nullptr && p[0] != '\0') {
        if (auto pem = load_ca_file(p)) {
          g_default_ca_pem = std::move(*pem);
          break;
        }
      }
    }
  }
  return g_default_ca_pem;
}

/*
 * Bounded response body sink supporting both head-cap and streaming tail-cap.
 */
class BodySink {
public:
  BodySink(bool tail_mode, std::size_t max_bytes) noexcept
      : tail_mode_(tail_mode), max_bytes_(max_bytes) {}

  bool tail_mode() const noexcept { return tail_mode_; }
  bool truncated() const noexcept { return truncated_; }

  void write(std::string_view chunk) {
    if (chunk.empty()) {
      return;
    }
    if (max_bytes_ == 0) {
      truncated_ = true;
      return;
    }

    if (!tail_mode_) {
      if (buf_.size() >= max_bytes_) {
        truncated_ = true;
        return;
      }
      const std::size_t avail = max_bytes_ - buf_.size();
      const std::size_t take = std::min(chunk.size(), avail);
      if (take < chunk.size()) {
        truncated_ = true;
      }
      buf_.append(chunk.data(), take);
      return;
    }

    // Tail ring-buffer mode: keep the last max_bytes_ bytes seen.
    if (chunk.size() >= max_bytes_) {
      if (!buf_.empty() || chunk.size() > max_bytes_) {
        truncated_ = true;
      }
      buf_.assign(chunk.data() + (chunk.size() - max_bytes_), max_bytes_);
      ring_pos_ = 0;
      return;
    }

    if (buf_.size() + chunk.size() <= max_bytes_ && ring_pos_ == buf_.size()) {
      buf_.append(chunk.data(), chunk.size());
      ring_pos_ = buf_.size() % max_bytes_;
      return;
    }

    // Wrapped ring-buffer state.
    if (buf_.size() < max_bytes_) {
      buf_.resize(max_bytes_);
    }
    truncated_ = true;
    const std::size_t first = max_bytes_ - ring_pos_;
    if (first >= chunk.size()) {
      std::memcpy(buf_.data() + ring_pos_, chunk.data(), chunk.size());
      ring_pos_ = (ring_pos_ + chunk.size()) % max_bytes_;
    } else {
      std::memcpy(buf_.data() + ring_pos_, chunk.data(), first);
      std::memcpy(buf_.data(), chunk.data() + first, chunk.size() - first);
      ring_pos_ = chunk.size() - first;
    }
  }

  std::string linearize() const {
    if (buf_.empty()) {
      return {};
    }
    if (!tail_mode_ || !truncated_ || ring_pos_ == 0) {
      return buf_;
    }
    std::string out;
    out.reserve(max_bytes_);
    out.append(buf_.data() + ring_pos_, max_bytes_ - ring_pos_);
    out.append(buf_.data(), ring_pos_);
    return out;
  }

private:
  bool tail_mode_ = false;
  std::size_t max_bytes_ = kDefaultMaxBody;
  std::string buf_;
  std::size_t ring_pos_ = 0;
  bool truncated_ = false;
};

struct HeaderPair {
  std::string name;
  std::string value;
};

struct HttpRequestOpts {
  std::string url;
  std::string method = "GET";
  std::vector<HeaderPair> headers;
  std::string body;
  std::uint32_t timeout_ms = kDefaultTimeoutMs;
  std::size_t max_body_bytes = kDefaultMaxBody;
  bool tail_mode = false;
  bool follow_redirects = true;
  bool insecure_skip_verify = false;
  bool allow_private = false;
  std::string custom_ca_pem;
};

struct HttpResponse {
  int status = 0;
  std::vector<HeaderPair> headers;
  std::string body;
  bool truncated = false;
  std::string final_url;
};

enum class BodyFraming { kNone, kContentLength, kChunked, kEof };
enum class ChunkState { kSize, kData, kCrlf };

struct HttpHop {
  std::string_view url;
  std::string_view method;
  const std::vector<HeaderPair> *req_headers = nullptr;
  std::string_view req_body;
  std::string_view ca_pem;
  bool insecure_skip_verify = false;
  bool strip_auth = false;
  bool allow_private = false;

  bool headers_parsed = false;
  bool done = false;
  bool failed = false;
  int status = 0;
  std::vector<HeaderPair> resp_headers;
  BodyFraming framing = BodyFraming::kNone;
  std::uint64_t content_length = 0;
  std::uint64_t body_received = 0;
  ChunkState chunk_state = ChunkState::kSize;
  std::size_t chunk_rem = 0;
  BodySink sink;
  std::string err;

  HttpHop(bool tail_mode, std::size_t max_bytes) noexcept
      : sink(tail_mode, max_bytes) {}

  std::optional<std::string_view>
  find_resp_header(std::string_view lower_key) const noexcept {
    for (const auto &h : resp_headers) {
      if (h.name == lower_key) {
        return h.value;
      }
    }
    return std::nullopt;
  }

  bool header_present_in_req(std::string_view key) const noexcept {
    if (req_headers == nullptr) {
      return false;
    }
    for (const auto &h : *req_headers) {
      if (strip_auth &&
          (ascii_ieq(h.name, "authorization") || ascii_ieq(h.name, "cookie"))) {
        continue;
      }
      if (ascii_ieq(h.name, key)) {
        return true;
      }
    }
    return false;
  }
};

void send_http_request(struct mg_connection *c, const HttpHop &hop) {
  const char *url_cstr = hop.url.data();
  const struct mg_str host = mg_url_host(url_cstr);
  const std::uint16_t port = mg_url_port(url_cstr);
  const bool is_tls = mg_url_is_ssl(url_cstr) != 0;
  const char *uri = mg_url_uri(url_cstr);

  mg_printf(c, "%.*s %s HTTP/1.1\r\n", static_cast<int>(hop.method.size()),
            hop.method.data(), uri);
  if ((is_tls && port != 443) || (!is_tls && port != 80)) {
    mg_printf(c, "Host: %.*s:%u\r\n", static_cast<int>(host.len), host.buf,
              static_cast<unsigned>(port));
  } else {
    mg_printf(c, "Host: %.*s\r\n", static_cast<int>(host.len), host.buf);
  }

  if (!hop.header_present_in_req("connection")) {
    mg_printf(c, "Connection: close\r\n");
  }
  if (!hop.header_present_in_req("user-agent")) {
    mg_printf(c, "User-Agent: Yanogawa/0.1\r\n");
  }
  if (!hop.header_present_in_req("accept-encoding")) {
    mg_printf(c, "Accept-Encoding: identity\r\n");
  }

  if (hop.req_headers != nullptr) {
    for (const auto &h : *hop.req_headers) {
      if (hop.strip_auth &&
          (ascii_ieq(h.name, "authorization") || ascii_ieq(h.name, "cookie"))) {
        continue;
      }
      mg_printf(c, "%s: %s\r\n", h.name.c_str(), h.value.c_str());
    }
  }

  const bool needs_cl =
      !hop.req_body.empty() || ascii_ieq(hop.method, "POST") ||
      ascii_ieq(hop.method, "PUT") || ascii_ieq(hop.method, "PATCH");
  if (needs_cl && !hop.header_present_in_req("content-length")) {
    mg_printf(c, "Content-Length: %lu\r\n",
              static_cast<unsigned long>(hop.req_body.size()));
  }

  mg_printf(c, "\r\n");
  if (!hop.req_body.empty()) {
    mg_send(c, hop.req_body.data(), hop.req_body.size());
  }
}

void consume_body_bytes(struct mg_connection *c, HttpHop &hop) {
  if (hop.done || hop.failed) {
    c->recv.len = 0;
    return;
  }

  if (hop.framing == BodyFraming::kNone) {
    hop.done = true;
    c->recv.len = 0;
    c->is_closing = 1;
    return;
  }

  if (hop.framing == BodyFraming::kContentLength) {
    if (c->recv.len > 0) {
      const std::uint64_t rem = hop.content_length - hop.body_received;
      const std::size_t take = static_cast<std::uint64_t>(c->recv.len) <= rem
                                   ? c->recv.len
                                   : static_cast<std::size_t>(rem);
      hop.sink.write({reinterpret_cast<const char *>(c->recv.buf), take});
      hop.body_received += take;
      mg_iobuf_del(&c->recv, 0, take);
    }
    if (hop.body_received >= hop.content_length) {
      hop.done = true;
      c->is_closing = 1;
    } else if (!hop.sink.tail_mode() && hop.sink.truncated()) {
      hop.done = true;
      c->is_closing = 1;
    }
    return;
  }

  if (hop.framing == BodyFraming::kEof) {
    if (c->recv.len > 0) {
      hop.sink.write(
          {reinterpret_cast<const char *>(c->recv.buf), c->recv.len});
      hop.body_received += c->recv.len;
      c->recv.len = 0;
    }
    if (!hop.sink.tail_mode() && hop.sink.truncated()) {
      hop.done = true;
      c->is_closing = 1;
    }
    return;
  }

  // BodyFraming::kChunked streaming decoder.
  while (c->recv.len > 0 && !hop.done && !hop.failed) {
    if (hop.chunk_state == ChunkState::kSize) {
      const std::string_view buf(reinterpret_cast<const char *>(c->recv.buf),
                                 c->recv.len);
      const std::size_t crlf = buf.find("\r\n");
      if (crlf == std::string_view::npos) {
        if (c->recv.len > 256) {
          hop.err = "malformed chunk header";
          hop.failed = true;
          c->is_closing = 1;
        }
        return;
      }
      if (crlf >= 256) {
        hop.err = "chunk header too long";
        hop.failed = true;
        c->is_closing = 1;
        return;
      }
      char line[256];
      std::memcpy(line, buf.data(), crlf);
      line[crlf] = '\0';
      mg_iobuf_del(&c->recv, 0, crlf + 2);

      char *endp = nullptr;
      const unsigned long long chunk_len = std::strtoull(line, &endp, 16);
      if (endp == line) {
        hop.err = "invalid hex chunk size";
        hop.failed = true;
        c->is_closing = 1;
        return;
      }
      if (chunk_len == 0) {
        hop.done = true;
        c->is_closing = 1;
        return;
      }
      hop.chunk_rem = static_cast<std::size_t>(chunk_len);
      hop.chunk_state = ChunkState::kData;
    } else if (hop.chunk_state == ChunkState::kData) {
      const std::size_t take = std::min(c->recv.len, hop.chunk_rem);
      hop.sink.write({reinterpret_cast<const char *>(c->recv.buf), take});
      hop.body_received += take;
      hop.chunk_rem -= take;
      mg_iobuf_del(&c->recv, 0, take);
      if (!hop.sink.tail_mode() && hop.sink.truncated()) {
        hop.done = true;
        c->is_closing = 1;
        return;
      }
      if (hop.chunk_rem == 0) {
        hop.chunk_state = ChunkState::kCrlf;
      }
    } else if (hop.chunk_state == ChunkState::kCrlf) {
      if (c->recv.len < 2) {
        return;
      }
      if (c->recv.buf[0] != '\r' || c->recv.buf[1] != '\n') {
        hop.err = "missing CRLF after chunk";
        hop.failed = true;
        c->is_closing = 1;
        return;
      }
      mg_iobuf_del(&c->recv, 0, 2);
      hop.chunk_state = ChunkState::kSize;
    }
  }
}

void capture_resp_headers(HttpHop &hop, const struct mg_http_message *hm) {
  for (std::size_t i = 0; i < MG_MAX_HTTP_HEADERS; ++i) {
    if (hm->headers[i].name.len == 0) {
      break;
    }
    const struct mg_str n = hm->headers[i].name;
    const struct mg_str v = hm->headers[i].value;
    std::string key(n.len, '\0');
    for (std::size_t j = 0; j < n.len; ++j) {
      key[j] =
          static_cast<char>(std::tolower(static_cast<unsigned char>(n.buf[j])));
    }
    hop.resp_headers.push_back(
        HeaderPair{std::move(key), std::string(v.buf, v.len)});
  }
}

void http_client_ev(struct mg_connection *c, int ev, void *ev_data) {
  auto *hop = static_cast<HttpHop *>(c->fn_data);
  if (hop == nullptr) {
    return;
  }

  if (ev == MG_EV_CONNECT) {
    if (mg_url_is_ssl(hop->url.data()) != 0) {
      struct mg_tls_opts tls_opts;
      std::memset(&tls_opts, 0, sizeof(tls_opts));
      tls_opts.name = mg_url_host(hop->url.data());
      if (hop->insecure_skip_verify) {
        tls_opts.skip_verification = true;
      } else {
        tls_opts.ca = mg_str_n(hop->ca_pem.data(), hop->ca_pem.size());
      }
      mg_tls_init(c, &tls_opts);
      if (c->is_closing) {
        return;
      }
    }
    send_http_request(c, *hop);
  } else if (ev == MG_EV_HTTP_HDRS && !hop->headers_parsed) {
    auto *hm = static_cast<struct mg_http_message *>(ev_data);
    hop->headers_parsed = true;
    hop->status = mg_http_status(hm);
    capture_resp_headers(*hop, hm);

    if (ascii_ieq(hop->method, "HEAD") || hop->status == 204 ||
        hop->status == 304 || (hop->status >= 100 && hop->status < 200)) {
      hop->framing = BodyFraming::kNone;
    } else {
      auto te = hop->find_resp_header("transfer-encoding");
      auto cl = hop->find_resp_header("content-length");
      if (te && te->find("chunked") != std::string_view::npos) {
        hop->framing = BodyFraming::kChunked;
        hop->chunk_state = ChunkState::kSize;
      } else if (cl) {
        hop->framing = BodyFraming::kContentLength;
        std::string cl_str(*cl);
        hop->content_length = std::strtoull(cl_str.c_str(), nullptr, 10);
      } else {
        hop->framing = BodyFraming::kEof;
      }
    }

    mg_iobuf_del(&c->recv, 0, hm->head.len);
    consume_body_bytes(c, *hop);
  } else if (ev == MG_EV_READ && hop->headers_parsed) {
    consume_body_bytes(c, *hop);
  } else if (ev == MG_EV_ERROR) {
    const auto *msg = static_cast<const char *>(ev_data);
    if (!hop->done && !hop->failed) {
      hop->err = msg != nullptr ? msg : "connection error";
      hop->failed = true;
    }
  } else if (ev == MG_EV_CLOSE) {
    if (hop->headers_parsed && !hop->done && !hop->failed) {
      consume_body_bytes(c, *hop);
      if (hop->framing == BodyFraming::kEof ||
          hop->framing == BodyFraming::kNone ||
          (hop->framing == BodyFraming::kContentLength &&
           hop->body_received >= hop->content_length)) {
        hop->done = true;
      } else if (!hop->done) {
        hop->err = "connection closed before response body completed";
        hop->failed = true;
      }
    } else if (!hop->headers_parsed && !hop->failed) {
      hop->err = "connection closed before HTTP headers were received";
      hop->failed = true;
    }
  }
}

bool same_origin(const char *u1, const char *u2) noexcept {
  if (mg_url_is_ssl(u1) != mg_url_is_ssl(u2)) {
    return false;
  }
  if (mg_url_port(u1) != mg_url_port(u2)) {
    return false;
  }
  const struct mg_str h1 = mg_url_host(u1);
  const struct mg_str h2 = mg_url_host(u2);
  return ascii_ieq({h1.buf, h1.len}, {h2.buf, h2.len});
}

bool is_redirect_status(int status) noexcept {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

bool is_addrinfo_blocked(const struct addrinfo *ai) noexcept {
  if (ai->ai_family == AF_INET) {
    const auto *sa = reinterpret_cast<const struct sockaddr_in *>(
        static_cast<const void *>(ai->ai_addr));
    std::array<std::uint8_t, 4> bytes{};
    std::memcpy(bytes.data(), &sa->sin_addr, 4);
    return is_blocked_ipv4(bytes);
  }
  if (ai->ai_family == AF_INET6) {
    const auto *sa6 = reinterpret_cast<const struct sockaddr_in6 *>(
        static_cast<const void *>(ai->ai_addr));
    std::array<std::uint8_t, 16> bytes{};
    std::memcpy(bytes.data(), &sa6->sin6_addr, 16);
    return is_blocked_ipv6(bytes);
  }
  return true;
}

/*
 * Resolve URL hostname using the OS resolver (getaddrinfo) and enforce SSRF
 * IP filtering before connecting. Original URL is still used for Host/SNI.
 */
std::expected<std::string, std::string>
resolve_connect_url(const char *orig_url, bool allow_private) {
  const struct mg_str host = mg_url_host(orig_url);
  const std::uint16_t port = mg_url_port(orig_url);
  const bool is_tls = mg_url_is_ssl(orig_url) != 0;
  const char *uri = mg_url_uri(orig_url);
  const char *scheme = is_tls ? "https" : "http";

  if (host.len == 0 || host.len >= 256) {
    return std::unexpected(std::string("invalid host in URL"));
  }

  std::string_view host_sv(host.buf, host.len);
  if (host_sv.size() >= 2 && host_sv.front() == '[' && host_sv.back() == ']') {
    host_sv = host_sv.substr(1, host_sv.size() - 2);
  }
  const std::string host_str(host_sv);
  const std::string port_str = std::to_string(port);

  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;

  struct addrinfo *res = nullptr;
  const int rc =
      ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &res);
  if (rc != 0 || res == nullptr) {
    return std::unexpected("DNS resolution failed for '" + host_str +
                           "': " + ::gai_strerror(rc));
  }
  auto free_res = make_scope_exit([res]() { ::freeaddrinfo(res); });

  // Validate every resolved IP when private/loopback addresses are disallowed,
  // and prefer IPv4 when available.
  const struct addrinfo *chosen = nullptr;
  for (const struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
    if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6) {
      continue;
    }
    if (!allow_private && is_addrinfo_blocked(ai)) {
      char ip_buf[INET6_ADDRSTRLEN] = {};
      if (ai->ai_family == AF_INET) {
        const auto *sa = reinterpret_cast<const struct sockaddr_in *>(
            static_cast<const void *>(ai->ai_addr));
        ::inet_ntop(AF_INET, &sa->sin_addr, ip_buf, sizeof(ip_buf));
      } else {
        const auto *sa6 = reinterpret_cast<const struct sockaddr_in6 *>(
            static_cast<const void *>(ai->ai_addr));
        ::inet_ntop(AF_INET6, &sa6->sin6_addr, ip_buf, sizeof(ip_buf));
      }
      return std::unexpected("blocked private or loopback IP address: " +
                             std::string(ip_buf));
    }
    if (ai->ai_family == AF_INET &&
        (chosen == nullptr || chosen->ai_family != AF_INET)) {
      chosen = ai;
    } else if (chosen == nullptr) {
      chosen = ai;
    }
  }

  if (chosen == nullptr) {
    return std::unexpected("no IPv4/IPv6 address found for '" + host_str + "'");
  }

  char ip_str[INET6_ADDRSTRLEN] = {};
  const char *ntop_ok = nullptr;
  if (chosen->ai_family == AF_INET) {
    const auto *sa = reinterpret_cast<const struct sockaddr_in *>(
        static_cast<const void *>(chosen->ai_addr));
    ntop_ok = ::inet_ntop(AF_INET, &sa->sin_addr, ip_str, sizeof(ip_str));
  } else {
    const auto *sa6 = reinterpret_cast<const struct sockaddr_in6 *>(
        static_cast<const void *>(chosen->ai_addr));
    ntop_ok = ::inet_ntop(AF_INET6, &sa6->sin6_addr, ip_str, sizeof(ip_str));
  }
  if (ntop_ok == nullptr) {
    return std::unexpected(std::string("failed to format resolved IP address"));
  }

  std::string out(scheme);
  out.append("://");
  if (chosen->ai_family == AF_INET6) {
    out.push_back('[');
    out.append(ip_str);
    out.push_back(']');
  } else {
    out.append(ip_str);
  }
  out.push_back(':');
  out.append(port_str);
  out.append(uri);
  return out;
}

bool run_single_hop(HttpHop &hop, std::uint32_t timeout_ms) {
  auto connect_url = resolve_connect_url(hop.url.data(), hop.allow_private);
  if (!connect_url) {
    hop.err = std::move(connect_url.error());
    hop.failed = true;
    return false;
  }

  struct mg_mgr mgr;
  mg_mgr_init(&mgr);
  auto free_mgr = make_scope_exit([&mgr]() { mg_mgr_free(&mgr); });

  struct mg_connection *c =
      mg_http_connect(&mgr, connect_url->c_str(), http_client_ev, &hop);
  if (c == nullptr) {
    hop.err = "mg_http_connect failed for URL";
    hop.failed = true;
    return false;
  }

  const std::uint64_t deadline = mg_millis() + timeout_ms;
  while (!hop.done && !hop.failed) {
    const std::uint64_t now = mg_millis();
    if (now >= deadline) {
      hop.err =
          "HTTP request timed out after " + std::to_string(timeout_ms) + " ms";
      hop.failed = true;
      break;
    }
    const std::uint64_t rem = deadline - now;
    const int poll_ms = rem > 50u ? 50 : static_cast<int>(rem);
    mg_mgr_poll(&mgr, poll_ms);
  }

  return hop.done && !hop.failed;
}

std::expected<HttpResponse, std::string>
execute_http_request(HttpRequestOpts opts) {
  const std::string initial_url = opts.url;
  std::string cur_url = opts.url;
  bool strip_auth = false;

  for (int redirects = 0; redirects <= kMaxRedirects; ++redirects) {
    HttpHop hop(opts.tail_mode, opts.max_body_bytes);
    hop.url = cur_url;
    hop.method = opts.method;
    hop.req_headers = &opts.headers;
    hop.req_body = opts.body;
    hop.insecure_skip_verify = opts.insecure_skip_verify;
    hop.strip_auth = strip_auth;
    hop.allow_private = opts.allow_private;

    if (mg_url_is_ssl(cur_url.c_str()) != 0 && !opts.insecure_skip_verify) {
      if (!opts.custom_ca_pem.empty()) {
        hop.ca_pem = opts.custom_ca_pem;
      } else {
        hop.ca_pem = get_default_ca_bundle();
        if (hop.ca_pem.empty()) {
          return std::unexpected(std::string(
              "no system CA bundle found (set YG_CA_BUNDLE or ca_file)"));
        }
      }
    }

    if (!run_single_hop(hop, opts.timeout_ms)) {
      return std::unexpected(
          hop.err.empty() ? std::string("HTTP request failed") : hop.err);
    }

    if (opts.follow_redirects && is_redirect_status(hop.status)) {
      auto loc = hop.find_resp_header("location");
      if (loc && !loc->empty()) {
        if (redirects == kMaxRedirects) {
          return std::unexpected("too many redirects (max " +
                                 std::to_string(kMaxRedirects) + ")");
        }
        auto next_url = resolve_redirect(cur_url, *loc);
        if (!next_url) {
          return std::unexpected(std::string(next_url.error()));
        }
        if (!same_origin(initial_url.c_str(), next_url->c_str())) {
          strip_auth = true;
        }
        if (hop.status == 301 || hop.status == 302 || hop.status == 303) {
          opts.method = "GET";
          opts.body.clear();
        }
        cur_url = std::move(*next_url);
        continue;
      }
    }

    HttpResponse resp;
    resp.status = hop.status;
    resp.headers = std::move(hop.resp_headers);
    resp.body = hop.sink.linearize();
    resp.truncated = hop.sink.truncated();
    resp.final_url = std::move(cur_url);
    return resp;
  }

  return std::unexpected(std::string("HTTP redirect loop terminated"));
}

std::expected<HttpRequestOpts, std::string> parse_lua_opts(lua_State *L) {
  HttpRequestOpts opts;

  lua_getfield(L, 1, "url");
  if (lua_type(L, -1) != LUA_TSTRING) {
    lua_pop(L, 1);
    return std::unexpected(
        std::string("http.request requires opts.url string"));
  }
  std::size_t url_len = 0;
  const char *orig_url = lua_tolstring(L, -1, &url_len);
  const std::string_view url_sv(orig_url, url_len);
  if (has_crlf(url_sv) || (!is_http_url(url_sv) && !is_https_url(url_sv))) {
    lua_pop(L, 1);
    return std::unexpected(
        std::string("opts.url must be a valid http:// or https:// URL"));
  }
  opts.url.assign(url_sv);
  lua_pop(L, 1);

  lua_getfield(L, 1, "method");
  if (lua_type(L, -1) == LUA_TSTRING) {
    std::size_t mlen = 0;
    const char *m = lua_tolstring(L, -1, &mlen);
    const std::string_view msv(m, mlen);
    if (msv.empty() || msv.size() >= 32 || has_crlf(msv)) {
      lua_pop(L, 1);
      return std::unexpected(std::string("invalid HTTP method"));
    }
    opts.method.assign(msv);
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "timeout_ms");
  if (lua_isinteger(L, -1)) {
    const lua_Integer v = lua_tointeger(L, -1);
    if (v > 0) {
      opts.timeout_ms = static_cast<std::uint32_t>(v);
    }
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "max_body_bytes");
  if (lua_isinteger(L, -1)) {
    const lua_Integer v = lua_tointeger(L, -1);
    if (v >= 0) {
      opts.max_body_bytes = static_cast<std::size_t>(v);
    }
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "body_mode");
  if (lua_type(L, -1) == LUA_TSTRING) {
    const std::string_view bm(lua_tostring(L, -1));
    if (bm == "tail") {
      opts.tail_mode = true;
    } else if (bm != "head") {
      lua_pop(L, 1);
      return std::unexpected(
          std::string("opts.body_mode must be 'head' or 'tail'"));
    }
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "follow_redirects");
  if (lua_isboolean(L, -1)) {
    opts.follow_redirects = lua_toboolean(L, -1) != 0;
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "insecure_skip_verify");
  if (lua_isboolean(L, -1)) {
    opts.insecure_skip_verify = lua_toboolean(L, -1) != 0;
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "allow_private");
  if (lua_isboolean(L, -1)) {
    opts.allow_private = lua_toboolean(L, -1) != 0;
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "ca_file");
  if (lua_type(L, -1) == LUA_TSTRING) {
    const char *ca_path = lua_tostring(L, -1);
    auto pem = load_ca_file(ca_path);
    if (!pem) {
      lua_pop(L, 1);
      return std::unexpected(std::string("failed to load custom ca_file"));
    }
    opts.custom_ca_pem = std::move(*pem);
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "body");
  if (lua_type(L, -1) == LUA_TSTRING) {
    std::size_t blen = 0;
    const char *b = lua_tolstring(L, -1, &blen);
    opts.body.assign(b, blen);
  }
  lua_pop(L, 1);

  lua_getfield(L, 1, "headers");
  if (lua_istable(L, -1)) {
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
      if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING) {
        std::size_t klen = 0;
        std::size_t vlen = 0;
        const char *k = lua_tolstring(L, -2, &klen);
        const char *v = lua_tolstring(L, -1, &vlen);
        const std::string_view ksv(k, klen);
        const std::string_view vsv(v, vlen);
        if (ksv.empty() || has_crlf(ksv) || has_crlf(vsv)) {
          lua_pop(L, 3);
          return std::unexpected(
              std::string("invalid characters in HTTP header"));
        }
        opts.headers.push_back(HeaderPair{std::string(ksv), std::string(vsv)});
      }
      lua_pop(L, 1);
    }
  }
  lua_pop(L, 1);

  return opts;
}

} // namespace

extern "C" {

static int l_http_request(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);

  const char *debug_env = std::getenv("YG_HTTP_DEBUG");
  mg_log_set((debug_env != nullptr && debug_env[0] == '1') ? MG_LL_DEBUG
                                                           : MG_LL_NONE);

  auto result = parse_lua_opts(L).and_then(execute_http_request);
  if (!result) {
    lua_pushnil(L);
    lua_pushlstring(L, result.error().data(), result.error().size());
    return 2;
  }

  const HttpResponse &resp = *result;
  lua_createtable(L, 0, 5);
  lua_pushinteger(L, resp.status);
  lua_setfield(L, -2, "status");

  lua_createtable(L, 0, static_cast<int>(resp.headers.size()));
  for (const auto &h : resp.headers) {
    lua_pushlstring(L, h.value.data(), h.value.size());
    lua_setfield(L, -2, h.name.c_str());
  }
  lua_setfield(L, -2, "headers");

  lua_pushlstring(L, resp.body.data(), resp.body.size());
  lua_setfield(L, -2, "body");

  lua_pushboolean(L, resp.truncated ? 1 : 0);
  lua_setfield(L, -2, "truncated");

  lua_pushlstring(L, resp.final_url.data(), resp.final_url.size());
  lua_setfield(L, -2, "final_url");
  return 1;
}

int yg_luaopen_http(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"request", l_http_request},
      {nullptr, nullptr},
  };
  luaL_newlib(L, funcs);
  return 1;
}

} // extern "C"
