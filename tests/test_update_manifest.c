#include "../src/update/manifest.h"
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char k_valid[] =
    "{"
    "\"schema\":1,"
    "\"channel\":\"stable\","
    "\"version\":\"0.4.0\","
    "\"tag\":\"v0.4.0\","
    "\"released_at\":\"2026-12-03T12:00:00Z\","
    "\"min_supported\":\"0.2.0\","
    "\"rollout\":100,"
    "\"kill_switch\":false,"
    "\"notes_url\":\"https://example.test/releases/v0.4.0\","
    "\"assets\":[{"
    "\"os\":\"linux\",\"arch\":\"x86_64\",\"format\":\"appimage\","
    "\"url\":\"https://example.test/cdm-0.4.0-linux-x86_64.AppImage\","
    "\"size\":12345678,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\""
    "}]"
    "}";

static bool parse(const char *text, CdmUpdateManifest *manifest) {
  char error[256] = {0};
  return cdm_update_manifest_parse(text, strlen(text), manifest, error,
                                   sizeof(error));
}

Test(update_manifest, parses_valid_manifest) {
  CdmUpdateManifest manifest;
  cr_assert(parse(k_valid, &manifest));
  cr_assert_eq(manifest.schema, 1);
  cr_assert_str_eq(manifest.channel, "stable");
  cr_assert_str_eq(manifest.version, "0.4.0");
  cr_assert_str_eq(manifest.tag, "v0.4.0");
  cr_assert_str_eq(manifest.min_supported, "0.2.0");
  cr_assert_eq(manifest.rollout, 100);
  cr_assert_not(manifest.kill_switch);
  cr_assert_eq(manifest.asset_count, 1);
  cr_assert_str_eq(manifest.assets[0].os, "linux");
  cr_assert_str_eq(manifest.assets[0].arch, "x86_64");
  cr_assert_str_eq(manifest.assets[0].format, "appimage");
  cr_assert_eq(manifest.assets[0].size, 12345678ULL);

  const CdmUpdateAsset *asset =
      cdm_update_manifest_find_asset(&manifest, "linux", "x86_64");
  cr_assert_not_null(asset);
  cr_assert_str_eq(asset->format, "appimage");
  cr_assert_null(cdm_update_manifest_find_asset(&manifest, "windows",
                                                "x86_64"));
}

static const char k_multi_platform[] =
    "{"
    "\"schema\":1,"
    "\"channel\":\"stable\","
    "\"version\":\"0.4.0\","
    "\"tag\":\"v0.4.0\","
    "\"released_at\":\"2026-12-03T12:00:00Z\","
    "\"min_supported\":\"0.2.0\","
    "\"rollout\":100,"
    "\"kill_switch\":false,"
    "\"notes_url\":\"https://example.test/releases/v0.4.0\","
    "\"assets\":["
    "{\"os\":\"linux\",\"arch\":\"x86_64\",\"format\":\"deb\","
    "\"url\":\"https://example.test/cdm.deb\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"linux\",\"arch\":\"x86_64\",\"format\":\"appimage\","
    "\"url\":\"https://example.test/cdm.AppImage\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"linux\",\"arch\":\"x86_64\",\"format\":\"tarball\","
    "\"url\":\"https://example.test/cdm.tar.gz\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"windows\",\"arch\":\"x86_64\",\"format\":\"msi\","
    "\"url\":\"https://example.test/cdm.msi\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"windows\",\"arch\":\"x86_64\",\"format\":\"zip\","
    "\"url\":\"https://example.test/cdm.zip\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"windows\",\"arch\":\"x86_64\",\"format\":\"setup\","
    "\"url\":\"https://example.test/cdm-0.4.0-windows-x86_64-setup.exe\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"macos\",\"arch\":\"universal\",\"format\":\"dmg\","
    "\"url\":\"https://example.test/cdm.dmg\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"},"
    "{\"os\":\"macos\",\"arch\":\"universal\",\"format\":\"zip\","
    "\"url\":\"https://example.test/cdm-macos.zip\",\"size\":10,"
    "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}"
    "]"
    "}";

Test(update_manifest, selects_asset_by_format_and_universal_arch) {
  CdmUpdateManifest manifest;
  cr_assert(parse(k_multi_platform, &manifest));

  static const char *const linux_formats[] = {"appimage", "tarball", NULL};
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "linux", "x86_64", linux_formats)->format,
                   "appimage");

  static const char *const windows_formats[] = {"zip", "msi", NULL};
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "windows", "x86_64", windows_formats)->format,
                   "zip");
  static const char *const managed_windows_formats[] = {"setup", NULL};
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "windows", "x86_64", managed_windows_formats)->format,
                   "setup");
  cr_assert_null(cdm_update_manifest_select_asset(
      &manifest, "windows", "aarch64", managed_windows_formats));

  /* No native macOS build in the feed: use the universal asset. */
  static const char *const macos_formats[] = {"zip", "dmg", NULL};
  const CdmUpdateAsset *mac =
      cdm_update_manifest_select_asset(&manifest, "macos", "aarch64",
                                       macos_formats);
  cr_assert_not_null(mac);
  cr_assert_str_eq(mac->arch, "universal");
  cr_assert_str_eq(mac->format, "zip");

  static const char *const dmg_only[] = {"dmg", NULL};
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "macos", "aarch64", dmg_only)->format,
                   "dmg");

  /* A format the updater cannot apply is not silently selected. */
  cr_assert_null(cdm_update_manifest_select_asset(
      &manifest, "windows", "x86_64", linux_formats));

  /* NULL or empty preference lists accept the first matching asset. */
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "linux", "x86_64", NULL)->format,
                   "deb");
  static const char *const any[] = {NULL};
  cr_assert_str_eq(cdm_update_manifest_select_asset(
                       &manifest, "windows", "x86_64", any)->format,
                   "msi");
}

Test(update_manifest, rejects_unknown_schema) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *schema = strstr(text, "\"schema\":1");
  cr_assert_not_null(schema);
  schema[9] = '2';
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_missing_required_field) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *tag = strstr(text, "\"tag\":\"v0.4.0\",");
  cr_assert_not_null(tag);
  memmove(tag, tag + strlen("\"tag\":\"v0.4.0\","),
          strlen(tag + strlen("\"tag\":\"v0.4.0\",")) + 1);
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_unknown_top_level_field) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *end = strrchr(text, '}');
  cr_assert_not_null(end);
  cr_assert(strlen(text) + 32 < sizeof(text));
  memmove(end + strlen(",\"future\":true"), end, strlen(end) + 1);
  memcpy(end, ",\"future\":true", strlen(",\"future\":true"));
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_unknown_asset_field) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *end = strstr(text, "}]}");
  cr_assert_not_null(end);
  memmove(end + strlen(",\"future\":1"), end, strlen(end) + 1);
  memcpy(end, ",\"future\":1", strlen(",\"future\":1"));
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_invalid_sha256) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *hash = strstr(text, "0123456789abcdef");
  cr_assert_not_null(hash);
  hash[0] = 'g';
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_insecure_urls) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *url = strstr(text, "https://example.test/cdm");
  cr_assert_not_null(url);
  url[4] = 'p'; /* http */
  CdmUpdateManifest manifest;
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, parses_kill_switch_and_rejects_non_boolean) {
  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *flag = strstr(text, "\"kill_switch\":false");
  cr_assert_not_null(flag);
  memmove(flag + 18, flag + 19, strlen(flag + 19) + 1);
  memcpy(flag, "\"kill_switch\":true", 18);
  CdmUpdateManifest manifest;
  cr_assert(parse(text, &manifest));
  cr_assert(manifest.kill_switch);

  snprintf(text, sizeof(text), "%s", k_valid);
  flag = strstr(text, "\"kill_switch\":false");
  cr_assert_not_null(flag);
  const char replacement[] = "\"kill_switch\":0    ";
  cr_assert_eq(strlen(replacement), strlen("\"kill_switch\":false"));
  memcpy(flag, replacement, strlen(replacement));
  cr_assert_not(parse(text, &manifest));
}

Test(update_manifest, rejects_oversized_body) {
  size_t length = CDM_UPDATE_MANIFEST_MAX_BYTES + 1;
  char *text = malloc(length + 1);
  cr_assert_not_null(text);
  memset(text, ' ', length);
  text[length] = '\0';
  CdmUpdateManifest manifest;
  char error[128] = {0};
  cr_assert_not(cdm_update_manifest_parse(text, length, &manifest, error,
                                          sizeof(error)));
  cr_assert(strstr(error, "larger") != NULL, "%s", error);
  free(text);
}

Test(update_manifest, rejects_non_object_and_rollout_bounds) {
  CdmUpdateManifest manifest;
  cr_assert_not(parse("[]", &manifest));

  char text[8192];
  snprintf(text, sizeof(text), "%s", k_valid);
  char *rollout = strstr(text, "\"rollout\":100");
  cr_assert_not_null(rollout);
  memcpy(rollout, "\"rollout\":101", strlen("\"rollout\":101"));
  cr_assert_not(parse(text, &manifest));
}
