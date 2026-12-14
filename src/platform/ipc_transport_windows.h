// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_IPC_TRANSPORT_WINDOWS_H
#define PLATFORM_IPC_TRANSPORT_WINDOWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct IpcWinEndpoint IpcWinEndpoint;
typedef struct IpcWinPipe IpcWinPipe;

/* Instance zero is the per-user endpoint. Other instances isolate tests. */
IpcWinEndpoint *ipc_win_endpoint_create(uint32_t instance);
void ipc_win_endpoint_destroy(IpcWinEndpoint *endpoint);
void ipc_win_endpoint_path(const IpcWinEndpoint *endpoint, char *out,
                           size_t out_size);

/* 0: acquired, 1: held by another owner, -1: Win32 error. The endpoint
 * retains the singleton until destroyed, including across login sessions. */
int ipc_win_singleton_acquire(IpcWinEndpoint *endpoint);
bool ipc_win_request_shutdown(const IpcWinEndpoint *endpoint);
#ifdef CDM_MSI_CUSTOM_ACTION
/* Stop the daemon only when the pipe server is running this exact image.
 * A daemon in a different directory is left running. */
bool ipc_win_stop_installed_daemon(const wchar_t *executable, uint32_t timeout_ms,
                                   bool *requested);
#endif
bool ipc_win_shutdown_requested(const IpcWinEndpoint *endpoint);

/* Keep at least one server pipe open while publishing additional instances.
 * Use first_instance on startup to reject an already published name. */
IpcWinPipe *ipc_win_pipe_listen(const IpcWinEndpoint *endpoint,
                               bool first_instance);
IpcWinPipe *ipc_win_pipe_connect(const IpcWinEndpoint *endpoint,
                                uint32_t timeout_ms);
/* Query the PID on an ownership-checked client connection. */
bool ipc_win_pipe_server_pid(const IpcWinPipe *pipe, uint32_t *pid);

/* Timeouts apply to the whole operation. Failures set GetLastError().
 * A failed exact transfer may have consumed part of a frame. Close the pipe
 * instead of retrying that frame. */
bool ipc_win_pipe_accept(IpcWinPipe *pipe, uint32_t timeout_ms);
bool ipc_win_pipe_read(IpcWinPipe *pipe, void *data, size_t size,
                       uint32_t timeout_ms);
bool ipc_win_pipe_write(IpcWinPipe *pipe, const void *data, size_t size,
                        uint32_t timeout_ms);
/* Returns -1 on error, 0 with no data, or the number of bytes read. */
int ipc_win_pipe_try_read(IpcWinPipe *pipe, void *data, size_t size);
IpcWinPipe *ipc_win_pipe_retain(IpcWinPipe *pipe);
void ipc_win_pipe_set_timeout(IpcWinPipe *pipe, uint32_t timeout_ms);
uint32_t ipc_win_pipe_timeout(const IpcWinPipe *pipe);

/* Signal cancellation from another thread, then join users before close. */
void ipc_win_pipe_cancel(IpcWinPipe *pipe);
void ipc_win_pipe_close(IpcWinPipe *pipe);

#endif
