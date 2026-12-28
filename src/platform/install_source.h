// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_INSTALL_SOURCE_H
#define PLATFORM_INSTALL_SOURCE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  CDM_INSTALL_SOURCE_UNKNOWN = 0,
  CDM_INSTALL_SOURCE_SOURCE,
  CDM_INSTALL_SOURCE_PORTABLE,
  CDM_INSTALL_SOURCE_APPIMAGE,
  CDM_INSTALL_SOURCE_FLATPAK,
  CDM_INSTALL_SOURCE_SNAP,
  CDM_INSTALL_SOURCE_DEB,
  CDM_INSTALL_SOURCE_RPM,
  CDM_INSTALL_SOURCE_PACMAN,
  CDM_INSTALL_SOURCE_MSI,
  CDM_INSTALL_SOURCE_WINGET,
  CDM_INSTALL_SOURCE_PKG,
  CDM_INSTALL_SOURCE_BREW,
  CDM_INSTALL_SOURCE_APP_BUNDLE,
  CDM_INSTALL_SOURCE_AUR,
} CdmInstallSource;

/** Detect the install source. */
CdmInstallSource cdm_install_source_detect(void);

/**
 * Detect with explicit test inputs.
 *
 * `marker_path` overrides the marker file path (NULL uses
 * `$CDM_INSTALL_SOURCE_FILE`, then the platform marker: Linux
 * `/usr/share/cdm/install-source` or macOS
 * `/Library/Application Support/cdm/install-source`).
 * Windows uses only `share\cdm\install-source` beside the executable when
 * `marker_path` is NULL.
 * `exe_path` overrides the executable path used for bundle and portable
 * markers (NULL uses the running executable).
 */
CdmInstallSource cdm_install_source_detect_from(const char *marker_path,
                                                const char *exe_path);

/**
 * Stable label: source, portable, appimage, flatpak, snap, deb, rpm, pacman, aur,
 * msi, winget, pkg, brew, app-bundle, or unknown.
 */
const char *cdm_install_source_name(CdmInstallSource source);

/** True when a package manager owns the installation. */
bool cdm_install_source_is_managed(CdmInstallSource source);

/** Exact package-manager command, or guidance for source builds. */
const char *cdm_install_source_update_command(CdmInstallSource source);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_INSTALL_SOURCE_H */
