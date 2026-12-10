#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mod_http.h"

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#endif

#include "lauxlib.h"
#include "mbedtls/x509_crt.h"
#include "mongoose.h"

#define YG_HTTP_DEFAULT_TIMEOUT_MS 30000u
#define YG_HTTP_DEFAULT_MAX_BODY (4u * 1024u * 1024u)
#define YG_HTTP_MAX_REDIRECTS 5

/*
 * Thread-safe cached CA bundle loader.
 * Mongoose's MG_TLS_MBED wrapper treats any non-zero return from
 * mbedtls_x509_crt_parse as a fatal error, whereas system CA bundles often
 * include legacy certificates that Mbed TLS skips (returning > 0). Filtering
 * each PEM block once keeps only valid certificates and guarantees rc == 0.
 */

#if defined(_WIN32)
static SRWLOCK g_ca_lock = SRWLOCK_INIT;
static void ca_lock(void) { AcquireSRWLockExclusive(&g_ca_lock); }
static void ca_unlock(void) { ReleaseSRWLockExclusive(&g_ca_lock); }
#else
static pthread_mutex_t g_ca_lock = PTHREAD_MUTEX_INITIALIZER;
static void ca_lock(void) { (void)pthread_mutex_lock(&g_ca_lock); }
static void ca_unlock(void) { (void)pthread_mutex_unlock(&g_ca_lock); }
#endif

static char *g_default_ca_pem = NULL;
static size_t g_default_ca_len = 0;
static bool g_default_ca_tried = false;

static char *read_entire_file(const char *path, size_t *out_len) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    return NULL;
  }
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return NULL;
  }
  long sz = ftell(fp);
  if (sz <= 0 || sz > 32 * 1024 * 1024) {
    fclose(fp);
    return NULL;
  }
  if (fseek(fp, 0, SEEK_SET) != 0) {
    fclose(fp);
    return NULL;
  }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) {
    fclose(fp);
    return NULL;
  }
  size_t n = fread(buf, 1, (size_t)sz, fp);
  fclose(fp);
  buf[n] = '\0';
  *out_len = n;
  return buf;
}

static char *filter_pem_bundle(const char *raw, size_t raw_len,
                               size_t *out_len) {
  static const char begin_tag[] = "-----BEGIN CERTIFICATE-----";
  static const char end_tag[] = "-----END CERTIFICATE-----";
  const size_t end_tag_len = sizeof(end_tag) - 1;

  char *clean = malloc(raw_len + 2);
  if (!clean) {
    return NULL;
  }
  size_t clean_len = 0;

  const char *p = raw;
  const char *end = raw + raw_len;
  while (p < end) {
    const char *b = strstr(p, begin_tag);
    if (!b || b >= end) {
      break;
    }
    const char *e = strstr(b, end_tag);
    if (!e || e >= end) {
      break;
    }
    e += end_tag_len;
    while (e < end && (*e == '\r' || *e == '\n')) {
      e++;
    }

    size_t blk_len = (size_t)(e - b);
    char *tmp = malloc(blk_len + 1);
    if (!tmp) {
      free(clean);
      return NULL;
    }
    memcpy(tmp, b, blk_len);
    tmp[blk_len] = '\0';

    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    int rc =
        mbedtls_x509_crt_parse(&crt, (const unsigned char *)tmp, blk_len + 1);
    mbedtls_x509_crt_free(&crt);

    if (rc == 0) {
      memcpy(clean + clean_len, tmp, blk_len);
      clean_len += blk_len;
      if (clean_len > 0 && clean[clean_len - 1] != '\n') {
        clean[clean_len++] = '\n';
      }
    }
    free(tmp);
    p = e;
  }

  if (clean_len == 0) {
    free(clean);
    return NULL;
  }
  clean[clean_len] = '\0';
  *out_len = clean_len;
  return clean;
}

static bool load_ca_file(const char *path, char **out_pem, size_t *out_len) {
  size_t raw_len = 0;
  char *raw = read_entire_file(path, &raw_len);
  if (!raw) {
    return false;
  }
  char *clean = filter_pem_bundle(raw, raw_len, out_len);
  free(raw);
  if (!clean) {
    return false;
  }
  *out_pem = clean;
  return true;
}

static bool get_default_ca_bundle(const char **out_pem, size_t *out_len) {
  ca_lock();
  if (!g_default_ca_tried) {
    g_default_ca_tried = true;
    const char *candidates[] = {
        getenv("YG_CA_BUNDLE"),
        getenv("SSL_CERT_FILE"),
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/ssl/cert.pem",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
      const char *p = candidates[i];
      if (p && p[0] != '\0' &&
          load_ca_file(p, &g_default_ca_pem, &g_default_ca_len)) {
        break;
      }
    }
  }
  *out_pem = g_default_ca_pem;
  *out_len = g_default_ca_len;
  ca_unlock();
  return *out_pem != NULL && *out_len > 0;
}

/*
 * Bounded response body sink supporting both head-cap and streaming tail-cap.
 */

typedef struct {
  bool tail_mode;
  size_t max_bytes;
  char *data;
  size_t cap;
  size_t len; /* head mode: stored bytes; tail mode: valid bytes (<= cap) */
  size_t ring_pos; /* tail mode: next write index */
  bool truncated;
} BodySink;

static void sink_free(BodySink *s) {
  free(s->data);
  memset(s, 0, sizeof(*s));
}

static bool sink_grow_to(BodySink *s, size_t target_cap) {
  if (target_cap <= s->cap) {
    return true;
  }
  if (target_cap > s->max_bytes) {
    target_cap = s->max_bytes;
  }
  char *p = realloc(s->data, target_cap + 1);
  if (!p) {
    return false;
  }
  s->data = p;
  s->cap = target_cap;
  return true;
}

static void sink_write(BodySink *s, const char *buf, size_t n) {
  if (n == 0) {
    return;
  }
  if (s->max_bytes == 0) {
    s->truncated = true;
    return;
  }

  if (!s->tail_mode) {
    if (s->len >= s->max_bytes) {
      s->truncated = true;
      return;
    }
    size_t avail = s->max_bytes - s->len;
    size_t take = n <= avail ? n : avail;
    if (take < n) {
      s->truncated = true;
    }
    if (s->len + take > s->cap) {
      size_t next_cap = s->cap ? s->cap * 2 : 4096;
      while (next_cap < s->len + take) {
        next_cap *= 2;
      }
      if (!sink_grow_to(s, next_cap)) {
        s->truncated = true;
        return;
      }
    }
    memcpy(s->data + s->len, buf, take);
    s->len += take;
    s->data[s->len] = '\0';
    return;
  }

  /* Tail ring-buffer mode: keep the last max_bytes bytes seen. */
  if (n >= s->max_bytes) {
    if (s->len > 0 || n > s->max_bytes) {
      s->truncated = true;
    }
    if (!sink_grow_to(s, s->max_bytes)) {
      s->truncated = true;
      return;
    }
    memcpy(s->data, buf + (n - s->max_bytes), s->max_bytes);
    s->len = s->max_bytes;
    s->ring_pos = 0;
    s->data[s->max_bytes] = '\0';
    return;
  }

  if (s->len + n <= s->max_bytes && s->ring_pos == s->len) {
    if (s->len + n > s->cap) {
      size_t next_cap = s->cap ? s->cap * 2 : 4096;
      while (next_cap < s->len + n) {
        next_cap *= 2;
      }
      if (!sink_grow_to(s, next_cap)) {
        s->truncated = true;
        return;
      }
    }
    memcpy(s->data + s->len, buf, n);
    s->len += n;
    s->ring_pos = s->len % s->max_bytes;
    s->data[s->len] = '\0';
    return;
  }

  /* Wrapped ring buffer state. */
  if (s->cap < s->max_bytes) {
    if (!sink_grow_to(s, s->max_bytes)) {
      s->truncated = true;
      return;
    }
  }
  s->truncated = true;
  size_t first = s->max_bytes - s->ring_pos;
  if (first >= n) {
    memcpy(s->data + s->ring_pos, buf, n);
    s->ring_pos = (s->ring_pos + n) % s->max_bytes;
  } else {
    memcpy(s->data + s->ring_pos, buf, first);
    memcpy(s->data, buf + first, n - first);
    s->ring_pos = n - first;
  }
  s->len = s->max_bytes;
}

static char *sink_linearize(BodySink *s, size_t *out_len) {
  if (!s->data || s->len == 0) {
    *out_len = 0;
    char *empty = malloc(1);
    if (empty) {
      empty[0] = '\0';
    }
    return empty;
  }
  if (!s->tail_mode || !s->truncated || s->ring_pos == 0) {
    *out_len = s->len;
    char *res = malloc(s->len + 1);
    if (!res) {
      return NULL;
    }
    memcpy(res, s->data, s->len);
    res[s->len] = '\0';
    return res;
  }
  /* Linearize ring buffer: [ring_pos..max_bytes) followed by [0..ring_pos). */
  size_t tail_part = s->max_bytes - s->ring_pos;
  char *res = malloc(s->max_bytes + 1);
  if (!res) {
    return NULL;
  }
  memcpy(res, s->data + s->ring_pos, tail_part);
  memcpy(res + tail_part, s->data, s->ring_pos);
  res[s->max_bytes] = '\0';
  *out_len = s->max_bytes;
  return res;
}

/*
 * Request / response state for a single HTTP hop.
 */

typedef struct {
  char *name;
  char *value;
} HeaderPair;

typedef enum {
  BODY_NONE = 0,
  BODY_CONTENT_LENGTH,
  BODY_CHUNKED,
  BODY_EOF
} BodyFraming;

typedef enum { CHUNK_SIZE = 0, CHUNK_DATA, CHUNK_CRLF } ChunkState;

typedef struct {
  const char *url;
  const char *method;
  const HeaderPair *req_headers;
  size_t req_header_count;
  const char *req_body;
  size_t req_body_len;
  const char *ca_pem;
  size_t ca_pem_len;
  bool insecure_skip_verify;
  bool strip_auth;

  /* Response state */
  bool headers_parsed;
  bool done;
  bool failed;
  int status;
  HeaderPair *resp_headers;
  size_t resp_header_count;
  BodyFraming framing;
  uint64_t content_length;
  uint64_t body_received;
  ChunkState chunk_state;
  size_t chunk_rem;
  BodySink sink;
  char err[256];
} HttpHop;

static void free_headers(HeaderPair *hdrs, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(hdrs[i].name);
    free(hdrs[i].value);
  }
  free(hdrs);
}

static bool has_crlf(const char *s, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (s[i] == '\r' || s[i] == '\n') {
      return true;
    }
  }
  return false;
}

static bool ascii_ieq(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
      return false;
    }
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static const char *find_resp_header(const HttpHop *hop, const char *lower_key) {
  for (size_t i = 0; i < hop->resp_header_count; i++) {
    if (strcmp(hop->resp_headers[i].name, lower_key) == 0) {
      return hop->resp_headers[i].value;
    }
  }
  return NULL;
}

static bool header_present_in_req(const HttpHop *hop, const char *key) {
  for (size_t i = 0; i < hop->req_header_count; i++) {
    if (hop->strip_auth &&
        (ascii_ieq(hop->req_headers[i].name, "authorization") ||
         ascii_ieq(hop->req_headers[i].name, "cookie"))) {
      continue;
    }
    if (ascii_ieq(hop->req_headers[i].name, key)) {
      return true;
    }
  }
  return false;
}

static void send_http_request(struct mg_connection *c, const HttpHop *hop) {
  struct mg_str host = mg_url_host(hop->url);
  uint16_t port = mg_url_port(hop->url);
  bool is_tls = mg_url_is_ssl(hop->url);
  const char *uri = mg_url_uri(hop->url);

  mg_printf(c, "%s %s HTTP/1.1\r\n", hop->method, uri);
  if ((is_tls && port != 443) || (!is_tls && port != 80)) {
    mg_printf(c, "Host: %.*s:%u\r\n", (int)host.len, host.buf, (unsigned)port);
  } else {
    mg_printf(c, "Host: %.*s\r\n", (int)host.len, host.buf);
  }

  if (!header_present_in_req(hop, "connection")) {
    mg_printf(c, "Connection: close\r\n");
  }
  if (!header_present_in_req(hop, "user-agent")) {
    mg_printf(c, "User-Agent: Yanogawa/0.1\r\n");
  }
  if (!header_present_in_req(hop, "accept-encoding")) {
    mg_printf(c, "Accept-Encoding: identity\r\n");
  }

  for (size_t i = 0; i < hop->req_header_count; i++) {
    if (hop->strip_auth &&
        (ascii_ieq(hop->req_headers[i].name, "authorization") ||
         ascii_ieq(hop->req_headers[i].name, "cookie"))) {
      continue;
    }
    mg_printf(c, "%s: %s\r\n", hop->req_headers[i].name,
              hop->req_headers[i].value);
  }

  bool needs_cl = hop->req_body_len > 0 || ascii_ieq(hop->method, "POST") ||
                  ascii_ieq(hop->method, "PUT") ||
                  ascii_ieq(hop->method, "PATCH");
  if (needs_cl && !header_present_in_req(hop, "content-length")) {
    mg_printf(c, "Content-Length: %lu\r\n", (unsigned long)hop->req_body_len);
  }

  mg_printf(c, "\r\n");
  if (hop->req_body && hop->req_body_len > 0) {
    mg_send(c, hop->req_body, hop->req_body_len);
  }
}

static void consume_body_bytes(struct mg_connection *c, HttpHop *hop) {
  if (hop->done || hop->failed) {
    c->recv.len = 0;
    return;
  }

  if (hop->framing == BODY_NONE) {
    hop->done = true;
    c->recv.len = 0;
    c->is_closing = 1;
    return;
  }

  if (hop->framing == BODY_CONTENT_LENGTH) {
    if (c->recv.len > 0) {
      uint64_t rem = hop->content_length - hop->body_received;
      size_t take = (uint64_t)c->recv.len <= rem ? c->recv.len : (size_t)rem;
      sink_write(&hop->sink, (const char *)c->recv.buf, take);
      hop->body_received += take;
      mg_iobuf_del(&c->recv, 0, take);
    }
    if (hop->body_received >= hop->content_length) {
      hop->done = true;
      c->is_closing = 1;
    } else if (!hop->sink.tail_mode && hop->sink.truncated) {
      hop->done = true;
      c->is_closing = 1;
    }
    return;
  }

  if (hop->framing == BODY_EOF) {
    if (c->recv.len > 0) {
      sink_write(&hop->sink, (const char *)c->recv.buf, c->recv.len);
      hop->body_received += c->recv.len;
      c->recv.len = 0;
    }
    if (!hop->sink.tail_mode && hop->sink.truncated) {
      hop->done = true;
      c->is_closing = 1;
    }
    return;
  }

  /* BODY_CHUNKED streaming decoder. */
  while (c->recv.len > 0 && !hop->done && !hop->failed) {
    if (hop->chunk_state == CHUNK_SIZE) {
      char *crlf = NULL;
      for (size_t i = 0; i + 1 < c->recv.len; i++) {
        if (c->recv.buf[i] == '\r' && c->recv.buf[i + 1] == '\n') {
          crlf = (char *)c->recv.buf + i;
          break;
        }
      }
      if (!crlf) {
        if (c->recv.len > 256) {
          snprintf(hop->err, sizeof(hop->err), "malformed chunk header");
          hop->failed = true;
          c->is_closing = 1;
        }
        return;
      }
      size_t line_len = (size_t)(crlf - (char *)c->recv.buf);
      char line[256];
      if (line_len >= sizeof(line)) {
        snprintf(hop->err, sizeof(hop->err), "chunk header too long");
        hop->failed = true;
        c->is_closing = 1;
        return;
      }
      memcpy(line, c->recv.buf, line_len);
      line[line_len] = '\0';
      mg_iobuf_del(&c->recv, 0, line_len + 2);

      char *endp = NULL;
      unsigned long long chunk_len = strtoull(line, &endp, 16);
      if (endp == line) {
        snprintf(hop->err, sizeof(hop->err), "invalid hex chunk size");
        hop->failed = true;
        c->is_closing = 1;
        return;
      }
      if (chunk_len == 0) {
        hop->done = true;
        c->is_closing = 1;
        return;
      }
      hop->chunk_rem = (size_t)chunk_len;
      hop->chunk_state = CHUNK_DATA;
    } else if (hop->chunk_state == CHUNK_DATA) {
      size_t take =
          c->recv.len <= hop->chunk_rem ? c->recv.len : hop->chunk_rem;
      sink_write(&hop->sink, (const char *)c->recv.buf, take);
      hop->body_received += take;
      hop->chunk_rem -= take;
      mg_iobuf_del(&c->recv, 0, take);
      if (!hop->sink.tail_mode && hop->sink.truncated) {
        hop->done = true;
        c->is_closing = 1;
        return;
      }
      if (hop->chunk_rem == 0) {
        hop->chunk_state = CHUNK_CRLF;
      }
    } else if (hop->chunk_state == CHUNK_CRLF) {
      if (c->recv.len < 2) {
        return;
      }
      if (c->recv.buf[0] != '\r' || c->recv.buf[1] != '\n') {
        snprintf(hop->err, sizeof(hop->err), "missing CRLF after chunk");
        hop->failed = true;
        c->is_closing = 1;
        return;
      }
      mg_iobuf_del(&c->recv, 0, 2);
      hop->chunk_state = CHUNK_SIZE;
    }
  }
}

static void capture_resp_headers(HttpHop *hop,
                                 const struct mg_http_message *hm) {
  size_t count = 0;
  for (size_t i = 0; i < MG_MAX_HTTP_HEADERS; i++) {
    if (hm->headers[i].name.len == 0) {
      break;
    }
    count++;
  }
  if (count == 0) {
    return;
  }
  hop->resp_headers = calloc(count, sizeof(HeaderPair));
  if (!hop->resp_headers) {
    return;
  }

  size_t out_n = 0;
  for (size_t i = 0; i < count; i++) {
    struct mg_str n = hm->headers[i].name;
    struct mg_str v = hm->headers[i].value;
    char *k = malloc(n.len + 1);
    char *val = malloc(v.len + 1);
    if (!k || !val) {
      free(k);
      free(val);
      break;
    }
    for (size_t j = 0; j < n.len; j++) {
      k[j] = (char)tolower((unsigned char)n.buf[j]);
    }
    k[n.len] = '\0';
    memcpy(val, v.buf, v.len);
    val[v.len] = '\0';
    hop->resp_headers[out_n].name = k;
    hop->resp_headers[out_n].value = val;
    out_n++;
  }
  hop->resp_header_count = out_n;
}

static void http_client_ev(struct mg_connection *c, int ev, void *ev_data) {
  HttpHop *hop = (HttpHop *)c->fn_data;
  if (!hop) {
    return;
  }

  if (ev == MG_EV_CONNECT) {
    if (mg_url_is_ssl(hop->url)) {
      struct mg_tls_opts tls_opts;
      memset(&tls_opts, 0, sizeof(tls_opts));
      tls_opts.name = mg_url_host(hop->url);
      if (hop->insecure_skip_verify) {
        tls_opts.skip_verification = true;
      } else {
        tls_opts.ca = mg_str_n(hop->ca_pem, hop->ca_pem_len);
      }
      mg_tls_init(c, &tls_opts);
      if (c->is_closing) {
        return;
      }
    }
    send_http_request(c, hop);
  } else if (ev == MG_EV_HTTP_HDRS && !hop->headers_parsed) {
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    hop->headers_parsed = true;
    hop->status = mg_http_status(hm);
    capture_resp_headers(hop, hm);

    if (ascii_ieq(hop->method, "HEAD") || hop->status == 204 ||
        hop->status == 304 || (hop->status >= 100 && hop->status < 200)) {
      hop->framing = BODY_NONE;
    } else {
      const char *te = find_resp_header(hop, "transfer-encoding");
      const char *cl = find_resp_header(hop, "content-length");
      if (te && strstr(te, "chunked") != NULL) {
        hop->framing = BODY_CHUNKED;
        hop->chunk_state = CHUNK_SIZE;
      } else if (cl) {
        hop->framing = BODY_CONTENT_LENGTH;
        hop->content_length = strtoull(cl, NULL, 10);
      } else {
        hop->framing = BODY_EOF;
      }
    }

    /* Detach Mongoose's buffering http_cb so we stream body bytes directly. */
    mg_iobuf_del(&c->recv, 0, hm->head.len);
    consume_body_bytes(c, hop);
  } else if (ev == MG_EV_READ && hop->headers_parsed) {
    consume_body_bytes(c, hop);
  } else if (ev == MG_EV_ERROR) {
    const char *msg = (const char *)ev_data;
    if (!hop->done && !hop->failed) {
      snprintf(hop->err, sizeof(hop->err), "%s",
               msg ? msg : "connection error");
      hop->failed = true;
    }
  } else if (ev == MG_EV_CLOSE) {
    if (hop->headers_parsed && !hop->done && !hop->failed) {
      consume_body_bytes(c, hop);
      if (hop->framing == BODY_EOF || hop->framing == BODY_NONE ||
          (hop->framing == BODY_CONTENT_LENGTH &&
           hop->body_received >= hop->content_length)) {
        hop->done = true;
      } else if (!hop->done) {
        snprintf(hop->err, sizeof(hop->err),
                 "connection closed before response body completed");
        hop->failed = true;
      }
    } else if (!hop->headers_parsed && !hop->failed) {
      snprintf(hop->err, sizeof(hop->err),
               "connection closed before HTTP headers were received");
      hop->failed = true;
    }
  }
}

static bool same_origin(const char *u1, const char *u2) {
  if (mg_url_is_ssl(u1) != mg_url_is_ssl(u2)) {
    return false;
  }
  if (mg_url_port(u1) != mg_url_port(u2)) {
    return false;
  }
  struct mg_str h1 = mg_url_host(u1);
  struct mg_str h2 = mg_url_host(u2);
  if (h1.len != h2.len) {
    return false;
  }
  for (size_t i = 0; i < h1.len; i++) {
    if (tolower((unsigned char)h1.buf[i]) !=
        tolower((unsigned char)h2.buf[i])) {
      return false;
    }
  }
  return true;
}

static char *resolve_redirect_url(const char *base_url, const char *loc) {
  if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
    size_t len = strlen(loc);
    char *copy = malloc(len + 1);
    if (copy) {
      memcpy(copy, loc, len + 1);
    }
    return copy;
  }
  bool is_tls = mg_url_is_ssl(base_url);
  struct mg_str host = mg_url_host(base_url);
  uint16_t port = mg_url_port(base_url);
  const char *scheme = is_tls ? "https" : "http";
  bool show_port = (is_tls && port != 443) || (!is_tls && port != 80);

  size_t need = strlen(scheme) + 3 + host.len + 16 + strlen(loc) + 4;
  char *out = malloc(need);
  if (!out) {
    return NULL;
  }
  if (loc[0] == '/') {
    if (show_port) {
      snprintf(out, need, "%s://%.*s:%u%s", scheme, (int)host.len, host.buf,
               (unsigned)port, loc);
    } else {
      snprintf(out, need, "%s://%.*s%s", scheme, (int)host.len, host.buf, loc);
    }
  } else {
    if (show_port) {
      snprintf(out, need, "%s://%.*s:%u/%s", scheme, (int)host.len, host.buf,
               (unsigned)port, loc);
    } else {
      snprintf(out, need, "%s://%.*s/%s", scheme, (int)host.len, host.buf, loc);
    }
  }
  return out;
}

static bool is_redirect_status(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

/*
 * Resolve URL hostname using the OS resolver (getaddrinfo) so macOS VPN/mDNS,
 * /etc/hosts, and Linux DNS work reliably instead of Mongoose's raw UDP DNS.
 * The original URL is still used for Host headers, TLS SNI, and cert checks.
 */
static bool resolve_connect_url(const char *orig_url, char *out, size_t out_cap,
                                char *err, size_t err_cap) {
  struct mg_str host = mg_url_host(orig_url);
  uint16_t port = mg_url_port(orig_url);
  bool is_tls = mg_url_is_ssl(orig_url);
  const char *uri = mg_url_uri(orig_url);
  const char *scheme = is_tls ? "https" : "http";

  if (host.len == 0 || host.len >= 256) {
    snprintf(err, err_cap, "invalid host in URL");
    return false;
  }

  /* Strip brackets if already an IPv6 literal. */
  char host_buf[256];
  if (host.len >= 2 && host.buf[0] == '[' && host.buf[host.len - 1] == ']') {
    memcpy(host_buf, host.buf + 1, host.len - 2);
    host_buf[host.len - 2] = '\0';
  } else {
    memcpy(host_buf, host.buf, host.len);
    host_buf[host.len] = '\0';
  }

  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;

  struct addrinfo *res = NULL;
  int rc = getaddrinfo(host_buf, port_str, &hints, &res);
  if (rc != 0 || !res) {
    snprintf(err, err_cap, "DNS resolution failed for '%s': %s", host_buf,
             gai_strerror(rc));
    return false;
  }

  /* Prefer IPv4 when available, otherwise use the first IPv6 address. */
  const struct addrinfo *chosen = NULL;
  for (const struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
    if (ai->ai_family == AF_INET) {
      chosen = ai;
      break;
    }
    if (!chosen && ai->ai_family == AF_INET6) {
      chosen = ai;
    }
  }
  if (!chosen) {
    freeaddrinfo(res);
    snprintf(err, err_cap, "no IPv4/IPv6 address found for '%s'", host_buf);
    return false;
  }

  char ip_str[INET6_ADDRSTRLEN];
  const char *ntop_ok = NULL;
  if (chosen->ai_family == AF_INET) {
    const struct sockaddr_in *sa =
        (const struct sockaddr_in *)(const void *)chosen->ai_addr;
    ntop_ok = inet_ntop(AF_INET, &sa->sin_addr, ip_str, sizeof(ip_str));
  } else {
    const struct sockaddr_in6 *sa6 =
        (const struct sockaddr_in6 *)(const void *)chosen->ai_addr;
    ntop_ok = inet_ntop(AF_INET6, &sa6->sin6_addr, ip_str, sizeof(ip_str));
  }
  bool is_v6 = (chosen->ai_family == AF_INET6);
  freeaddrinfo(res);

  if (!ntop_ok) {
    snprintf(err, err_cap, "failed to format resolved IP address");
    return false;
  }

  int n = is_v6 ? snprintf(out, out_cap, "%s://[%s]:%u%s", scheme, ip_str,
                           (unsigned)port, uri)
                : snprintf(out, out_cap, "%s://%s:%u%s", scheme, ip_str,
                           (unsigned)port, uri);
  if (n <= 0 || (size_t)n >= out_cap) {
    snprintf(err, err_cap, "resolved URL too long");
    return false;
  }
  return true;
}

static bool run_single_hop(HttpHop *hop, uint32_t timeout_ms) {
  struct mg_mgr mgr;
  mg_mgr_init(&mgr);

  char connect_url[2048];
  if (!resolve_connect_url(hop->url, connect_url, sizeof(connect_url), hop->err,
                           sizeof(hop->err))) {
    hop->failed = true;
    mg_mgr_free(&mgr);
    return false;
  }

  struct mg_connection *c =
      mg_http_connect(&mgr, connect_url, http_client_ev, hop);
  if (!c) {
    snprintf(hop->err, sizeof(hop->err), "mg_http_connect failed for URL");
    hop->failed = true;
    mg_mgr_free(&mgr);
    return false;
  }

  uint64_t deadline = mg_millis() + (uint64_t)timeout_ms;
  while (!hop->done && !hop->failed) {
    uint64_t now = mg_millis();
    if (now >= deadline) {
      snprintf(hop->err, sizeof(hop->err), "HTTP request timed out after %u ms",
               (unsigned)timeout_ms);
      hop->failed = true;
      break;
    }
    uint64_t rem = deadline - now;
    int poll_ms = rem > 50u ? 50 : (int)rem;
    mg_mgr_poll(&mgr, poll_ms);
  }

  mg_mgr_free(&mgr);
  return hop->done && !hop->failed;
}

static int l_http_request(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);

  const char *debug_env = getenv("YG_HTTP_DEBUG");
  mg_log_set((debug_env && debug_env[0] == '1') ? MG_LL_DEBUG : MG_LL_NONE);

  lua_getfield(L, 1, "url");
  if (lua_type(L, -1) != LUA_TSTRING) {
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_pushliteral(L, "http.request requires opts.url string");
    return 2;
  }
  size_t url_len = 0;
  const char *orig_url = lua_tolstring(L, -1, &url_len);
  if (has_crlf(orig_url, url_len) || (strncmp(orig_url, "http://", 7) != 0 &&
                                      strncmp(orig_url, "https://", 8) != 0)) {
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_pushliteral(L, "opts.url must be a valid http:// or https:// URL");
    return 2;
  }
  char *cur_url = malloc(url_len + 1);
  if (!cur_url) {
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory");
    return 2;
  }
  memcpy(cur_url, orig_url, url_len + 1);
  lua_pop(L, 1);

  char method_buf[32] = "GET";
  lua_getfield(L, 1, "method");
  if (lua_type(L, -1) == LUA_TSTRING) {
    size_t mlen = 0;
    const char *m = lua_tolstring(L, -1, &mlen);
    if (mlen == 0 || mlen >= sizeof(method_buf) || has_crlf(m, mlen)) {
      lua_pop(L, 1);
      free(cur_url);
      lua_pushnil(L);
      lua_pushliteral(L, "invalid HTTP method");
      return 2;
    }
    memcpy(method_buf, m, mlen + 1);
  }
  lua_pop(L, 1);

  uint32_t timeout_ms = YG_HTTP_DEFAULT_TIMEOUT_MS;
  lua_getfield(L, 1, "timeout_ms");
  if (lua_isinteger(L, -1)) {
    lua_Integer v = lua_tointeger(L, -1);
    if (v > 0) {
      timeout_ms = (uint32_t)v;
    }
  }
  lua_pop(L, 1);

  size_t max_body_bytes = YG_HTTP_DEFAULT_MAX_BODY;
  lua_getfield(L, 1, "max_body_bytes");
  if (lua_isinteger(L, -1)) {
    lua_Integer v = lua_tointeger(L, -1);
    if (v >= 0) {
      max_body_bytes = (size_t)v;
    }
  }
  lua_pop(L, 1);

  bool tail_mode = false;
  lua_getfield(L, 1, "body_mode");
  if (lua_type(L, -1) == LUA_TSTRING) {
    const char *bm = lua_tostring(L, -1);
    if (strcmp(bm, "tail") == 0) {
      tail_mode = true;
    } else if (strcmp(bm, "head") != 0) {
      lua_pop(L, 1);
      free(cur_url);
      lua_pushnil(L);
      lua_pushliteral(L, "opts.body_mode must be 'head' or 'tail'");
      return 2;
    }
  }
  lua_pop(L, 1);

  bool follow_redirects = true;
  lua_getfield(L, 1, "follow_redirects");
  if (lua_isboolean(L, -1)) {
    follow_redirects = lua_toboolean(L, -1) != 0;
  }
  lua_pop(L, 1);

  bool insecure_skip_verify = false;
  lua_getfield(L, 1, "insecure_skip_verify");
  if (lua_isboolean(L, -1)) {
    insecure_skip_verify = lua_toboolean(L, -1) != 0;
  }
  lua_pop(L, 1);

  char *custom_ca_pem = NULL;
  size_t custom_ca_len = 0;
  lua_getfield(L, 1, "ca_file");
  if (lua_type(L, -1) == LUA_TSTRING) {
    const char *ca_path = lua_tostring(L, -1);
    if (!load_ca_file(ca_path, &custom_ca_pem, &custom_ca_len)) {
      lua_pop(L, 1);
      free(cur_url);
      lua_pushnil(L);
      lua_pushliteral(L, "failed to load custom ca_file");
      return 2;
    }
  }
  lua_pop(L, 1);

  char *req_body = NULL;
  size_t req_body_len = 0;
  lua_getfield(L, 1, "body");
  if (lua_type(L, -1) == LUA_TSTRING) {
    const char *b = lua_tolstring(L, -1, &req_body_len);
    if (req_body_len > 0) {
      req_body = malloc(req_body_len);
      if (!req_body) {
        lua_pop(L, 1);
        free(custom_ca_pem);
        free(cur_url);
        lua_pushnil(L);
        lua_pushliteral(L, "out of memory");
        return 2;
      }
      memcpy(req_body, b, req_body_len);
    }
  }
  lua_pop(L, 1);

  HeaderPair *req_headers = NULL;
  size_t req_header_count = 0;
  size_t req_header_cap = 0;
  lua_getfield(L, 1, "headers");
  if (lua_istable(L, -1)) {
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
      if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING) {
        size_t klen = 0;
        size_t vlen = 0;
        const char *k = lua_tolstring(L, -2, &klen);
        const char *v = lua_tolstring(L, -1, &vlen);
        if (klen == 0 || has_crlf(k, klen) || has_crlf(v, vlen)) {
          lua_pop(L, 3);
          free_headers(req_headers, req_header_count);
          free(req_body);
          free(custom_ca_pem);
          free(cur_url);
          lua_pushnil(L);
          lua_pushliteral(L, "invalid characters in HTTP header");
          return 2;
        }
        if (req_header_count == req_header_cap) {
          size_t ncap = req_header_cap ? req_header_cap * 2 : 8;
          HeaderPair *np = realloc(req_headers, ncap * sizeof(HeaderPair));
          if (!np) {
            lua_pop(L, 3);
            free_headers(req_headers, req_header_count);
            free(req_body);
            free(custom_ca_pem);
            free(cur_url);
            lua_pushnil(L);
            lua_pushliteral(L, "out of memory");
            return 2;
          }
          req_headers = np;
          req_header_cap = ncap;
        }
        char *kc = malloc(klen + 1);
        char *vc = malloc(vlen + 1);
        if (!kc || !vc) {
          free(kc);
          free(vc);
          lua_pop(L, 3);
          free_headers(req_headers, req_header_count);
          free(req_body);
          free(custom_ca_pem);
          free(cur_url);
          lua_pushnil(L);
          lua_pushliteral(L, "out of memory");
          return 2;
        }
        memcpy(kc, k, klen + 1);
        memcpy(vc, v, vlen + 1);
        req_headers[req_header_count].name = kc;
        req_headers[req_header_count].value = vc;
        req_header_count++;
      }
      lua_pop(L, 1);
    }
  }
  lua_pop(L, 1);

  HttpHop hop;
  memset(&hop, 0, sizeof(hop));
  bool strip_auth = false;
  char *initial_url = malloc(strlen(cur_url) + 1);
  if (!initial_url) {
    free_headers(req_headers, req_header_count);
    free(req_body);
    free(custom_ca_pem);
    free(cur_url);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory");
    return 2;
  }
  strcpy(initial_url, cur_url);

  bool ok = false;
  for (int redirects = 0; redirects <= YG_HTTP_MAX_REDIRECTS; redirects++) {
    memset(&hop, 0, sizeof(hop));
    hop.url = cur_url;
    hop.method = method_buf;
    hop.req_headers = req_headers;
    hop.req_header_count = req_header_count;
    hop.req_body = req_body;
    hop.req_body_len = req_body_len;
    hop.insecure_skip_verify = insecure_skip_verify;
    hop.strip_auth = strip_auth;
    hop.sink.tail_mode = tail_mode;
    hop.sink.max_bytes = max_body_bytes;

    if (mg_url_is_ssl(cur_url) && !insecure_skip_verify) {
      if (custom_ca_pem) {
        hop.ca_pem = custom_ca_pem;
        hop.ca_pem_len = custom_ca_len;
      } else if (!get_default_ca_bundle(&hop.ca_pem, &hop.ca_pem_len)) {
        snprintf(hop.err, sizeof(hop.err),
                 "no system CA bundle found (set YG_CA_BUNDLE or ca_file)");
        ok = false;
        break;
      }
    }

    ok = run_single_hop(&hop, timeout_ms);
    if (!ok) {
      break;
    }

    if (follow_redirects && is_redirect_status(hop.status)) {
      const char *loc = find_resp_header(&hop, "location");
      if (loc && loc[0] != '\0') {
        if (redirects == YG_HTTP_MAX_REDIRECTS) {
          snprintf(hop.err, sizeof(hop.err), "too many redirects (max %d)",
                   YG_HTTP_MAX_REDIRECTS);
          ok = false;
          break;
        }
        char *next_url = resolve_redirect_url(cur_url, loc);
        if (!next_url) {
          snprintf(hop.err, sizeof(hop.err),
                   "out of memory resolving redirect");
          ok = false;
          break;
        }
        if (!same_origin(initial_url, next_url)) {
          strip_auth = true;
        }
        if (hop.status == 301 || hop.status == 302 || hop.status == 303) {
          strcpy(method_buf, "GET");
          free(req_body);
          req_body = NULL;
          req_body_len = 0;
        }
        free_headers(hop.resp_headers, hop.resp_header_count);
        sink_free(&hop.sink);
        free(cur_url);
        cur_url = next_url;
        continue;
      }
    }
    break;
  }

  free(initial_url);
  free_headers(req_headers, req_header_count);
  free(req_body);
  free(custom_ca_pem);

  if (!ok) {
    char err_copy[256];
    snprintf(err_copy, sizeof(err_copy), "%s",
             hop.err[0] ? hop.err : "HTTP request failed");
    free_headers(hop.resp_headers, hop.resp_header_count);
    sink_free(&hop.sink);
    free(cur_url);
    lua_pushnil(L);
    lua_pushstring(L, err_copy);
    return 2;
  }

  size_t body_out_len = 0;
  char *body_out = sink_linearize(&hop.sink, &body_out_len);
  if (!body_out) {
    free_headers(hop.resp_headers, hop.resp_header_count);
    sink_free(&hop.sink);
    free(cur_url);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory assembling response body");
    return 2;
  }

  lua_createtable(L, 0, 5);
  lua_pushinteger(L, hop.status);
  lua_setfield(L, -2, "status");

  lua_createtable(L, 0, (int)hop.resp_header_count);
  for (size_t i = 0; i < hop.resp_header_count; i++) {
    lua_pushstring(L, hop.resp_headers[i].value);
    lua_setfield(L, -2, hop.resp_headers[i].name);
  }
  lua_setfield(L, -2, "headers");

  lua_pushlstring(L, body_out, body_out_len);
  lua_setfield(L, -2, "body");

  lua_pushboolean(L, hop.sink.truncated ? 1 : 0);
  lua_setfield(L, -2, "truncated");

  lua_pushstring(L, cur_url);
  lua_setfield(L, -2, "final_url");

  free(body_out);
  free_headers(hop.resp_headers, hop.resp_header_count);
  sink_free(&hop.sink);
  free(cur_url);
  return 1;
}

int yg_luaopen_http(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"request", l_http_request},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}
