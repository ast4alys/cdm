// SPDX-License-Identifier: MIT
#ifndef PLATFORM_DAEMON_AUTOSTART_H
#define PLATFORM_DAEMON_AUTOSTART_H

int daemon_autostart_command(const char *action);

#ifdef _WIN32
#include <stddef.h>

/* Committed MSI uninstall. Preserve a Run value owned by a different install. */
int daemon_autostart_windows_remove_install(const wchar_t *executable);
#endif

#endif
