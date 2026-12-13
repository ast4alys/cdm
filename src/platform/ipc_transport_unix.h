// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_IPC_TRANSPORT_UNIX_H
#define PLATFORM_IPC_TRANSPORT_UNIX_H

/* Connect to a Unix-domain stream socket. Returns an owned fd or -1. */
int ipc_unix_connect(const char *path);

#endif
