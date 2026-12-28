#include "../src/platform/install_source.h"
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char root[128];
static char marker[256];

static void clear_environment(void) {
  unsetenv("APPIMAGE");
  unsetenv("SNAP");
  unsetenv("SNAP_NAME");
  unsetenv("FLATPAK_ID");
  unsetenv("CDM_INSTALL_SOURCE_FILE");
}

static void setup(void) {
  snprintf(root, sizeof(root), "/tmp/cdm-install-source-XXXXXX");
  cr_assert_not_null(mkdtemp(root));
  snprintf(marker, sizeof(marker), "%s/install-source", root);
  clear_environment();
}

static void teardown(void) {
  unlink(marker);
  rmdir(root);
  clear_environment();
}

TestSuite(install_source, .init = setup, .fini = teardown);

static void write_marker(const char *value) {
  FILE *file = fopen(marker, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs(value, file), 0);
  cr_assert_eq(fclose(file), 0);
}

Test(install_source, marker_detects_package_managers) {
  static const struct {
    const char *marker;
    CdmInstallSource source;
  } cases[] = {
      {"deb\n", CDM_INSTALL_SOURCE_DEB},
      {"rpm\n", CDM_INSTALL_SOURCE_RPM},
      {"pacman\n", CDM_INSTALL_SOURCE_PACMAN},
      {"aur\n", CDM_INSTALL_SOURCE_AUR},
      {"msi\n", CDM_INSTALL_SOURCE_MSI},
      {"winget\n", CDM_INSTALL_SOURCE_WINGET},
      {"pkg\n", CDM_INSTALL_SOURCE_PKG},
      {"brew\n", CDM_INSTALL_SOURCE_BREW},
      {"app-bundle\n", CDM_INSTALL_SOURCE_APP_BUNDLE},
      {"source", CDM_INSTALL_SOURCE_SOURCE},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    write_marker(cases[i].marker);
    cr_assert_eq(cdm_install_source_detect_from(marker, NULL),
                 cases[i].source);
    cr_assert(cdm_install_source_is_managed(cases[i].source) ||
              cases[i].source == CDM_INSTALL_SOURCE_SOURCE ||
              cases[i].source == CDM_INSTALL_SOURCE_APP_BUNDLE);
  }
}

Test(install_source, environment_detects_sandbox_and_appimage) {
  cr_assert_eq(setenv("APPIMAGE", "/tmp/cdm.AppImage", 1), 0);
  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", NULL),
               CDM_INSTALL_SOURCE_APPIMAGE);
  unsetenv("APPIMAGE");

  cr_assert_eq(setenv("SNAP_NAME", "cdm", 1), 0);
  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", NULL),
               CDM_INSTALL_SOURCE_SNAP);
  unsetenv("SNAP_NAME");

  cr_assert_eq(setenv("FLATPAK_ID", "io.github.cdm", 1), 0);
  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", NULL),
               CDM_INSTALL_SOURCE_FLATPAK);
}

Test(install_source, bundle_marker_in_version_tree) {
  char version_dir[1200];
  char versions_dir[1024];
  char bin[1400];
  char share[1400];
  char exe[1500];
  char marker_path[1500];
  snprintf(versions_dir, sizeof(versions_dir), "%s/versions", root);
  snprintf(version_dir, sizeof(version_dir), "%s/1.0.0", versions_dir);
  snprintf(bin, sizeof(bin), "%s/bin", version_dir);
  snprintf(share, sizeof(share), "%s/share/cdm", version_dir);
  cr_assert_eq(mkdir(versions_dir, 0700), 0);
  cr_assert_eq(mkdir(version_dir, 0700), 0);
  cr_assert_eq(mkdir(bin, 0700), 0);
  char share_root[1400];
  snprintf(share_root, sizeof(share_root), "%s/share", version_dir);
  cr_assert_eq(mkdir(share_root, 0700), 0);
  cr_assert_eq(mkdir(share, 0700), 0);
  snprintf(exe, sizeof(exe), "%s/cdm", bin);
  snprintf(marker_path, sizeof(marker_path), "%s/install-source", share);
  FILE *file = fopen(marker_path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("portable\n", file), 0);
  cr_assert_eq(fclose(file), 0);

  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", exe),
               CDM_INSTALL_SOURCE_PORTABLE);
  cr_assert_not(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_PORTABLE));

  unlink(marker_path);
  rmdir(share);
  rmdir(share_root);
  rmdir(bin);
  rmdir(version_dir);
  rmdir(versions_dir);
  rmdir(root);
}

Test(install_source, portable_marker_beside_executable) {
  char bin[192];
  snprintf(bin, sizeof(bin), "%s/bin", root);
  cr_assert_eq(mkdir(bin, 0700), 0);
  char exe[224];
  snprintf(exe, sizeof(exe), "%s/cdm", bin);
  char portable[224];
  snprintf(portable, sizeof(portable), "%s/cdm.portable", bin);
  FILE *file = fopen(portable, "w");
  cr_assert_not_null(file);
  cr_assert_eq(fclose(file), 0);

  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", exe),
               CDM_INSTALL_SOURCE_PORTABLE);
  unlink(portable);
  rmdir(bin);
}

Test(install_source, marker_override_can_report_snap) {
  write_marker("snap\n");
  cr_assert_eq(setenv("CDM_INSTALL_SOURCE_FILE", marker, 1), 0);
  cr_assert_eq(cdm_install_source_detect(), CDM_INSTALL_SOURCE_SNAP);
  cr_assert(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_SNAP));
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_SNAP),
                   "sudo snap refresh cdm");
}

Test(install_source, names_and_commands_are_stable) {
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_DEB), "deb");
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_DEB),
                   "sudo apt update && sudo apt upgrade cdm");
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_RPM),
                   "sudo dnf upgrade cdm");
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_PACMAN),
                   "sudo pacman -Syu cdm");
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_AUR),
                   "yay -Syu cdm-bin");
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_MSI), "msi");
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_WINGET),
                   "winget");
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_PKG), "pkg");
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_BREW), "brew");
  cr_assert_str_eq(cdm_install_source_name(CDM_INSTALL_SOURCE_APP_BUNDLE),
                   "app-bundle");
  cr_assert_str_eq(
      cdm_install_source_update_command(CDM_INSTALL_SOURCE_WINGET),
      "winget upgrade --id OpuHossain.cdm");
  cr_assert_str_eq(cdm_install_source_update_command(CDM_INSTALL_SOURCE_BREW),
                   "brew upgrade --cask cdm");
  cr_assert(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_MSI));
  cr_assert(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_WINGET));
  cr_assert(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_PKG));
  cr_assert(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_BREW));
  cr_assert_not(
      cdm_install_source_is_managed(CDM_INSTALL_SOURCE_APP_BUNDLE));
  cr_assert_not(cdm_install_source_is_managed(CDM_INSTALL_SOURCE_PORTABLE));
}

Test(install_source, reads_macos_bundle_resources_marker) {
  char app[256];
  char contents[320];
  char resources[384];
  char resources_share[448];
  char share_cdm[512];
  char macos[448];
  char exe[512];
  char marker_path[640];
  snprintf(app, sizeof(app), "%s/cdm.app", root);
  snprintf(contents, sizeof(contents), "%s/Contents", app);
  snprintf(resources, sizeof(resources), "%s/Resources", contents);
  snprintf(resources_share, sizeof(resources_share), "%s/share", resources);
  snprintf(share_cdm, sizeof(share_cdm), "%s/cdm", resources_share);
  snprintf(macos, sizeof(macos), "%s/MacOS", contents);
  snprintf(exe, sizeof(exe), "%s/cdm", macos);
  snprintf(marker_path, sizeof(marker_path), "%s/install-source", share_cdm);
  cr_assert_eq(mkdir(app, 0700), 0);
  cr_assert_eq(mkdir(contents, 0700), 0);
  cr_assert_eq(mkdir(resources, 0700), 0);
  cr_assert_eq(mkdir(resources_share, 0700), 0);
  cr_assert_eq(mkdir(share_cdm, 0700), 0);
  cr_assert_eq(mkdir(macos, 0700), 0);
  FILE *file = fopen(marker_path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("portable\n", file), 0);
  cr_assert_eq(fclose(file), 0);

  cr_assert_eq(cdm_install_source_detect_from("/nonexistent", exe),
               CDM_INSTALL_SOURCE_PORTABLE);

  unlink(marker_path);
  rmdir(share_cdm);
  rmdir(resources_share);
  rmdir(resources);
  rmdir(macos);
  rmdir(contents);
  rmdir(app);
}
