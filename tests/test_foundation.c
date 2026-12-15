// SPDX-License-Identifier: MIT
#include "segmenter.h"
#include "cJSON.h"
#include "tomlc17.h"
#include <curl/curl.h>
#include <libxml/parser.h>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  const uint64_t total = (UINT64_C(1) << 33) + 1;
  Range ranges[MAX_WORKERS];
  _Atomic uint64_t covered = 0;
  int count = segmenter_plan(total, 3, ranges);
  if (count != 3)
    return 1;
  for (int i = 0; i < count; ++i) {
    if (ranges[i].start != atomic_load(&covered) || ranges[i].end < ranges[i].start)
      return 1;
    atomic_fetch_add(&covered, ranges[i].end - ranges[i].start + 1);
  }
  if (atomic_load(&covered) != total)
    return 1;

  cJSON *json = cJSON_Parse("true");
  int json_ok = cJSON_IsTrue(json);
  cJSON_Delete(json);
  const char config[] = "workers = 3";
  toml_result_t parsed = toml_parse(config, (int)strlen(config));
  if (!parsed.ok)
    return 1;
  toml_datum_t workers = toml_seek(parsed.toptab, "workers");
  int config_ok = workers.type == TOML_INT64 && workers.u.int64 == 3;
  toml_free(parsed);
  if (!json_ok || !config_ok)
    return 1;

  const curl_version_info_data *curl = curl_version_info(CURLVERSION_NOW);
  if (!(curl->features & CURL_VERSION_SSL) || !curl->ssl_version ||
      sqlite3_libversion_number() < 3024000 || !EVP_sha256() ||
      !xmlHasFeature(XML_WITH_TREE))
    return 1;
#ifdef _WIN32
  if (!strstr(curl->ssl_version, "Schannel")) {
    fprintf(stderr, "Expected Schannel for Windows system trust, found %s\n",
            curl->ssl_version);
    return 1;
  }
#endif
  printf("curl %s (%s), SQLite %s, libxml2 %s, %s\n",
         curl->version, curl->ssl_version, sqlite3_libversion(),
         xmlParserVersion, OpenSSL_version(OPENSSL_VERSION));
  return 0;
}
