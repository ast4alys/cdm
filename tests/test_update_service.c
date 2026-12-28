#include "../src/update/service.h"
#include <criterion/criterion.h>
#include <string.h>

TestSuite(update_service);

Test(update_service, decision_keys_are_stable_lowercase) {
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_UPDATE), "update");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_UP_TO_DATE),
                   "up_to_date");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_DISABLED), "disabled");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_INTERVAL_PENDING),
                   "interval_pending");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_CHANNEL_MISMATCH),
                   "channel_mismatch");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_ROLLOUT_PENDING),
                   "rollout_pending");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_PINNED), "pinned");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_SKIPPED), "skipped");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_UNSUPPORTED),
                   "unsupported");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_KILLED), "killed");
  cr_assert_str_eq(cdm_update_decision_key(CDM_UPDATE_INVALID), "invalid");
}

Test(update_service, json_exposes_status_without_wire_structs) {
  CdmUpdateResult result;
  cdm_update_result_init(&result);
  result.ok = true;
  result.checked = true;
  result.available = true;
  result.notify = true;
  result.managed = true;
  result.kill_switch = true;
  result.install_source = CDM_INSTALL_SOURCE_DEB;
  result.decision = CDM_UPDATE_UPDATE;
  result.last_check = 1234567;
  result.latest_rollout = 25;
  strcpy(result.current_version, "0.3.1-rc1");
  strcpy(result.latest_version, "0.4.0");
  strcpy(result.channel, "stable");
  strcpy(result.mode, "notify");
  strcpy(result.notes_url, "https://example.test/v0.4.0");
  strcpy(result.asset_url, "https://example.test/cdm.deb");
  strcpy(result.message, "a newer release is available");

  char *json = cdm_update_result_json(&result);
  cr_assert_not_null(json);
  cr_assert(strstr(json, "\"ok\":true"));
  cr_assert(strstr(json, "\"available\":true"));
  cr_assert(strstr(json, "\"managed\":true"));
  cr_assert(strstr(json, "\"kill_switch\":true"));
  cr_assert(strstr(json, "\"install_source\":\"deb\""));
  cr_assert(strstr(json, "\"current_version\":\"0.3.1-rc1\""));
  cr_assert(strstr(json, "\"latest_version\":\"0.4.0\""));
  cr_assert(strstr(json, "\"decision\":\"update\""));
  cr_assert(strstr(json, "\"notes_url\":\"https://example.test/v0.4.0\""));
  cr_assert(strstr(json, "\"asset_url\":\"https://example.test/cdm.deb\""));
  cr_assert(strstr(json, "\"last_check\":1234567"));
  cr_assert(strstr(json, "\"rollout\":25"));
  cr_assert(strstr(json, "\"can_apply\":false"));
  cdm_update_result_json_free(json);
}

Test(update_service, platform_formats_prefer_self_update_assets) {
  const char *const *linux_formats = cdm_update_platform_formats("linux");
  cr_assert_str_eq(linux_formats[0], "appimage");
  cr_assert_str_eq(linux_formats[1], "tarball");
  cr_assert_not_null(linux_formats[2]);

  const char *const *macos_formats = cdm_update_platform_formats("macos");
  cr_assert_str_eq(macos_formats[0], "zip");
  cr_assert_str_eq(macos_formats[1], "dmg");

  const char *const *windows_formats = cdm_update_platform_formats("windows");
  cr_assert_str_eq(windows_formats[0], "setup");
  cr_assert_null(windows_formats[1]);

  const char *const *unknown_formats = cdm_update_platform_formats("freebsd");
  cr_assert_null(unknown_formats[0]);
  cr_assert_null(cdm_update_platform_formats(NULL)[0]);
}

Test(update_service, platform_and_arch_names_are_manifest_keys) {
  cr_assert_str_eq(cdm_update_platform_name(), "linux");
  const char *arch = cdm_update_arch_name();
  cr_assert(arch[0] != '\0');
  cr_assert(strcmp(arch, "unknown") == 0 || strcmp(arch, "x86_64") == 0 ||
            strcmp(arch, "aarch64") == 0 || strcmp(arch, "x86") == 0);
}
