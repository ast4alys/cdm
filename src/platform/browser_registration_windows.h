// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef CDM_BROWSER_REGISTRATION_WINDOWS_H
#define CDM_BROWSER_REGISTRATION_WINDOWS_H

#include <stdbool.h>
#include <stddef.h>

bool browser_registration_windows_supported(const char *browser);
bool browser_registration_windows_owns_manifest(const char *json,
                                                 const wchar_t *expected_host);
int browser_registration_windows_remove_install(const wchar_t *host);

/* A NULL ID requests removal. Manifest encoding stays with the CLI. */
int browser_registration_windows_apply(
    const char *browser, const char *id,
    bool (*write_manifest)(const char *, const char *, const char *, const char *),
    bool (*owns_manifest)(const char *));

#endif
