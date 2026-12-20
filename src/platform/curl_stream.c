// SPDX-License-Identifier: MIT
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#define strncasecmp _strnicmp
#else
#include <arpa/inet.h>
#include <strings.h>
#endif

#include "curl_stream.h"
#include "curl_client.h"
#include "thread.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifdef CDM_STREAM_FETCH_FIXTURE
/* Only the standalone test driver builds this translation unit with hooks. */
bool stream_fixture_configure(CURL *curl);
bool stream_fixture_peer(const char *ip, int port);
#endif

static bool public_ipv4(const unsigned char *ip) {
  static const struct {
    uint32_t base;
    unsigned bits;
  } denied[] = {
      {0x00000000, 8},  /* This network */
      {0x0a000000, 8},  /* Private use */
      {0x64400000, 10}, /* Shared address space */
      {0x7f000000, 8},  /* Loopback */
      {0xa9fe0000, 16}, /* Link-local */
      {0xac100000, 12}, /* Private use */
      {0xc0000000, 24}, /* IETF protocol assignments */
      {0xc0000200, 24}, /* Documentation */
      {0xc0586300, 24}, /* Deprecated 6to4 relay */
      {0xc0a80000, 16}, /* Private use */
      {0xc6120000, 15}, /* Benchmarking */
      {0xc6336400, 24}, /* Documentation */
      {0xcb007100, 24}, /* Documentation */
      {0xe0000000, 3},  /* Multicast, reserved, and broadcast */
  };
  uint32_t address = (uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 |
                     (uint32_t)ip[2] << 8 | ip[3];
  for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) {
    uint32_t mask = UINT32_MAX << (32 - denied[i].bits);
    if ((address & mask) == denied[i].base)
      return false;
  }
  return true;
}

static bool public_ipv6(const unsigned char *ip) {
  /* Global unicast only, with special-use ranges within it excluded. This
   * also excludes mapped IPv4, NAT64, ULA, link-local, and scoped addresses. */
  return (ip[0] & 0xe0) == 0x20 &&
         !(ip[0] == 0x20 && ip[1] == 0x01 &&
           (ip[2] < 2 || (ip[2] == 0x0d && ip[3] == 0xb8))) &&
         !(ip[0] == 0x20 && ip[1] == 0x02) &&
         !(ip[0] == 0x3f && ip[1] == 0xff && ip[2] < 0x10);
}

static bool peer_allowed(const char *ip, int port) {
  unsigned char bytes[16];
  if (!ip)
    return false;
#ifdef CDM_STREAM_FETCH_FIXTURE
  if (stream_fixture_peer(ip, port))
    return true;
#else
  (void)port;
#endif
  if (inet_pton(AF_INET, ip, bytes) == 1)
    return public_ipv4(bytes);
  return inet_pton(AF_INET6, ip, bytes) == 1 && public_ipv6(bytes);
}

static curl_socket_t open_public_socket(void *arg, curlsocktype purpose,
                                       struct curl_sockaddr *address) {
  (void)arg;
  if (purpose != CURLSOCKTYPE_IPCXN)
    return CURL_SOCKET_BAD;
  const void *bytes;
  unsigned port;
  if (address->family == AF_INET && address->addrlen >= sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *peer = (const void *)&address->addr;
    bytes = &peer->sin_addr;
    port = ntohs(peer->sin_port);
  } else if (address->family == AF_INET6 &&
             address->addrlen >= sizeof(struct sockaddr_in6)) {
    const struct sockaddr_in6 *peer = (const void *)&address->addr;
    if (peer->sin6_scope_id)
      return CURL_SOCKET_BAD;
    bytes = &peer->sin6_addr;
    port = ntohs(peer->sin6_port);
  } else {
    return CURL_SOCKET_BAD;
  }
  char ip[INET6_ADDRSTRLEN];
  if (!inet_ntop(address->family, bytes, ip, sizeof(ip)) || !peer_allowed(ip, port))
    return CURL_SOCKET_BAD;
#ifdef _WIN32
  return WSASocketW(address->family, address->socktype, address->protocol,
                    NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(SOCK_CLOEXEC)
  return socket(address->family, address->socktype | SOCK_CLOEXEC,
                address->protocol);
#else
  return socket(address->family, address->socktype, address->protocol);
#endif
}

static int check_connected_peer(void *arg, char *ip, char *local_ip, int port,
                                int local_port) {
  (void)arg;
  (void)local_ip;
  (void)local_port;
  return peer_allowed(ip, port) ? CURL_PREREQFUNC_OK : CURL_PREREQFUNC_ABORT;
}

static CURLU *public_https_url(const char *url, char **host, char **port) {
  CURLU *parsed = curl_url();
  char *scheme = NULL;
  char *zone = NULL;
  bool ok = parsed && url &&
            curl_url_set(parsed, CURLUPART_URL, url, CURLU_DISALLOW_USER) == CURLUE_OK &&
            curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
            strcmp(scheme, "https") == 0 &&
            curl_url_get(parsed, CURLUPART_HOST, host, 0) == CURLUE_OK &&
            curl_url_get(parsed, CURLUPART_PORT, port, CURLU_DEFAULT_PORT) == CURLUE_OK &&
            curl_url_get(parsed, CURLUPART_ZONEID, &zone, 0) == CURLUE_NO_ZONEID;
  if (ok) {
    const char *name = *host;
    unsigned char ipv4[4];
    if (name[0] == '[') {
      char ip[INET6_ADDRSTRLEN];
      size_t length = strlen(name) - 2;
      unsigned char ipv6[16];
      if (length >= sizeof(ip)) {
        ok = false;
      } else {
        memcpy(ip, name + 1, length);
        ip[length] = '\0';
        ok = inet_pton(AF_INET6, ip, ipv6) == 1 && public_ipv6(ipv6);
      }
    } else if (inet_pton(AF_INET, name, ipv4) == 1) {
      ok = public_ipv4(ipv4);
    }
  }
  curl_free(scheme);
  curl_free(zone);
  if (ok)
    return parsed;
  curl_url_cleanup(parsed);
  return NULL;
}

static CURLU *same_public_origin(const char *manifest_url, const char *url) {
  char *manifest_host = NULL, *manifest_port = NULL;
  char *host = NULL, *port = NULL;
  CURLU *manifest = public_https_url(manifest_url, &manifest_host, &manifest_port);
  CURLU *parsed = public_https_url(url, &host, &port);
  bool same = manifest && parsed && strcmp(port, manifest_port) == 0 &&
              strlen(host) == strlen(manifest_host) &&
              strncasecmp(host, manifest_host, strlen(host)) == 0;
  curl_free(manifest_host);
  curl_free(manifest_port);
  curl_free(host);
  curl_free(port);
  curl_url_cleanup(manifest);
  if (same)
    return parsed;
  curl_url_cleanup(parsed);
  return NULL;
}

bool curl_stream_url_allowed(const char *manifest_url, const char *url) {
  CURLU *parsed = same_public_origin(manifest_url, url);
  if (!parsed)
    return false;
  curl_url_cleanup(parsed);
  return true;
}

bool curl_stream_configure(CURL *curl, const char *origin, const char *url) {
  CURLU *parsed = same_public_origin(origin, url);
  char *validated_url = NULL;
  bool ok = curl && parsed &&
            curl_url_get(parsed, CURLUPART_URL, &validated_url, 0) == CURLUE_OK;
#define POLICY_SET(option, value)                                              \
  do {                                                                         \
    if (ok && curl_easy_setopt(curl, option, value) != CURLE_OK)                 \
      ok = false;                                                              \
  } while (0)
  POLICY_SET(CURLOPT_URL, validated_url);
  POLICY_SET(CURLOPT_PROTOCOLS_STR, "https");
  POLICY_SET(CURLOPT_FOLLOWLOCATION, 0L);
  POLICY_SET(CURLOPT_PROXY, "");
  POLICY_SET(CURLOPT_NETRC, (long)CURL_NETRC_IGNORED);
  POLICY_SET(CURLOPT_HTTPAUTH, (long)CURLAUTH_NONE);
  POLICY_SET(CURLOPT_USERNAME, NULL);
  POLICY_SET(CURLOPT_PASSWORD, NULL);
  POLICY_SET(CURLOPT_COOKIE, NULL);
  POLICY_SET(CURLOPT_REFERER, NULL);
  POLICY_SET(CURLOPT_USERAGENT, NULL);
  POLICY_SET(CURLOPT_SSL_VERIFYPEER, 1L);
  POLICY_SET(CURLOPT_SSL_VERIFYHOST, 2L);
  POLICY_SET(CURLOPT_OPENSOCKETFUNCTION, open_public_socket);
  POLICY_SET(CURLOPT_PREREQFUNCTION, check_connected_peer);
  POLICY_SET(CURLOPT_FRESH_CONNECT, 1L);
  POLICY_SET(CURLOPT_FORBID_REUSE, 1L);
  POLICY_SET(CURLOPT_DNS_CACHE_TIMEOUT, 0L);
  POLICY_SET(CURLOPT_ACCEPT_ENCODING, "identity");
  POLICY_SET(CURLOPT_HTTP_CONTENT_DECODING, 0L);
#undef POLICY_SET
#ifdef CDM_STREAM_FETCH_FIXTURE
  ok = ok && stream_fixture_configure(curl);
#endif
  curl_free(validated_url);
  curl_url_cleanup(parsed);
  return ok;
}

CurlStreamBudget curl_stream_budget(const char *manifest_url,
                                    const _Atomic bool *cancel) {
  return (CurlStreamBudget){.manifest_url = manifest_url,
                           .cancel = cancel,
                           .deadline_ms = dm_monotonic_ms() + 4000,
                           .bytes_left = 8 * 1024 * 1024,
                           .requests_left = 16};
}

typedef struct {
  CurlStreamBudget *budget;
  unsigned char *buffer;
  size_t capacity, length, header_bytes;
  uint64_t start, count;
  bool saw_range, valid_range, headers_done;
} StreamResponse;

static bool read_uint(const char **cursor, const char *end, uint64_t *value) {
  const char *start = *cursor;
  *value = 0;
  while (*cursor < end && **cursor >= '0' && **cursor <= '9') {
    unsigned digit = **cursor - '0';
    if (*value > (UINT64_MAX - digit) / 10)
      return false;
    *value = *value * 10 + digit;
    (*cursor)++;
  }
  return *cursor != start;
}

static bool valid_range(const StreamResponse *response, const char *value,
                        const char *end) {
  if (end - value < 6 || strncasecmp(value, "bytes ", 6) != 0)
    return false;
  value += 6;
  uint64_t first, last, total;
  return read_uint(&value, end, &first) && value < end && *value++ == '-' &&
         read_uint(&value, end, &last) && value < end && *value++ == '/' &&
         read_uint(&value, end, &total) && value == end && first == response->start &&
         last >= first && last < total && last - first + 1 == response->count;
}

static bool prefix(const char *value, size_t length, const char *text) {
  return length >= strlen(text) && strncasecmp(value, text, strlen(text)) == 0;
}

static size_t receive_header(char *data, size_t size, size_t count, void *arg) {
  StreamResponse *response = arg;
  size_t bytes = size * count;
  if (bytes > 64 * 1024 - response->header_bytes)
    return 0;
  response->header_bytes += bytes;
  if (prefix(data, bytes, "HTTP/")) {
    response->saw_range = response->valid_range = response->headers_done = false;
    return bytes;
  }
  if (response->headers_done)
    return bytes;
  if (bytes == 2 && memcmp(data, "\r\n", 2) == 0) {
    response->headers_done = true;
    return bytes;
  }
  const char *value = memchr(data, ':', bytes);
  if (!value)
    return bytes;
  size_t name_length = value++ - data;
  const char *end = data + bytes;
  while (value < end && (*value == ' ' || *value == '\t'))
    value++;
  while (end > value && strchr(" \t\r\n", end[-1]) && end[-1])
    end--;
  if (name_length == 13 && prefix(data, name_length, "Content-Range")) {
    response->valid_range = !response->saw_range && valid_range(response, value, end);
    response->saw_range = true;
  } else if (name_length == 16 && prefix(data, name_length, "Content-Encoding")) {
    if (end - value != 8 || !prefix(value, 8, "identity"))
      return 0;
  } else if (name_length == 12 && prefix(data, name_length, "Content-Type")) {
    if (prefix(value, end - value, "text/html") ||
        prefix(value, end - value, "application/xhtml+xml"))
      return 0;
  }
  return bytes;
}

static size_t receive_body(char *data, size_t size, size_t count, void *arg) {
  StreamResponse *response = arg;
  size_t bytes = size * count;
  size_t remaining = response->budget->bytes_left;
  response->budget->bytes_left -= bytes < remaining ? bytes : remaining;
  if (bytes > remaining || bytes > response->capacity - response->length)
    return 0;
  memcpy(response->buffer + response->length, data, bytes);
  response->length += bytes;
  return bytes;
}

static bool looks_like_html(const unsigned char *data, size_t length) {
  if (length >= 3 && memcmp(data, "\xef\xbb\xbf", 3) == 0) {
    data += 3;
    length -= 3;
  }
  while (length && *data && strchr(" \t\r\n", *data)) {
    data++;
    length--;
  }
  const char *text = (const char *)data;
  return prefix(text, length, "<!doctype html") || prefix(text, length, "<html") ||
         prefix(text, length, "<head") || prefix(text, length, "<body") ||
         prefix(text, length, "<form");
}

bool curl_stream_get(CurlStreamBudget *budget, const char *url,
                     uint64_t range_start, uint64_t range_length,
                     unsigned char *buffer, size_t capacity, size_t *length) {
  if (!length)
    return false;
  *length = 0;
  if (!budget || !buffer || !capacity || !budget->requests_left ||
      !budget->bytes_left || (budget->cancel && atomic_load(budget->cancel)) ||
      !(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_ASYNCHDNS))
    return false;
  if (capacity > budget->bytes_left)
    capacity = budget->bytes_left;
  if (range_length) {
    if (range_length > capacity || range_length - 1 > UINT64_MAX - range_start)
      return false;
    capacity = (size_t)range_length;
  }
  int64_t remaining_ms = budget->deadline_ms - dm_monotonic_ms();
  CURL *curl = remaining_ms > 0 && remaining_ms <= LONG_MAX ? curl_easy_init() : NULL;
  if (!curl)
    return false;
  StreamResponse response = {.budget = budget, .buffer = buffer, .capacity = capacity,
                             .start = range_start, .count = range_length};
  bool ok = curl_stream_configure(curl, budget->manifest_url, url);
#define STREAM_SET(option, value)                                              \
  do {                                                                         \
    if (curl_easy_setopt(curl, option, value) != CURLE_OK)                       \
      ok = false;                                                              \
  } while (0)
  STREAM_SET(CURLOPT_HTTPGET, 1L);
  STREAM_SET(CURLOPT_NOSIGNAL, 1L);
  STREAM_SET(CURLOPT_TIMEOUT_MS, (long)remaining_ms);
  STREAM_SET(CURLOPT_FAILONERROR, 1L);
  STREAM_SET(CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)capacity);
  STREAM_SET(CURLOPT_HEADERFUNCTION, receive_header);
  STREAM_SET(CURLOPT_HEADERDATA, &response);
  STREAM_SET(CURLOPT_WRITEFUNCTION, receive_body);
  STREAM_SET(CURLOPT_WRITEDATA, &response);
  char range[48];
  if (range_length) {
    snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64,
             range_start, range_start + (range_length - 1));
    STREAM_SET(CURLOPT_RANGE, range);
  }
#undef STREAM_SET
  long status = 0;
  if (ok) {
    budget->requests_left--;
    ok = curl_perform_interruptible(curl, budget->cancel, NULL) == CURLE_OK &&
         curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK &&
         status == (range_length ? 206 : 200) && response.length &&
         (range_length ? response.valid_range && response.length == range_length
                       : !response.saw_range) &&
         !looks_like_html(buffer, response.length) &&
         dm_monotonic_ms() < budget->deadline_ms;
  }
  curl_easy_cleanup(curl);
  if (ok)
    *length = response.length;
  return ok;
}
