// SPDX-License-Identifier: MIT

#include "update_cli_windows.h"

#include "cdm_version.h"
#include "install_source.h"
#include "ipc_socket.h"
#include "../update/checker.h"
#include "../update/manifest.h"
#include "../update/policy.h"
#include "../update/signature.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *manual_upgrade(void) {
  return cdm_install_source_update_command(CDM_INSTALL_SOURCE_MSI);
}

static uint32_t rollout_salt(void) {
  /* The per-user pipe name contains the SID. Resolving it does not start
   * or connect to the daemon, and gives manual checks a stable bucket. */
  char endpoint[256];
  ipc_socket_path(endpoint, sizeof(endpoint));
  uint32_t salt = UINT32_C(2166136261);
  for (const unsigned char *p = (const unsigned char *)endpoint; *p; ++p)
    salt = (salt ^ *p) * UINT32_C(16777619);
  return salt;
}

static bool fetch_manifest(const DownloadManagerConfig *config, CdmUpdateManifest *manifest,
                           char *error, size_t error_size) {
  char url[CDM_UPDATE_URL_MAX];
  if (config->update_base_url[0])
    snprintf(url, sizeof(url), "%s", config->update_base_url);
  else
    cdm_update_default_url(config->update_channel, url, sizeof(url));

  char signature_url[CDM_UPDATE_URL_MAX];
  size_t path_length = strcspn(url, "?#");
  if (snprintf(signature_url, sizeof(signature_url), "%.*s.sig%s",
               (int)path_length, url, url + path_length) >= (int)sizeof(signature_url)) {
    snprintf(error, error_size, "the feed signature URL is too long");
    return false;
  }
  char *body = malloc(CDM_UPDATE_MANIFEST_MAX_BYTES + 1);
  if (!body) {
    snprintf(error, error_size, "out of memory");
    return false;
  }
  char signature[CDM_UPDATE_SIGNATURE_MAX + 1];
  size_t body_size = 0, signature_size = 0;
  const char *agent = "cdm/" CDM_VERSION " (Windows update)";
  bool ok = cdm_update_fetch(url, NULL, agent, config, body,
                             CDM_UPDATE_MANIFEST_MAX_BYTES + 1, &body_size,
                             NULL, 0, error, error_size) == CDM_UPDATE_FETCH_OK;
  if (ok && cdm_update_fetch(signature_url, NULL, agent, config, signature, sizeof(signature),
                             &signature_size, NULL, 0, error, error_size) != CDM_UPDATE_FETCH_OK) {
    snprintf(error, error_size, "could not fetch the feed signature");
    ok = false;
  }
  if (ok && memchr(signature, '\0', signature_size)) {
    snprintf(error, error_size, "the feed signature contains invalid bytes");
    ok = false;
  }
  ok = ok && cdm_update_verify_feed(body, body_size, signature, error, error_size) &&
       cdm_update_manifest_parse(body, body_size, manifest, error, error_size);
  free(body);
  return ok;
}

static int check_for_update(void) {
  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  if (!cdm_update_mode_online(config.update_mode)) {
    puts("Update checks are disabled in cdm settings.");
    return 0;
  }
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    fputs("Update check failed. Could not initialize the network client.\n", stderr);
    return 1;
  }

  char error[256] = {0};
  CdmUpdateManifest *manifest = malloc(sizeof(*manifest));
  bool ok = manifest && fetch_manifest(&config, manifest, error, sizeof(error));
  curl_global_cleanup();
  if (!ok) {
    fprintf(stderr, "Update check failed. %s. Try again when the signed feed is reachable.\n",
            error[0] ? error : "Could not read the release feed");
    free(manifest);
    return 1;
  }
  CdmUpdatePolicy policy = {
      .mode = config.update_mode,
      .channel = config.update_channel,
      .manifest_channel = manifest->channel,
      .pinned_version = config.update_pinned_version,
      .current_version = CDM_VERSION,
      .latest_version = manifest->version,
      .min_supported = manifest->min_supported,
      .rollout = manifest->rollout,
      .kill_switch = manifest->kill_switch,
      .install_salt = rollout_salt(),
  };
  CdmUpdateDecision decision = cdm_update_decide(&policy);
  if (decision == CDM_UPDATE_UPDATE) {
#if defined(_M_X64) || defined(__x86_64__)
    const char *const formats[] = {"setup", NULL};
    const CdmUpdateAsset *asset =
        cdm_update_manifest_select_asset(manifest, "windows", "x86_64", formats);
    if (asset) {
      printf("A newer release %s is available. Download and run its Windows x64 setup.exe from %s\n",
             manifest->version, manifest->notes_url);
    } else {
      printf("Release %s has no Windows x64 setup EXE.\n", manifest->version);
    }
#else
    puts("The Windows setup EXE is available for x64 builds.");
#endif
  } else {
    puts(cdm_update_decision_message(decision));
  }
  free(manifest);
  return 0;
}

int cdm_windows_update_command(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "status") == 0) {
    printf("install source: %s\ninstalled version: %s\nmanual update: %s\n",
           cdm_install_source_name(cdm_install_source_detect()), CDM_VERSION, manual_upgrade());
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "apply") == 0) {
    fprintf(stderr, "To update cdm, %s.\n", manual_upgrade());
    return 1;
  }
  if (argc >= 2 && strcmp(argv[1], "check") == 0 &&
      (argc == 2 || (argc == 3 && strcmp(argv[2], "--force") == 0)))
    return check_for_update();
  fputs("Usage: cdm update status|check [--force]|apply\n", stderr);
  return 2;
}
