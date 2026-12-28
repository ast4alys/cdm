// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "checker.h"

#include "manifest.h"
#include "signature.h"
#include "../platform/file_io.h"

#include "../platform/curl_client.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

#define CDM_UPDATE_MAX_REDIRECTS 5
#define CDM_UPDATE_CONNECT_TIMEOUT_SEC 5L
#define CDM_UPDATE_TOTAL_TIMEOUT_SEC 10L
#define CDM_UPDATE_DOWNLOAD_TIMEOUT_SEC 300L
#define CDM_UPDATE_DOWNLOAD_MAX_BYTES (2ULL * 1024ULL * 1024ULL * 1024ULL)

typedef struct {
  char scheme[8];
  char host[256];
  char authority[512];
  size_t authority_start;
  size_t authority_length;
} ParsedUrl;

typedef struct {
  char *body;
  size_t length;
  size_t limit;
  bool too_large;
  char location[CDM_UPDATE_URL_MAX];
  bool has_location;
  char etag[CDM_UPDATE_ETAG_MAX];
} FetchState;

static bool parse_url(const char *url, ParsedUrl *out) {
  if (!url || !out)
    return false;
  size_t length = strlen(url);
  if (length == 0 || length >= CDM_UPDATE_URL_MAX)
    return false;
  for (size_t i = 0; i < length; i++) {
    unsigned char c = (unsigned char)url[i];
    if (c <= 0x20 || c == 0x7f)
      return false;
  }

  const char *separator = strstr(url, "://");
  if (!separator || separator == url || (size_t)(separator - url) >= 8)
    return false;
  ParsedUrl parsed = {0};
  for (const char *p = url; p < separator; p++) {
    if (!isalnum((unsigned char)*p) && *p != '+' && *p != '-' && *p != '.')
      return false;
    parsed.scheme[p - url] = (char)tolower((unsigned char)*p);
  }
  parsed.scheme[separator - url] = '\0';

  const char *authority = separator + 3;
  const char *end = authority;
  while (*end && *end != '/' && *end != '?' && *end != '#')
    end++;
  size_t authority_length = (size_t)(end - authority);
  if (authority_length == 0 || authority_length >= sizeof(parsed.authority))
    return false;

  const char *host_start = authority;
  const char *at = memchr(authority, '@', authority_length);
  if (at)
    host_start = at + 1;

  const char *host_end = end;
  if (*host_start == '[') {
    const char *closing = memchr(host_start, ']', (size_t)(end - host_start));
    if (!closing)
      return false;
    host_end = closing + 1;
  } else {
    const char *colon = memchr(host_start, ':', (size_t)(end - host_start));
    if (colon)
      host_end = colon;
  }
  size_t host_length = (size_t)(host_end - host_start);
  if (host_length == 0 || host_length >= sizeof(parsed.host))
    return false;
  for (size_t i = 0; i < host_length; i++)
    parsed.host[i] = (char)tolower((unsigned char)host_start[i]);
  parsed.host[host_length] = '\0';

  memcpy(parsed.authority, authority, authority_length);
  parsed.authority[authority_length] = '\0';
  parsed.authority_start = (size_t)(authority - url);
  parsed.authority_length = authority_length;

  *out = parsed;
  return true;
}

static bool host_is_loopback(const char *host) {
  return strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0 ||
         strcmp(host, "[::1]") == 0;
}

static bool feed_redirect_allowed(const char *origin, const ParsedUrl *base,
                                  const ParsedUrl *target) {
  if (strcmp(base->scheme, "https") == 0 &&
      strcmp(target->scheme, "https") != 0)
    return false;
  if (strcmp(base->host, target->host) == 0)
    return true;
  static const char release_prefix[] = "https://github.com/ast4alys/cdm/releases/";
  return strncmp(origin, release_prefix, sizeof(release_prefix) - 1) == 0 &&
         strcmp(base->authority, "github.com") == 0 &&
         strcmp(target->authority, "release-assets.githubusercontent.com") == 0 &&
         strcmp(target->scheme, "https") == 0;
}

bool cdm_update_url_allowed(const char *url) {
  ParsedUrl parsed;
  if (!parse_url(url, &parsed))
    return false;
  if (strcmp(parsed.scheme, "https") == 0)
    return true;
  if (strcmp(parsed.scheme, "http") == 0)
    return host_is_loopback(parsed.host);
  return false;
}

void cdm_update_platform_url(const char *channel, const char *os, const char *arch,
                             char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  const char *selected = channel && strcmp(channel, "rc") == 0 ? "rc" : "stable";
  if (os && arch) {
    snprintf(out, out_size,
             "https://github.com/ast4alys/cdm/releases/latest/download/"
             "update-%s-%s-%s.json", selected, os, arch);
  } else {
    snprintf(out, out_size,
             "https://github.com/ast4alys/cdm/releases/latest/download/"
             "update-%s.json", selected);
  }
}

void cdm_update_default_url(const char *channel, char *out, size_t out_size) {
  cdm_update_platform_url(channel, NULL, NULL, out, out_size);
}

static size_t header_callback(void *data, size_t size, size_t nmemb,
                              void *userdata) {
  FetchState *state = userdata;
  size_t total = size * nmemb;
  const char *text = data;

  if (total >= 5 && strncasecmp(text, "HTTP/", 5) == 0) {
    /* A new response starts; drop headers from an intermediate redirect. */
    state->location[0] = '\0';
    state->has_location = false;
    state->etag[0] = '\0';
    return total;
  }

  const size_t location_prefix = 9; /* "Location:" */
  if (total > location_prefix &&
      strncasecmp(text, "Location:", location_prefix) == 0) {
    const char *value = text + location_prefix;
    size_t length = total - location_prefix;
    while (length && (*value == ' ' || *value == '\t')) {
      value++;
      length--;
    }
    while (length && (value[length - 1] == '\r' || value[length - 1] == '\n' ||
                      value[length - 1] == ' ' || value[length - 1] == '\t'))
      length--;
    if (length > 0 && length < sizeof(state->location)) {
      memcpy(state->location, value, length);
      state->location[length] = '\0';
      state->has_location = true;
    }
    return total;
  }

  const size_t etag_prefix = 5; /* "ETag:" */
  if (total > etag_prefix && strncasecmp(text, "ETag:", etag_prefix) == 0) {
    const char *value = text + etag_prefix;
    size_t length = total - etag_prefix;
    while (length && (*value == ' ' || *value == '\t')) {
      value++;
      length--;
    }
    while (length && (value[length - 1] == '\r' || value[length - 1] == '\n' ||
                      value[length - 1] == ' ' || value[length - 1] == '\t'))
      length--;
    if (length > 0 && length < sizeof(state->etag)) {
      memcpy(state->etag, value, length);
      state->etag[length] = '\0';
    }
  }
  return total;
}

static size_t write_callback(void *data, size_t size, size_t nmemb,
                             void *userdata) {
  FetchState *state = userdata;
  size_t total = size * nmemb;
  if (total == 0)
    return 0;
  if (state->length > state->limit || total > state->limit - state->length) {
    state->too_large = true;
    return 0;
  }
  memcpy(state->body + state->length, data, total);
  state->length += total;
  state->body[state->length] = '\0';
  return total;
}

static bool resolve_location(const char *base, const char *location, char *out,
                             size_t out_size, char *error, size_t error_size) {
  ParsedUrl parsed;
  if (!parse_url(base, &parsed)) {
    snprintf(error, error_size, "invalid base URL");
    return false;
  }

  int written = -1;
  if (strncasecmp(location, "https://", 8) == 0 ||
      strncasecmp(location, "http://", 7) == 0) {
    written = snprintf(out, out_size, "%s", location);
  } else if (location[0] == '/' && location[1] == '/') {
    written = snprintf(out, out_size, "%s:%s", parsed.scheme, location);
  } else if (location[0] == '/') {
    written = snprintf(out, out_size, "%s://%s%s", parsed.scheme,
                       parsed.authority, location);
  } else {
    size_t base_length = strlen(base);
    size_t cut = base_length;
    while (cut > parsed.authority_start + parsed.authority_length &&
           base[cut - 1] != '/')
      cut--;
    if (cut == parsed.authority_start + parsed.authority_length)
      written = snprintf(out, out_size, "%.*s/%s", (int)cut, base, location);
    else
      written = snprintf(out, out_size, "%.*s%s", (int)cut, base, location);
  }
  if (written < 0 || (size_t)written >= out_size) {
    snprintf(error, error_size, "redirect URL is too long");
    return false;
  }
  return true;
}

static CdmUpdateFetchResult perform_request(
    const char *url, const char *etag, const char *user_agent,
    const DownloadManagerConfig *config, FetchState *state, long *status,
    char *error, size_t error_size) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(error, error_size, "could not initialise libcurl");
    return CDM_UPDATE_FETCH_ERROR;
  }

  CURLcode setup = CURLE_OK;
  if (config)
    setup = curl_apply_proxy(curl, config);

  char etag_header[CDM_UPDATE_ETAG_MAX + 32];
  struct curl_slist *headers = NULL;
  if (setup == CURLE_OK && etag && etag[0]) {
    snprintf(etag_header, sizeof(etag_header), "If-None-Match: %s", etag);
    headers = curl_slist_append(headers, etag_header);
    if (!headers)
      setup = CURLE_OUT_OF_MEMORY;
  }

  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_URL, url);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                             CDM_UPDATE_CONNECT_TIMEOUT_SEC);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                             CDM_UPDATE_TOTAL_TIMEOUT_SEC);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_USERAGENT,
                             user_agent && user_agent[0]
                                 ? user_agent
                                 : "cdm-update/1");
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  if (setup == CURLE_OK && headers)
    setup = curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
#if LIBCURL_VERSION_NUM >= 0x075500
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                             (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HEADERDATA, state);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_WRITEDATA, state);

  CdmUpdateFetchResult result = CDM_UPDATE_FETCH_ERROR;
  if (setup != CURLE_OK) {
    snprintf(error, error_size, "could not configure the request: %s",
             curl_easy_strerror(setup));
  } else {
    CURLcode performed = curl_easy_perform(curl);
    if (performed != CURLE_OK) {
      if (state->too_large) {
        snprintf(error, error_size,
                 "update response is larger than the 256 KiB limit");
        result = CDM_UPDATE_FETCH_TOO_LARGE;
      } else {
        snprintf(error, error_size, "network error: %s",
                 curl_easy_strerror(performed));
      }
    } else if (state->too_large) {
      snprintf(error, error_size,
               "update response is larger than the 256 KiB limit");
      result = CDM_UPDATE_FETCH_TOO_LARGE;
    } else {
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      *status = code;
      result = CDM_UPDATE_FETCH_OK;
    }
  }

  if (headers)
    curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return result;
}

CdmUpdateFetchResult cdm_update_fetch(
    const char *url, const char *etag, const char *user_agent,
    const DownloadManagerConfig *config, char *body, size_t body_capacity,
    size_t *body_size, char *new_etag, size_t new_etag_size, char *error,
    size_t error_size) {
  if (body_size)
    *body_size = 0;
  if (new_etag && new_etag_size)
    new_etag[0] = '\0';
  if (error && error_size)
    error[0] = '\0';
  if (!url || !body || body_capacity < 2) {
    snprintf(error, error_size, "invalid fetch buffer");
    return CDM_UPDATE_FETCH_ERROR;
  }

  char current[CDM_UPDATE_URL_MAX];
  if (strlen(url) >= sizeof(current)) {
    snprintf(error, error_size, "update URL is too long");
    return CDM_UPDATE_FETCH_ERROR;
  }
  strcpy(current, url);

  size_t limit = body_capacity - 1;
  if (limit > CDM_UPDATE_MANIFEST_MAX_BYTES)
    limit = CDM_UPDATE_MANIFEST_MAX_BYTES;
  body[0] = '\0';

  for (int redirects = 0; redirects <= CDM_UPDATE_MAX_REDIRECTS; redirects++) {
    if (!cdm_update_url_allowed(current)) {
      snprintf(error, error_size,
               "update checks require https (loopback http is allowed)");
      return CDM_UPDATE_FETCH_INSECURE;
    }

    FetchState state = {
        .body = body,
        .length = 0,
        .limit = limit,
        .too_large = false,
    };
    long status = 0;
    CdmUpdateFetchResult result = perform_request(
        current, etag, user_agent, config, &state, &status, error, error_size);
    if (result != CDM_UPDATE_FETCH_OK)
      return result;

    if (status == 200) {
      if (body_size)
        *body_size = state.length;
      body[state.length] = '\0';
      if (new_etag && new_etag_size) {
        snprintf(new_etag, new_etag_size, "%s", state.etag);
      }
      return CDM_UPDATE_FETCH_OK;
    }
    if (status == 304) {
      body[0] = '\0';
      if (new_etag && new_etag_size) {
        snprintf(new_etag, new_etag_size, "%s",
                 state.etag[0] ? state.etag : (etag ? etag : ""));
      }
      return CDM_UPDATE_FETCH_NOT_MODIFIED;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      if (!state.has_location || redirects == CDM_UPDATE_MAX_REDIRECTS) {
        snprintf(error, error_size, "too many redirects");
        return CDM_UPDATE_FETCH_ERROR;
      }
      ParsedUrl base;
      ParsedUrl target;
      char next[CDM_UPDATE_URL_MAX];
      if (!parse_url(current, &base) ||
          !resolve_location(current, state.location, next, sizeof(next), error,
                            error_size)) {
        return CDM_UPDATE_FETCH_ERROR;
      }
      if (!parse_url(next, &target)) {
        snprintf(error, error_size, "redirect target is not a valid URL");
        return CDM_UPDATE_FETCH_ERROR;
      }
      if (!feed_redirect_allowed(url, &base, &target)) {
        snprintf(error, error_size,
                 "redirect to a different host is not allowed");
        return CDM_UPDATE_FETCH_ERROR;
      }
      strcpy(current, next);
      continue;
    }

    snprintf(error, error_size, "update server returned HTTP %ld", status);
    return status == 404 ? CDM_UPDATE_FETCH_NOT_FOUND : CDM_UPDATE_FETCH_ERROR;
  }

  snprintf(error, error_size, "too many redirects");
  return CDM_UPDATE_FETCH_ERROR;
}

bool cdm_update_fetch_signature(const char *url, const char *user_agent,
                                const DownloadManagerConfig *config,
                                const char *body, size_t body_size,
                                char *error, size_t error_size) {
  char signature_url[CDM_UPDATE_URL_MAX];
  size_t length = strcspn(url, "?#");
  if (snprintf(signature_url, sizeof(signature_url), "%.*s.sig%s",
               (int)length, url, url + length) >= (int)sizeof(signature_url)) {
    snprintf(error, error_size, "the feed signature URL is too long");
    return false;
  }
  char signature[CDM_UPDATE_SIGNATURE_MAX + 1];
  char detail[160] = {0};
  size_t size = 0;
  if (cdm_update_fetch(signature_url, NULL, user_agent, config, signature,
                       sizeof(signature), &size, NULL, 0, detail,
                       sizeof(detail)) != CDM_UPDATE_FETCH_OK) {
    snprintf(error, error_size, "could not fetch the feed signature: %s", detail);
    return false;
  }
  if (memchr(signature, '\0', size)) {
    snprintf(error, error_size, "the feed signature contains invalid bytes");
    return false;
  }
  return cdm_update_verify_feed(body, body_size, signature, error, error_size);
}

/* Asset download --------------------------------------------------------- */

typedef struct {
  FILE *file;
  unsigned long long written;
  unsigned long long limit;
  bool too_large;
  bool io_error;
  long status;
  char location[CDM_UPDATE_URL_MAX];
  bool has_location;
  CdmUpdateDownloadProgress progress;
  void *context;
} DownloadState;

static size_t download_header_callback(void *data, size_t size, size_t nmemb,
                                       void *userdata) {
  DownloadState *state = userdata;
  size_t total = size * nmemb;
  const char *text = data;
  if (total >= 5 && strncasecmp(text, "HTTP/", 5) == 0) {
    const char *space = memchr(text, ' ', total);
    state->status = space && (size_t)(text + total - space) >= 4
                        ? (space[1] - '0') * 100 + (space[2] - '0') * 10 +
                              (space[3] - '0')
                        : 0;
    state->location[0] = '\0';
    state->has_location = false;
    return total;
  }
  const size_t prefix = 9; /* "Location:" */
  if (total > prefix && strncasecmp(text, "Location:", prefix) == 0) {
    const char *value = text + prefix;
    size_t length = total - prefix;
    while (length && (*value == ' ' || *value == '\t')) {
      value++;
      length--;
    }
    while (length && (value[length - 1] == '\r' || value[length - 1] == '\n' ||
                      value[length - 1] == ' ' || value[length - 1] == '\t'))
      length--;
    if (length > 0 && length < sizeof(state->location)) {
      memcpy(state->location, value, length);
      state->location[length] = '\0';
      state->has_location = true;
    }
  }
  return total;
}

static size_t download_write_callback(void *data, size_t size, size_t nmemb,
                                      void *userdata) {
  DownloadState *state = userdata;
  size_t total = size * nmemb;
  if (state->status != 200)
    return total;
  if ((unsigned long long)total > state->limit - state->written) {
    state->too_large = true;
    return 0;
  }
  if (fwrite(data, 1, total, state->file) != total) {
    state->io_error = true;
    return 0;
  }
  state->written += (unsigned long long)total;
  if (state->progress)
    state->progress(state->written, state->context);
  return total;
}

static CdmUpdateFetchResult download_request(
    const char *url, const char *user_agent,
    const DownloadManagerConfig *config, DownloadState *state, long *status,
    char *error, size_t error_size) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(error, error_size, "could not initialise libcurl");
    return CDM_UPDATE_FETCH_ERROR;
  }

  CURLcode setup = CURLE_OK;
  if (config)
    setup = curl_apply_proxy(curl, config);

  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_URL, url);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                             CDM_UPDATE_CONNECT_TIMEOUT_SEC);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                             CDM_UPDATE_DOWNLOAD_TIMEOUT_SEC);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_USERAGENT,
                             user_agent && user_agent[0] ? user_agent
                                                         : "cdm-update/1");
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
#if LIBCURL_VERSION_NUM >= 0x075500
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                             (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION,
                             download_header_callback);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_HEADERDATA, state);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                             download_write_callback);
  if (setup == CURLE_OK)
    setup = curl_easy_setopt(curl, CURLOPT_WRITEDATA, state);

  CdmUpdateFetchResult result = CDM_UPDATE_FETCH_ERROR;
  if (setup != CURLE_OK) {
    snprintf(error, error_size, "could not configure the download: %s",
             curl_easy_strerror(setup));
  } else {
    CURLcode performed = curl_easy_perform(curl);
    if (performed != CURLE_OK) {
      if (state->too_large)
        snprintf(error, error_size,
                 "the release asset is larger than the manifest declares");
      else if (state->io_error)
        snprintf(error, error_size, "could not write the release asset");
      else
        snprintf(error, error_size, "download failed: %s",
                 curl_easy_strerror(performed));
      if (state->too_large)
        result = CDM_UPDATE_FETCH_TOO_LARGE;
    } else if (state->too_large) {
      snprintf(error, error_size,
               "the release asset is larger than the manifest declares");
      result = CDM_UPDATE_FETCH_TOO_LARGE;
    } else if (state->io_error) {
      snprintf(error, error_size, "could not write the release asset");
    } else {
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      *status = code;
      result = CDM_UPDATE_FETCH_OK;
    }
  }

  curl_easy_cleanup(curl);
  return result;
}

typedef struct {
  const char *url;
  unsigned long long size;
  const DownloadManagerConfig *config;
  char *error;
  size_t error_size;
  CdmUpdateDownloadProgress progress;
  void *context;
  CdmUpdateFetchResult result;
} DownloadJob;

static bool download_to_stream(FILE *file, void *context) {
  DownloadJob *job = context;
  const char *url = job->url;
  char *error = job->error;
  size_t error_size = job->error_size;
  unsigned long long expected_size = job->size;
  unsigned long long limit = expected_size ? expected_size : CDM_UPDATE_DOWNLOAD_MAX_BYTES;
  char current[CDM_UPDATE_URL_MAX];
  snprintf(current, sizeof(current), "%s", url);
  const char *user_agent = "cdm-update/1";
  CdmUpdateFetchResult outcome = CDM_UPDATE_FETCH_ERROR;
  for (int redirects = 0; redirects <= CDM_UPDATE_MAX_REDIRECTS; redirects++) {
    if (!cdm_update_url_allowed(current)) {
      snprintf(error, error_size,
               "downloads require https (loopback http is allowed)");
      outcome = CDM_UPDATE_FETCH_INSECURE;
      break;
    }
    DownloadState state = {
        .file = file,
        .limit = limit,
        .progress = job->progress,
        .context = job->context,
    };
    long status = 0;
    CdmUpdateFetchResult result =
        download_request(current, user_agent, job->config, &state, &status, error,
                         error_size);
    if (result != CDM_UPDATE_FETCH_OK) {
      outcome = result;
      break;
    }
    if (status == 200) {
      if (state.written != expected_size && expected_size > 0) {
        snprintf(error, error_size,
                 "downloaded %llu bytes but the manifest declares %llu",
                 state.written, expected_size);
        outcome = CDM_UPDATE_FETCH_ERROR;
      } else {
        outcome = CDM_UPDATE_FETCH_OK;
      }
      break;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      if (!state.has_location || redirects == CDM_UPDATE_MAX_REDIRECTS) {
        snprintf(error, error_size, "too many redirects");
        break;
      }
      ParsedUrl base;
      ParsedUrl target;
      char next[CDM_UPDATE_URL_MAX];
      if (!parse_url(current, &base) ||
          !resolve_location(current, state.location, next, sizeof(next), error,
                            error_size))
        break;
      if (!parse_url(next, &target)) {
        snprintf(error, error_size, "redirect target is not a valid URL");
        break;
      }
      if (!feed_redirect_allowed(url, &base, &target)) {
        snprintf(error, error_size,
                 "redirect to a different host is not allowed");
        break;
      }
      strcpy(current, next);
      continue;
    }
    snprintf(error, error_size, "update server returned HTTP %ld", status);
    break;
  }

  job->result = outcome;
  return outcome == CDM_UPDATE_FETCH_OK;
}

CdmUpdateFetchResult cdm_update_download_with_progress(
    const char *url, const char *destination, unsigned long long expected_size,
    const DownloadManagerConfig *config, char *error, size_t error_size,
    CdmUpdateDownloadProgress progress, void *context) {
  if (error && error_size)
    error[0] = '\0';
  if (!url || strlen(url) >= CDM_UPDATE_URL_MAX || !destination ||
      !destination[0] || expected_size > CDM_UPDATE_DOWNLOAD_MAX_BYTES) {
    snprintf(error, error_size, "invalid update download URL, path, or size");
    return CDM_UPDATE_FETCH_ERROR;
  }
  DownloadJob job = {.url = url, .size = expected_size, .config = config,
                     .error = error, .error_size = error_size,
                     .progress = progress, .context = context,
                     .result = CDM_UPDATE_FETCH_ERROR};
  if (file_write_replace_stream(destination, download_to_stream, &job))
    return CDM_UPDATE_FETCH_OK;
  if (error && error_size && !error[0])
    snprintf(error, error_size, "could not store the downloaded asset");
  return job.result == CDM_UPDATE_FETCH_OK ? CDM_UPDATE_FETCH_ERROR : job.result;
}

CdmUpdateFetchResult cdm_update_download(
    const char *url, const char *destination, unsigned long long expected_size,
    const DownloadManagerConfig *config, char *error, size_t error_size) {
  return cdm_update_download_with_progress(url, destination, expected_size,
                                           config, error, error_size, NULL, NULL);
}
