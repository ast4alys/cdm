// SPDX-License-Identifier: MIT
#ifndef PLATFORM_CURL_STREAM_H
#define PLATFORM_CURL_STREAM_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <curl/curl.h>

/* One caller owns the budget across the root, descendants and samples. */
typedef struct CurlStreamBudget {
  const char *manifest_url;
  const _Atomic bool *cancel;
  int64_t deadline_ms;
  size_t bytes_left;
  unsigned requests_left;
} CurlStreamBudget;

CurlStreamBudget curl_stream_budget(const char *manifest_url,
                                    const _Atomic bool *cancel);
bool curl_stream_url_allowed(const char *manifest_url, const char *url);
/* Apply the same origin, credential and connection policy to a runner handle. */
bool curl_stream_configure(CURL *curl, const char *origin, const char *url);

/* A zero range_length requests a whole resource. On failure length is zero. */
bool curl_stream_get(CurlStreamBudget *budget, const char *url,
                     uint64_t range_start, uint64_t range_length,
                     unsigned char *buffer, size_t capacity, size_t *length);

#endif
