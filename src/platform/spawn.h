// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_SPAWN_H
#define PLATFORM_SPAWN_H

#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Write the absolute path of the currently running executable into `buf`.
 *
 * The buffer must be at least `buf_size` bytes. On failure `buf` is set
 * to an empty string.
 */
void get_self_exe_path(char *buf, size_t buf_size);

/**
 * Resolve an executable name through $PATH.
 *
 * Writes the first executable regular file into `buf` and returns true.
 * An empty `name`, an empty $PATH entry, a non-executable candidate, or a
 * result that does not fit in `buf` fails. A `name` containing a slash is
 * treated as an explicit path.
 */
bool spawn_find_in_path(const char *name, char *buf, size_t buf_size);

/**
 * Ask a GUI binary which IPC protocol it speaks.
 *
 * Runs `<path> --ipc-version` with the display variables removed and a bounded
 * timeout, so an older GUI cannot flash a window or block the launcher.
 * Returns the positive protocol version it printed, or -1 when the binary is
 * missing, times out, or prints no usable version.
 */
int spawn_query_ipc_protocol(const char *path, int timeout_ms);

#ifdef _WIN32
/* Resolve the explicit absolute GUI override, or the sibling cdm-gui.exe. */
bool spawn_find_gui(char *out, size_t size);
int spawn_gui_detached(const char *path);
#endif

/**
 * Launch a fully detached daemon process.
 *
 * Equivalent to running `<exe_path> daemon`. Returns 0 on success.
 */
int spawn_daemon_detached(const char *exe_path);

/** Launch a browser offer in the Rust GPUI client, or the legacy C fallback. */
int spawn_browser_popup_detached(const char *gui_path, unsigned int offer_id);

/** Open Batch Add with a rewound private request stream as the GUI's stdin. */
int spawn_browser_batch_detached(const char *gui_path, FILE *input);

/* No shell. scanner_args supports quotes/backslashes; file_path is last argv.
 * 0 clean, positive child exit (124 timeout), -1 launch/parse error,
 * -2 cancel or pause. */
int spawn_scanner(const char *command, const char *scanner_args,
                  const char *file_path, const _Atomic bool *cancel,
                  const _Atomic bool *pause, int timeout_sec);

/* Launch an explicitly enabled queue action without an implicit shell.
 * Returns 0 on success, a Win32 error code on Windows, or -1 on POSIX failure. */
int spawn_post_action(const char *action, const char *argument);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_SPAWN_H */
