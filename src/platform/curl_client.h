// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_CURL_CLIENT_H
#define PLATFORM_CURL_CLIENT_H

#include "../utils/config.h"
#include <curl/curl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Types. */

typedef struct CurlHeadCache CurlHeadCache;

typedef struct {
  const char *cookie;
  const char *referrer;
  const char *extra_headers; // "Key: Value\nKey: Value" lines
  const char *if_range; // Stored strong ETag or Last-Modified for resume GETs.
  const char *auth_user;
  const char *auth_password;
  bool negotiated_auth;
  const char *user_agent;
  bool trusted_sha256;
  bool primary_only; // clean retry after a mirror digest mismatch
  bool sensitive; // redact request URL in diagnostics
  bool probe_range; // Verify actual range behavior with a one-byte GET.
  bool compact_range; // Write a single strict remote range starting at local offset zero.
  uint64_t required_range_total; // Require an exact Content-Range if nonzero.
  CurlHeadCache *head_cache; // Optional download-owned HEAD rejection cache.
  const char *stream_origin; // Apply the strict anonymous stream policy.
} RequestContext;

typedef struct {
  uint64_t total_size; // 0 = unknown
  bool supports_ranges;
  bool html_response;
  bool strong_last_modified; // established by the streaming HTTP probe
  char content_type[128];
  char content_disposition[4096]; // Room for a percent-encoded UTF-8 name and fallback.
  char etag[256]; // Raw ETag value, including quotes or W/ prefix.
  char last_modified[128]; // Raw Last-Modified date.
  char effective_url[2048]; // Final probe URL, copied before curl cleanup.
} FileInfo;

/* Functions. */

CurlHeadCache *curl_head_cache_create(void);
void curl_head_cache_retain(CurlHeadCache *cache);
void curl_head_cache_release(CurlHeadCache *cache);

/* Capture safe validators from a complete HTTP header line. */
void curl_client_read_validators(FileInfo *info, const char *data, size_t length);

/**
 * Probe file metadata with HEAD, falling back to a one-byte range GET.
 *
 * Follows redirects up to 10 levels.  On success, fills `out` with the
 * total size (or 0 if not reported), range support, filename suggestion, and
 * raw ETag/Last-Modified validators from the final response.
 *
 * @param url   Target URL.
 * @param ctx   Optional request context (cookies, referrer, extra headers).
 * @param out   Result structure.
 * @return 0 on success, -1 on failure.
 */
int curl_client_head(const char *url, const RequestContext *ctx, FileInfo *out);
int curl_client_head_interruptible(const char *url, const RequestContext *ctx,
                                   FileInfo *out, const _Atomic bool *cancel,
                                   const _Atomic bool *pause);

/* Check control flags while waiting for a transfer socket to become ready. */
CURLcode curl_perform_interruptible(CURL *curl, const _Atomic bool *cancel,
                                    const _Atomic bool *pause);

/**
 * Build a curl_slist from a "Key: Value\nKey2: Value2" string.
 *
 * The caller must free the returned list with curl_slist_free_all().
 *
 * @param extra_headers  Newline-separated header lines (may be NULL/empty).
 * @return Heap-allocated header list, or NULL.
 */
struct curl_slist *curl_client_build_headers(const char *extra_headers);

/* Apply a config snapshot to a new curl handle before performing a request. */
CURLcode curl_apply_proxy(CURL *curl, const DownloadManagerConfig *config);
CURLcode curl_apply_origin_auth(CURL *curl, const RequestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_CURL_CLIENT_H */
