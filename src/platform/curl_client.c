// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "curl_client.h"
#include "curl_stream.h"
#include "thread.h"

#include "../utils/log.h"
#include "../utils/redact.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strncasecmp _strnicmp
#define strcasecmp _stricmp
#define strtok_r strtok_s
#else
#include <strings.h>
#endif

/* Internal helpers */

/**
 * libcurl header callback – called once per response header line.
 *
 * Capture range support and the complete size from a one-byte range reply.
 */
typedef struct {
  FileInfo *info;
  uint64_t range_total;
  bool has_range_total;
  bool body_aborted;
  bool non_identity;
  unsigned range_headers;
  unsigned etag_headers;
  char date[128];
} ProbeState;

static void copy_header_value(char *out, size_t capacity, const char *data,
                              size_t total, size_t prefix_len) {
  const char *value = data + prefix_len;
  size_t n = total - prefix_len;
  while (n && (*value == ' ' || *value == '\t')) {
    value++;
    n--;
  }
  while (n && (value[n - 1] == '\r' || value[n - 1] == '\n' ||
               value[n - 1] == ' ' || value[n - 1] == '\t'))
    n--;
  if (n >= capacity) {
    out[0] = '\0';
    return;
  }
  memcpy(out, value, n);
  out[n] = '\0';
}

static void clear_unsafe_validator(char *value) {
  for (const unsigned char *p = (const unsigned char *)value; *p; p++)
    if (*p < 32 || *p == 127) {
      value[0] = '\0';
      return;
    }
}

void curl_client_read_validators(FileInfo *info, const char *data, size_t length) {
  if (length > 5 && strncasecmp(data, "ETag:", 5) == 0) {
    copy_header_value(info->etag, sizeof(info->etag), data, length, 5);
    clear_unsafe_validator(info->etag);
  }
  if (length > 14 && strncasecmp(data, "Last-Modified:", 14) == 0) {
    copy_header_value(info->last_modified, sizeof(info->last_modified), data,
                      length, 14);
    clear_unsafe_validator(info->last_modified);
  }
}

static size_t probe_header_callback(void *data, size_t size, size_t nmemb,
                                    void *userdata) {
  ProbeState *state = userdata;
  size_t total = size * nmemb;

  /* Redirects and intermediate HTTP responses may have different headers. */
  if (total >= 5 && strncasecmp(data, "HTTP/", 5) == 0) {
    memset(state->info, 0, sizeof(*state->info));
    state->has_range_total = false;
    state->date[0] = 0;
    state->non_identity = false;
    state->range_headers = state->etag_headers = 0;
  }
  if (total >= 19 &&
      strncasecmp((char *)data, "Accept-Ranges: bytes", 19) == 0) {
    state->info->supports_ranges = true;
  }
  if (total > 20 && strncasecmp(data, "Content-Disposition:", 20) == 0) {
    copy_header_value(state->info->content_disposition,
                      sizeof(state->info->content_disposition), data, total,
                      20);
  }
  if (total > 5 && strncasecmp(data, "Date:", 5) == 0)
    copy_header_value(state->date, sizeof(state->date), data, total, 5);
  curl_client_read_validators(state->info, data, total);
  if (total > 5 && strncasecmp(data, "ETag:", 5) == 0 && ++state->etag_headers > 1)
    state->info->etag[0] = 0;
  if (total > 17 && strncasecmp(data, "Content-Encoding:", 17) == 0) {
    char encoding[32];
    copy_header_value(encoding, sizeof(encoding), data, total, 17);
    state->non_identity |= strcasecmp(encoding, "identity") != 0;
  }
  if (total > 14 && strncasecmp(data, "Content-Range:", 14) == 0) {
    state->range_headers++;
    char value[96];
    size_t n = total - 14;
    if (n >= sizeof(value))
      return total;
    memcpy(value, (char *)data + 14, n);
    value[n] = '\0';
    char *cursor = value;
    while (*cursor == ' ' || *cursor == '\t')
      cursor++;
    if (strncasecmp(cursor, "bytes ", 6) != 0)
      return total;
    cursor += 6;
    errno = 0;
    char *end = NULL;
    unsigned long long first = strtoull(cursor, &end, 10);
    if (errno || end == cursor || *end != '-')
      return total;
    cursor = end + 1;
    unsigned long long last = strtoull(cursor, &end, 10);
    if (errno || end == cursor || *end != '/')
      return total;
    cursor = end + 1;
    unsigned long long size_bytes = strtoull(cursor, &end, 10);
    if (errno || end == cursor || first != 0 || last != 0 ||
        size_bytes == 0 || (*end != '\r' && *end != '\n' && *end != '\0'))
      return total;
    state->range_total = (uint64_t)size_bytes;
    state->has_range_total = true;
  }
  return total; // must return the number of bytes consumed
}

static size_t probe_body_callback(char *data, size_t size, size_t nmemb,
                                  void *userdata) {
  (void)data;
  ProbeState *state = userdata;
  (void)size;
  (void)nmemb;
  state->body_aborted = true;
  return 0; /* Headers are enough; never download an ignored full response. */
}

/* Public API */

CURLcode curl_apply_proxy(CURL *curl, const DownloadManagerConfig *config) {
  if (!curl || !config)
    return CURLE_BAD_FUNCTION_ARGUMENT;
  if (config->proxy_mode == PROXY_NONE)
    return CURLE_OK;

  /* The selected mode controls the protocol, independent of the URL scheme. */
  const char *address = strstr(config->proxy_url, "://");
  if (!address || !address[3])
    return CURLE_BAD_FUNCTION_ARGUMENT;
  address += 3;
  CURLcode code = curl_easy_setopt(curl, CURLOPT_PROXY, address);
  if (code == CURLE_OK)
    code = curl_easy_setopt(curl, CURLOPT_PROXYTYPE,
                            config->proxy_mode == PROXY_HTTP
                                ? (long)CURLPROXY_HTTP
                                : (long)CURLPROXY_SOCKS5_HOSTNAME);
  if (code == CURLE_OK)
    code = curl_easy_setopt(curl, CURLOPT_NOPROXY, "");
  if (code == CURLE_OK && config->proxy_username[0])
    code = curl_easy_setopt(curl, CURLOPT_PROXYUSERNAME,
                            config->proxy_username);
  if (code == CURLE_OK && config->proxy_password[0])
    code = curl_easy_setopt(curl, CURLOPT_PROXYPASSWORD,
                            config->proxy_password);
  if (code == CURLE_OK && config->proxy_mode == PROXY_HTTP &&
      (config->proxy_username[0] || config->proxy_password[0]))
    code = curl_easy_setopt(curl, CURLOPT_PROXYAUTH, (long)CURLAUTH_ANY);
  return code;
}

CURLcode curl_apply_origin_auth(CURL *curl, const RequestContext *ctx) {
  if (!curl)
    return CURLE_BAD_FUNCTION_ARGUMENT;
  CURLcode code = curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 0L);
  if (code != CURLE_OK || !ctx ||
      (!ctx->negotiated_auth && (!ctx->auth_user || !ctx->auth_user[0]) &&
       (!ctx->auth_password || !ctx->auth_password[0])))
    return code;
  long methods = CURLAUTH_BASIC;
  if (ctx->negotiated_auth) {
    const curl_version_info_data *info = curl_version_info(CURLVERSION_NOW);
    methods = CURLAUTH_DIGEST;
    if (info && (info->features & CURL_VERSION_NTLM))
      methods |= CURLAUTH_NTLM;
#if defined(CURL_VERSION_SPNEGO) && defined(CURLAUTH_NEGOTIATE)
    if (info && (info->features & CURL_VERSION_SPNEGO))
      methods |= CURLAUTH_NEGOTIATE;
#endif
  }
  code = curl_easy_setopt(curl, CURLOPT_HTTPAUTH, methods);
  if (code == CURLE_OK)
    code = curl_easy_setopt(curl, CURLOPT_USERNAME,
                            ctx->auth_user ? ctx->auth_user : "");
  if (code == CURLE_OK)
    code = curl_easy_setopt(curl, CURLOPT_PASSWORD,
                            ctx->auth_password ? ctx->auth_password : "");
  return code;
}

/* Check control flags even when a throttled or stalled socket has no data. */
CURLcode curl_perform_interruptible(CURL *curl, const _Atomic bool *cancel,
                                    const _Atomic bool *pause) {
  if (!cancel && !pause)
    return curl_easy_perform(curl);
  CURLM *multi = curl_multi_init();
  if (!multi)
    return CURLE_OUT_OF_MEMORY;

  CURLcode result = CURLE_FAILED_INIT;
  if (curl_multi_add_handle(multi, curl) == CURLM_OK) {
    for (;;) {
      if ((cancel && atomic_load(cancel)) || (pause && atomic_load(pause))) {
        result = CURLE_ABORTED_BY_CALLBACK;
        break;
      }
      int running = 0;
      if (curl_multi_perform(multi, &running) != CURLM_OK)
        break;
      if (running == 0) {
        int remaining;
        CURLMsg *message = curl_multi_info_read(multi, &remaining);
        if (message && message->msg == CURLMSG_DONE)
          result = message->data.result;
        break;
      }
#if LIBCURL_VERSION_NUM >= 0x074200 /* curl_multi_poll, libcurl 7.66 */
      if (curl_multi_poll(multi, NULL, 0, 100, NULL) != CURLM_OK)
        break;
#else
      int ready = 0;
      if (curl_multi_wait(multi, NULL, 0, 100, &ready) != CURLM_OK)
        break;
      if (ready == 0)
        dm_thread_sleep_ms(10);
#endif
    }
    curl_multi_remove_handle(multi, curl);
  }
  curl_multi_cleanup(multi);
  return result;
}

typedef struct RejectedHeadHost {
  struct RejectedHeadHost *next;
  char *name;
} RejectedHeadHost;

struct CurlHeadCache {
  dm_mutex_t mutex;
  _Atomic unsigned refs;
  RejectedHeadHost *rejected;
};

CurlHeadCache *curl_head_cache_create(void) {
  CurlHeadCache *cache = calloc(1, sizeof(*cache));
  if (cache && dm_mutex_init(&cache->mutex) != 0) {
    free(cache);
    return NULL;
  }
  if (cache)
    atomic_init(&cache->refs, 1);
  return cache;
}

void curl_head_cache_retain(CurlHeadCache *cache) {
  if (cache)
    atomic_fetch_add(&cache->refs, 1);
}

void curl_head_cache_release(CurlHeadCache *cache) {
  if (!cache || atomic_fetch_sub(&cache->refs, 1) != 1)
    return;
  while (cache->rejected) {
    RejectedHeadHost *host = cache->rejected;
    cache->rejected = host->next;
    curl_free(host->name);
    free(host);
  }
  dm_mutex_destroy(&cache->mutex);
  free(cache);
}

static char *head_host(const char *url) {
  CURLU *parsed = curl_url();
  char *host = NULL;
  if (parsed && url && curl_url_set(parsed, CURLUPART_URL, url, 0) == CURLUE_OK)
    (void)curl_url_get(parsed, CURLUPART_HOST, &host, 0);
  curl_url_cleanup(parsed);
  return host;
}

static bool head_rejected(const CurlHeadCache *cache, const char *name) {
  for (const RejectedHeadHost *host = cache->rejected; host; host = host->next)
    if (strcasecmp(host->name, name) == 0)
      return true;
  return false;
}

/* Takes ownership of the hostname returned by the curl URL API. */
static void remember_head_rejection(CurlHeadCache *cache, char *name) {
  if (name && !head_rejected(cache, name)) {
    RejectedHeadHost *host = malloc(sizeof(*host));
    if (host) {
      *host = (RejectedHeadHost){.next = cache->rejected, .name = name};
      cache->rejected = host;
      return;
    }
  }
  curl_free(name);
}

typedef struct {
  CURL *curl;
  const CurlHeadCache *cache;
  bool skipped;
} HeadConnection;

static char *effective_head_host(CURL *curl) {
  char *effective = NULL;
  if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK)
    return NULL;
  return head_host(effective);
}

/* libcurl still owns redirection and authentication. Check each redirect
 * target before it receives a HEAD, while the cache mutex is held. */
static int check_head_host(void *userdata, char *peer, char *local,
                           int peer_port, int local_port) {
  (void)peer;
  (void)local;
  (void)peer_port;
  (void)local_port;
  HeadConnection *connection = userdata;
  char *host = effective_head_host(connection->curl);
  connection->skipped = host && head_rejected(connection->cache, host);
  curl_free(host);
  return connection->skipped ? CURL_PREREQFUNC_ABORT : CURL_PREREQFUNC_OK;
}

int curl_client_head(const char *url, const RequestContext *ctx, FileInfo *out) {
  return curl_client_head_interruptible(url, ctx, out, NULL, NULL);
}

int curl_client_head_interruptible(const char *url, const RequestContext *ctx,
                                   FileInfo *out, const _Atomic bool *cancel,
                                   const _Atomic bool *pause) {
  memset(out, 0, sizeof(*out));
  char log_url[2048];
  log_redact_url(url, log_url, sizeof(log_url));
  ProbeState state = {.info = out};

  CURL *curl = curl_easy_init();
  if (!curl) {
    LOG_ERROR("curl_easy_init failed for %s", log_url);
    return -1;
  }

  DownloadManagerConfig config;
  config_get(&config);
  bool strict = ctx && ctx->stream_origin;
  CURLcode proxy_result = strict ? CURLE_OK : curl_apply_proxy(curl, &config);
  if (proxy_result != CURLE_OK) {
    LOG_WARN("Could not configure proxy for probe: %s",
             curl_easy_strerror(proxy_result));
    curl_easy_cleanup(curl);
    return -1;
  }
  CURLcode auth_result = strict ? CURLE_OK : curl_apply_origin_auth(curl, ctx);
  if (auth_result != CURLE_OK) {
    LOG_WARN("Could not configure authentication for probe: %s",
             curl_easy_strerror(auth_result));
    curl_easy_cleanup(curl);
    return -1;
  }

  curl_easy_setopt(curl, CURLOPT_URL, url);
  if (ctx && ctx->probe_range) {
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  }
  curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
  /* Captured context belongs to the offered final URL, not redirect targets. */
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, ctx && ctx->sensitive ? 0L : 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_callback);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
  curl_easy_setopt(curl, CURLOPT_USERAGENT,
                   ctx && ctx->user_agent ? ctx->user_agent : config.user_agent);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, ctx && ctx->probe_range ? 10L : (long)config.transfer_timeout_sec);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                   (long)config.connect_timeout_sec);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);

  struct curl_slist *headers = NULL;
  if (ctx && !strict) {
    if (ctx->cookie && ctx->cookie[0])
      curl_easy_setopt(curl, CURLOPT_COOKIE, ctx->cookie);
    if (ctx->referrer && ctx->referrer[0])
      curl_easy_setopt(curl, CURLOPT_REFERER, ctx->referrer);
    headers = curl_client_build_headers(ctx->extra_headers);
    if (headers)
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  }

  if (strict && !curl_stream_configure(curl, ctx->stream_origin, url)) {
    curl_easy_cleanup(curl);
    return -1;
  }
  CurlHeadCache *cache = ctx ? ctx->head_cache : NULL;
  char *host = cache ? head_host(url) : NULL;
  CURLcode res = CURLE_OK;
  long http_status = 0;
  bool success = false;
  /* Serialize HEAD decisions within a download; range probes can run in parallel. */
  if (cache)
    dm_mutex_lock(&cache->mutex);
  if (!(ctx && ctx->probe_range) && (!host || !head_rejected(cache, host))) {
    HeadConnection connection = {.curl = curl, .cache = cache};
    if (cache && !strict) {
      curl_easy_setopt(curl, CURLOPT_PREREQDATA, &connection);
      curl_easy_setopt(curl, CURLOPT_PREREQFUNCTION, check_head_host);
    }
    res = curl_perform_interruptible(curl, cancel, pause);
    if (cache && !strict) {
      curl_easy_setopt(curl, CURLOPT_PREREQFUNCTION, NULL);
      curl_easy_setopt(curl, CURLOPT_PREREQDATA, NULL);
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    success = res == CURLE_OK && http_status >= 200 && http_status < 300;
    if (cache && res == CURLE_HTTP_RETURNED_ERROR && http_status >= 400) {
      char *rejected = effective_head_host(curl);
      if (!rejected) {
        rejected = host;
        host = NULL;
      }
      remember_head_rejection(cache, rejected);
    }
    if (connection.skipped)
      res = CURLE_OK; // Start the range probe from the original URL.
    else if (!success && res != CURLE_OK && res != CURLE_ABORTED_BY_CALLBACK)
      LOG_WARN("HEAD request failed for %s: %s", log_url, curl_easy_strerror(res));
    else if (!success && res == CURLE_OK)
      LOG_WARN("HEAD request returned HTTP %ld for %s", http_status, log_url);
  }
  if (cache)
    dm_mutex_unlock(&cache->mutex);
  curl_free(host);

  if (success) {
    curl_off_t content_length = -1;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,
                      &content_length);
    out->total_size = (content_length > 0) ? (uint64_t)content_length : 0;
  }

  if (!success && res != CURLE_ABORTED_BY_CALLBACK) {
    memset(out, 0, sizeof(*out));
    state.has_range_total = false;
    state.body_aborted = false;
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, probe_body_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    res = curl_perform_interruptible(curl, cancel, pause);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    success = (res == CURLE_OK ||
               (res == CURLE_WRITE_ERROR && state.body_aborted)) &&
              (http_status == 206 || http_status == 200);
    if (success && http_status == 206) {
      success = state.has_range_total && (!(ctx && ctx->probe_range) ||
          (state.range_headers == 1 && !state.non_identity));
      if (success) {
        out->total_size = state.range_total;
        out->supports_ranges = true;
      }
    } else if (success) {
      curl_off_t content_length = -1;
      curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,
                        &content_length);
      out->total_size = (content_length > 0) ? (uint64_t)content_length : 0;
      out->supports_ranges = false;
    }
    if (!success && res != CURLE_ABORTED_BY_CALLBACK)
      LOG_WARN("GET range probe failed for %s: HTTP %ld, %s", log_url,
               http_status, curl_easy_strerror(res));
  }

  if (success) {
    time_t modified = curl_getdate(out->last_modified, NULL);
    time_t date = curl_getdate(state.date, NULL);
    out->strong_last_modified = !state.etag_headers && modified >= 0 && date >= 0 &&
        difftime(date, modified) >= 60;
    char *type = NULL;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &type);
    out->html_response = type && strncasecmp(type, "text/html", 9) == 0;
    char *effective = NULL;
    if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK ||
        !effective || strlen(effective) >= sizeof(out->effective_url))
      success = false;
    else
      memcpy(out->effective_url, effective, strlen(effective) + 1);
  }
  if (headers)
    curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (!success)
    memset(out, 0, sizeof(*out));
  return success ? 0 : -1;
}

struct curl_slist *curl_client_build_headers(const char *extra_headers) {
  if (!extra_headers || extra_headers[0] == '\0')
    return NULL;

  struct curl_slist *list = NULL;
  char buf[4096];
  strncpy(buf, extra_headers, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';

  char *saveptr = NULL;
  char *line = strtok_r(buf, "\n", &saveptr);
  while (line) {
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r') // tolerate CRLF
      line[len - 1] = '\0';
    if (line[0] != '\0')
      list = curl_slist_append(list, line);
    line = strtok_r(NULL, "\n", &saveptr);
  }
  return list;
}
