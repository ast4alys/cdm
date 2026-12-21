// SPDX-License-Identifier: MIT
/* Inject transport failures after a real response has exercised the file writer. */
#include "../src/engine/worker_pool.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
static __declspec(thread) long version, fresh;
#else
static _Thread_local long version, fresh;
#endif

static void record_option(CURLoption option, ...) {
  va_list args;
  va_start(args, option);
  if (option == CURLOPT_HTTP_VERSION)
    version = va_arg(args, long);
  if (option == CURLOPT_FRESH_CONNECT)
    fresh = va_arg(args, long);
  va_end(args);
}

static CURLcode perform_with_failure(CURL *curl, const _Atomic bool *cancel,
                                     const _Atomic bool *pause) {
  static _Atomic int attempts;
  CURLcode result = curl_perform_interruptible(curl, cancel, pause);
  char *url = NULL;
  const char *failure = getenv("CDM_TEST_SEGMENT_FAILURE");
  if (failure && result == CURLE_OK &&
      curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK &&
      url && strstr(url, "/retry-transport.m4s")) {
    int attempt = atomic_fetch_add(&attempts, 1);
    fprintf(stderr, "fixture attempt %d version %d fresh %ld\n", attempt,
            version == CURL_HTTP_VERSION_1_1, fresh);
    if (strcmp(failure, "http2") == 0 && attempt == 0)
      return CURLE_HTTP2;
    if (strcmp(failure, "timeout") == 0 && attempt < 2)
      return CURLE_OPERATION_TIMEDOUT;
  }
  return result;
}

#undef curl_easy_setopt
#define curl_easy_setopt(curl, option, value) \
  (record_option(option, value), (curl_easy_setopt)(curl, option, value))
#define curl_perform_interruptible perform_with_failure
#include "../src/engine/worker_pool.c"
