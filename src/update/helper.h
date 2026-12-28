// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_HELPER_H
#define UPDATE_HELPER_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Detached restart helper.
 *
 * Replacing a binary on Linux is atomic (rename over the running inode), so
 * the helper only restarts the daemon after it exits. The hidden CLI entry
 * point is `cdm update-helper --wait-pid PID --exec PATH`.
 */

/** Hidden command entry point; returns a process exit status. */
int cdm_update_helper_main(int argc, char **argv);

/**
 * Spawn the detached helper so `exe_path` starts as `cdm daemon` after the
 * process `wait_pid` exits. Returns 0 when the helper was started.
 */
int cdm_update_spawn_restart(const char *exe_path, unsigned long wait_pid, bool reopen);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_HELPER_H */
