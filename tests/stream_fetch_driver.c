// SPDX-License-Identifier: MIT
#include "../src/platform/curl_stream.h"
#include "../src/platform/thread.h"
#include "../src/engine/hls.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct curl_slist *resolve;
static int allowed_port;

bool stream_fixture_configure(CURL *curl) {
  return curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve) == CURLE_OK &&
         curl_easy_setopt(curl, CURLOPT_CAINFO, getenv("CDM_TEST_STREAM_CA")) ==
             CURLE_OK;
}

bool stream_fixture_peer(const char *ip, int port) {
  return port == allowed_port && strcmp(ip, "127.0.0.1") == 0;
}

int main(int argc, char **argv) {
  if (argc < 5 || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    return 2;
  allowed_port = atoi(argv[1]);
  char entry[128];
  snprintf(entry, sizeof(entry), "stream.test:%d:127.0.0.1", allowed_port);
  resolve = curl_slist_append(NULL, entry);
  if (!resolve)
    return 2;
  snprintf(entry, sizeof(entry), "other.test:%d:127.0.0.1", allowed_port);
  struct curl_slist *entries = curl_slist_append(resolve, entry);
  if (!entries)
    return 2;
  resolve = entries;
  _Atomic bool cancel = false;
  CurlStreamBudget budget = curl_stream_budget(argv[2], &cancel);
  budget.deadline_ms = dm_monotonic_ms() + strtol(argv[3], NULL, 10);
  budget.bytes_left = (size_t)strtoul(argv[4], NULL, 10);
  for (int i = 5; i < argc; i++) {
    char *url = argv[i];
    uint64_t start = 0, count = 0;
    bool manifest = strncmp(url, "manifest:", 9) == 0;
    if (manifest) {
      url += 9;
    } else if (strncmp(url, "range:", 6) == 0) {
      start = 2;
      count = 4;
      url += 6;
    } else if (strncmp(url, "cancel:", 7) == 0) {
      atomic_store(&cancel, true);
      url += 7;
    } else if (strncmp(url, "rebound:", 8) == 0) {
      snprintf(entry, sizeof(entry), "stream.test:%d:127.0.0.2", allowed_port);
      curl_slist_free_all(resolve);
      resolve = curl_slist_append(NULL, entry);
      if (!resolve)
        return 2;
      url += 8;
    }
    size_t capacity = manifest ? 2 * 1024 * 1024 : 4096;
    unsigned char *buffer = malloc(capacity);
    if (!buffer)
      return 2;
    size_t length = 0;
    bool ok = manifest
                  ? hls_fetch_stream_manifest(&budget, url, buffer, capacity, &length)
                  : curl_stream_get(&budget, url, start, count, buffer, capacity, &length);
    printf("%d %zu", ok, length);
    if (ok && length == 4)
      printf(" %.*s", (int)length, (const char *)buffer);
    putchar('\n');
    free(buffer);
  }
  curl_slist_free_all(resolve);
  curl_global_cleanup();
  return 0;
}
