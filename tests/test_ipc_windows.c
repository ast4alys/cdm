// SPDX-License-Identifier: MIT
#include "ipc_protocol.h"
#include "ipc_socket.h"
#include "ipc_transport_windows.h"
#include "spawn.h"
#include "thread.h"
#include "../src/core/queue_manager.h"
#include "../src/persistence/db.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define FIXTURE_TIMEOUT_MS 4000

/* The legacy HELLO on the wire is two little-endian 32-bit words, followed
 * by a raw 16-bit version reply. */
static const unsigned char hello_bytes[] = {0, 0, 0, 0, 41, 0, 0, 0};
_Static_assert(sizeof(MsgHeader) == sizeof(hello_bytes), "IPC header ABI");
_Static_assert(offsetof(MsgHeader, length) == 0, "IPC length offset");
_Static_assert(offsetof(MsgHeader, type) == 4, "IPC message type offset");
_Static_assert(IPC_MAX_FRAME_SIZE == 32768, "IPC frame limit");

/* Match the offsets in the Rust progress_v2_uses_native_offsets_and_padding
 * fixture, including the gaps after the ID and at the end of the struct. */
_Static_assert(sizeof(IpcProgressV2) == 328, "IPC progress ABI");
_Static_assert(offsetof(IpcProgressV2, download_id) == 0, "progress ID offset");
_Static_assert(offsetof(IpcProgressV2, bytes_received) == 8, "received offset");
_Static_assert(offsetof(IpcProgressV2, total_bytes) == 16, "total offset");
_Static_assert(offsetof(IpcProgressV2, speed_bps) == 24, "speed offset");
_Static_assert(offsetof(IpcProgressV2, eta_seconds) == 32, "ETA offset");
_Static_assert(offsetof(IpcProgressV2, progress) == 40, "fraction offset");
_Static_assert(offsetof(IpcProgressV2, status) == 44, "status offset");
_Static_assert(offsetof(IpcProgressV2, error) == 68, "error offset");

static bool framing_is_valid(void) {
  const struct {
    MsgHeader header;
    bool expected;
  } cases[] = {
      {{0, MSG_HELLO}, true},
      {{1, MSG_HELLO}, false},
      {{0, (MsgType)18}, false},
      {{sizeof(uint32_t), MSG_CANCEL}, true},
      {{sizeof(uint32_t) - 1, MSG_CANCEL}, false},
      {{IPC_MAX_FRAME_SIZE, MSG_BROWSER_OFFER_V2}, true},
      {{IPC_MAX_FRAME_SIZE + 1, MSG_BROWSER_OFFER_V2}, false},
  };
  for (size_t i = 0; i < _countof(cases); i++) {
    if (ipc_request_header_valid(&cases[i].header) != cases[i].expected) {
      fprintf(stderr, "IPC header validation case %zu failed\n", i);
      return false;
    }
  }
  return true;
}

static int client_main(uint32_t instance) {
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(instance);
  if (!endpoint)
    return 1;
  bool busy = ipc_win_singleton_acquire(endpoint) == 1;
  IpcWinPipe *pipe =
      busy ? ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS) : NULL;
  unsigned char version[2] = {0};
  IpcProcessId server_pid;
  bool ok = pipe && ipc_win_pipe_server_pid(pipe, &server_pid) &&
            server_pid == instance &&
            ipc_win_pipe_write(pipe, hello_bytes, 3, FIXTURE_TIMEOUT_MS);
  if (ok) {
    Sleep(25);
    ok = ipc_win_pipe_write(pipe, hello_bytes + 3, sizeof(hello_bytes) - 3,
                            FIXTURE_TIMEOUT_MS) &&
         ipc_win_pipe_read(pipe, version, sizeof(version), FIXTURE_TIMEOUT_MS) &&
         (unsigned)(version[0] | (version[1] << 8)) == IPC_PROTOCOL_VERSION;
  }
  if (ok) {
    const MsgHeader oversized = {.length = IPC_MAX_FRAME_SIZE + 1,
                                 .type = MSG_BROWSER_OFFER_V2};
    unsigned char trailing;
    ok = ipc_win_pipe_write(pipe, &oversized, sizeof(oversized),
                            FIXTURE_TIMEOUT_MS) &&
         !ipc_win_pipe_read(pipe, &trailing, sizeof(trailing),
                            FIXTURE_TIMEOUT_MS) &&
         GetLastError() == ERROR_BROKEN_PIPE;
  }
  if (!ok)
    fprintf(stderr, "IPC fixture client failed: %lu\n", GetLastError());
  ipc_win_pipe_close(pipe);
  ipc_win_endpoint_destroy(endpoint);
  return ok ? 0 : 1;
}

static HANDLE start_client(uint32_t instance, bool stop) {
  wchar_t exe[MAX_PATH];
  wchar_t command[MAX_PATH + 40];
  DWORD length = GetModuleFileNameW(NULL, exe, _countof(exe));
  if (!length || length >= _countof(exe) ||
      swprintf(command, _countof(command), L"\"%ls\" %lu%ls", exe,
               (unsigned long)instance, stop ? L" stop" : L"") < 0)
    return NULL;
  STARTUPINFOW startup = {.cb = sizeof(startup)};
  PROCESS_INFORMATION process;
  if (!CreateProcessW(exe, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup,
                      &process))
    return NULL;
  CloseHandle(process.hThread);
  return process.hProcess;
}

static bool wait_client(HANDLE child) {
  if (!child)
    return false;
  DWORD exit_code;
  bool ok = false;
  if (WaitForSingleObject(child, FIXTURE_TIMEOUT_MS) == WAIT_OBJECT_0)
    ok = GetExitCodeProcess(child, &exit_code) && exit_code == 0;
  else {
    TerminateProcess(child, 1);
    WaitForSingleObject(child, FIXTURE_TIMEOUT_MS);
  }
  CloseHandle(child);
  return ok;
}

static DWORD WINAPI cancel_reader(void *argument) {
  Sleep(50);
  ipc_win_pipe_cancel(argument);
  return 0;
}

static bool test_stalled_client(IpcWinEndpoint *endpoint) {
  IpcWinPipe *listener = ipc_win_pipe_listen(endpoint, false);
  IpcWinPipe *client = listener ? ipc_win_pipe_connect(endpoint, 0) : NULL;
  HANDLE canceller = NULL;
  bool ok = false;
  if (client && ipc_win_pipe_accept(listener, FIXTURE_TIMEOUT_MS)) {
    static unsigned char data[4 * IPC_MAX_FRAME_SIZE];
    bool timed_out = !ipc_win_pipe_write(listener, data, sizeof(data), 75) &&
                     GetLastError() == ERROR_SEM_TIMEOUT;
    if (timed_out) {
      canceller = CreateThread(NULL, 0, cancel_reader, listener, 0, NULL);
      ok = canceller &&
           !ipc_win_pipe_read(listener, data, 1, FIXTURE_TIMEOUT_MS) &&
           GetLastError() == ERROR_OPERATION_ABORTED;
    }
  }
  if (canceller) {
    WaitForSingleObject(canceller, INFINITE);
    CloseHandle(canceller);
  }
  if (!ok)
    fprintf(stderr, "IPC stalled-client fixture failed: %lu\n", GetLastError());
  ipc_win_pipe_close(client);
  ipc_win_pipe_close(listener);
  return ok;
}

static bool test_hello(IpcWinEndpoint *endpoint, uint32_t instance) {
  IpcWinPipe *listener = ipc_win_pipe_listen(endpoint, true);
  IpcWinPipe *duplicate = listener ? ipc_win_pipe_listen(endpoint, true) : NULL;
  bool rejects_duplicate = !duplicate && GetLastError() == ERROR_ACCESS_DENIED;
  ipc_win_pipe_close(duplicate);
  HANDLE child =
      listener && rejects_duplicate ? start_client(instance, false) : NULL;
  MsgHeader header = {0};
  uint16_t version = IPC_PROTOCOL_VERSION;
  bool accepted = child && ipc_win_pipe_accept(listener, FIXTURE_TIMEOUT_MS);
  size_t received = 0;
  ULONGLONG deadline = GetTickCount64() + FIXTURE_TIMEOUT_MS;
  while (accepted && received < sizeof(header) && GetTickCount64() < deadline) {
    int count = ipc_win_pipe_try_read(listener, (char *)&header + received,
                                     sizeof(header) - received);
    if (count < 0)
      break;
    received += (size_t)count;
    if (count == 0)
      Sleep(5);
  }
  bool ok = received == sizeof(header) &&
            ipc_request_header_valid(&header) && header.type == MSG_HELLO &&
            test_stalled_client(endpoint) &&
            ipc_win_pipe_write(listener, &version, sizeof(version),
                               FIXTURE_TIMEOUT_MS) &&
            ipc_win_pipe_read(listener, &header, sizeof(header),
                              FIXTURE_TIMEOUT_MS) &&
            !ipc_request_header_valid(&header);
  if (!ok)
    fprintf(stderr, "IPC HELLO fixture failed: %lu\n", GetLastError());
  ipc_win_pipe_close(listener);
  return wait_client(child) && ok;
}

static bool test_shutdown(IpcWinEndpoint *endpoint, uint32_t instance) {
  IpcWinPipe *listener = ipc_win_pipe_listen(endpoint, true);
  HANDLE child = listener ? start_client(instance, true) : NULL;
  bool ok = child && !ipc_win_pipe_accept(listener, FIXTURE_TIMEOUT_MS) &&
            GetLastError() == ERROR_OPERATION_ABORTED &&
            ipc_win_shutdown_requested(endpoint);
  if (!ok)
    fprintf(stderr, "IPC shutdown fixture failed: %lu\n", GetLastError());
  ipc_win_pipe_close(listener);
  return wait_client(child) && ok;
}

static const wchar_t detached_scope[] = L"CDM_TEST_IPC_WIN_INSTANCE";

static int detached_main(void) {
  wchar_t scope[16];
  DWORD length = GetEnvironmentVariableW(detached_scope, scope, _countof(scope));
  if (!length || length >= _countof(scope))
    return 1;
  IpcWinEndpoint *endpoint =
      ipc_win_endpoint_create((uint32_t)wcstoul(scope, NULL, 10));
  IpcWinPipe *pipe = endpoint && ipc_win_singleton_acquire(endpoint) == 0
                        ? ipc_win_pipe_listen(endpoint, true)
                        : NULL;
  unsigned char data;
  const unsigned char ready = 1;
  bool ok = pipe && ipc_win_pipe_accept(pipe, FIXTURE_TIMEOUT_MS) &&
            ipc_win_pipe_write(pipe, &ready, sizeof(ready), FIXTURE_TIMEOUT_MS) &&
            !ipc_win_pipe_read(pipe, &data, 1, FIXTURE_TIMEOUT_MS) &&
            GetLastError() == ERROR_OPERATION_ABORTED &&
            ipc_win_shutdown_requested(endpoint);
  ipc_win_pipe_close(pipe);
  ipc_win_endpoint_destroy(endpoint);
  return ok ? 0 : 1;
}

static bool test_detached_launch(uint32_t instance) {
  wchar_t self[MAX_PATH], copy_name[64], copy[MAX_PATH], scope[16];
  char utf8[MAX_PATH * 3];
  char self_utf8[MAX_PATH * 3];
  get_self_exe_path(self_utf8, sizeof(self_utf8));
  DWORD length;
  if (!*self_utf8 ||
      !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, self_utf8, -1, self,
                          _countof(self)) ||
      swprintf(copy_name, _countof(copy_name), L"cdm daemon \u6d4b %lu.exe",
               (unsigned long)instance) < 0 ||
      !(length = GetFullPathNameW(copy_name, _countof(copy), copy, NULL)) ||
      length >= _countof(copy) ||
      !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, copy, -1, utf8,
                           sizeof(utf8), NULL, NULL) ||
      swprintf(scope, _countof(scope), L"%lu", (unsigned long)instance) < 0 ||
      !CopyFileW(self, copy, TRUE))
    return false;

  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(instance);
  IpcWinPipe *pipe = NULL;
  if (endpoint && SetEnvironmentVariableW(detached_scope, scope)) {
    if (spawn_daemon_detached(utf8) == 0) {
      ULONGLONG deadline = GetTickCount64() + FIXTURE_TIMEOUT_MS;
      while (!(pipe = ipc_win_pipe_connect(endpoint, 0)) &&
             GetLastError() == ERROR_FILE_NOT_FOUND &&
             GetTickCount64() < deadline)
        Sleep(10);
    }
    SetEnvironmentVariableW(detached_scope, NULL);
  }
  IpcProcessId pid;
  HANDLE process = pipe && ipc_win_pipe_server_pid(pipe, &pid)
                       ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                     FALSE, pid)
                       : NULL;
  unsigned char ready = 0;
  bool accepted = pipe &&
                  ipc_win_pipe_read(pipe, &ready, sizeof(ready), FIXTURE_TIMEOUT_MS) &&
                  ready == 1;
  bool stopped = endpoint && ipc_win_request_shutdown(endpoint);
  bool exited = wait_client(process);
  ipc_win_pipe_close(pipe);
  ipc_win_endpoint_destroy(endpoint);
  bool removed = DeleteFileW(copy) != 0;
  if (!accepted || !stopped || !exited || !removed)
    fprintf(stderr, "Detached launch fixture failed (ready=%d, stop=%d, exit=%d, cleanup=%d)\n",
            accepted, stopped, exited, removed);
  return accepted && stopped && exited && removed;
}

static bool write_header(IpcWinPipe *pipe, MsgType type, uint32_t length) {
  MsgHeader header = {.length = length, .type = type};
  return ipc_win_pipe_write(pipe, &header, sizeof(header), FIXTURE_TIMEOUT_MS);
}

static bool read_hello(IpcWinPipe *pipe) {
  unsigned char reply[2];
  return ipc_win_pipe_read(pipe, reply, sizeof(reply), FIXTURE_TIMEOUT_MS) &&
         reply[0] == 0x15 && reply[1] == 0x00;
}

static bool dispatcher_hello(IpcWinPipe *pipe, bool fragmented) {
  if (!pipe)
    return false;
  if (fragmented) {
    unsigned char unexpected;
    if (!ipc_win_pipe_write(pipe, hello_bytes, 3, FIXTURE_TIMEOUT_MS))
      return false;
    ipc_server_poll(0);
    if (ipc_win_pipe_try_read(pipe, &unexpected, 1) != 0 ||
        !ipc_win_pipe_write(pipe, hello_bytes + 3, sizeof(hello_bytes) - 3,
                            FIXTURE_TIMEOUT_MS))
      return false;
  } else if (!write_header(pipe, MSG_HELLO, 0)) {
    return false;
  }
  ipc_server_poll(0);
  return read_hello(pipe);
}

static bool pipe_closed(IpcWinPipe *pipe) {
  unsigned char byte;
  if (ipc_win_pipe_read(pipe, &byte, 1, FIXTURE_TIMEOUT_MS))
    return false;
  DWORD error = GetLastError();
  return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED ||
         error == ERROR_NO_DATA;
}

static bool send_list(IpcWinPipe *pipe) {
  const uint32_t page[] = {0, 1};
  return write_header(pipe, MSG_LIST_PAGE, sizeof(page)) &&
         ipc_win_pipe_write(pipe, page, sizeof(page), FIXTURE_TIMEOUT_MS);
}

static bool read_empty_list(IpcWinPipe *pipe) {
  uint32_t reply[2];
  return ipc_win_pipe_read(pipe, reply, sizeof(reply), FIXTURE_TIMEOUT_MS) &&
         reply[0] == 0 && reply[1] == 0;
}

static bool dispatcher_list(IpcWinPipe *pipe) {
  if (!send_list(pipe))
    return false;
  ipc_server_poll(0);
  return read_empty_list(pipe);
}

static bool dispatcher_rejects(IpcWinEndpoint *endpoint, IpcWinPipe *healthy,
                               MsgType type, uint32_t length) {
  IpcWinPipe *peer = ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS);
  bool ok = dispatcher_hello(peer, false) && write_header(peer, type, length);
  if (ok) {
    ipc_server_poll(0);
    ok = pipe_closed(peer) && dispatcher_list(healthy);
  }
  ipc_win_pipe_close(peer);
  return ok;
}

static bool dispatcher_capacity(IpcWinEndpoint *endpoint, IpcWinPipe *healthy) {
  /* The healthy peer already occupies one of the 16 slots. */
  IpcWinPipe *peers[15] = {0};
  bool ok = true;
  for (size_t i = 0; ok && i < _countof(peers); ++i) {
    peers[i] = ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS);
    ok = dispatcher_hello(peers[i], false);
  }
  IpcWinPipe *excess = ok ? ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS) : NULL;
  if (excess) {
    ipc_server_poll(0);
    ok = pipe_closed(excess) && dispatcher_list(healthy);
  } else {
    ok = false;
  }
  ipc_win_pipe_close(excess);

  ipc_win_pipe_close(peers[0]);
  ipc_server_poll(0);
  peers[0] = ok ? ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS) : NULL;
  ok = ok && dispatcher_hello(peers[0], false);
  for (size_t i = 0; i < _countof(peers); ++i)
    ipc_win_pipe_close(peers[i]);
  ipc_server_poll(0);
  return ok;
}

static bool read_progress_events(IpcWinPipe *subscriber) {
  MsgHeader header;
  unsigned char progress[328];
  /* Same x64 bytes as the Rust fixture, with an empty error for ACTIVE. */
  const unsigned char expected[328] = {
      [0] = 7, [8] = 0xd2, [9] = 0x04, [17] = 0x10, [25] = 0x02,
      [32] = 42, [43] = 0x3f,
      [44] = 'A', [45] = 'C', [46] = 'T', [47] = 'I', [48] = 'V', [49] = 'E',
  };
  const unsigned char legacy[] = {7, 0, 0, 0, 0, 0, 0, 0x3f,
                                  6, 0, 0, 0, 'A', 'C', 'T', 'I', 'V', 'E'};
  unsigned char legacy_reply[sizeof(legacy)];
  return ipc_win_pipe_read(subscriber, &header, sizeof(header), FIXTURE_TIMEOUT_MS) &&
         header.type == MSG_STATUS_EVENT_V2 && header.length == sizeof(progress) &&
         ipc_win_pipe_read(subscriber, progress, sizeof(progress), FIXTURE_TIMEOUT_MS) &&
         memcmp(progress, expected, sizeof(progress)) == 0 &&
         ipc_win_pipe_read(subscriber, &header, sizeof(header), FIXTURE_TIMEOUT_MS) &&
         header.type == MSG_STATUS_EVENT && header.length == sizeof(legacy) &&
         ipc_win_pipe_read(subscriber, legacy_reply, sizeof(legacy_reply), FIXTURE_TIMEOUT_MS) &&
         memcmp(legacy_reply, legacy, sizeof(legacy)) == 0;
}

static bool stalled_subscriber_closed(IpcWinPipe *pipe) {
  unsigned char buffer[4096];
  ULONGLONG deadline = GetTickCount64() + FIXTURE_TIMEOUT_MS;
  while (GetTickCount64() < deadline) {
    int count = ipc_win_pipe_try_read(pipe, buffer, sizeof(buffer));
    if (count < 0) {
      DWORD error = GetLastError();
      return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED ||
             error == ERROR_NO_DATA;
    }
    if (count == 0)
      return false;
  }
  return false;
}

static bool dispatcher_events(IpcWinEndpoint *endpoint, IpcWinPipe *healthy) {
  IpcWinPipe *subscriber = ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS);
  Download *row = calloc(1, sizeof(*row));
  bool inserted = false;
  bool ok = row && dispatcher_hello(subscriber, false) &&
            write_header(subscriber, MSG_SUBSCRIBE_V2, 0);
  if (ok) {
    row->id = 7;
    row->status = DOWNLOAD_ACTIVE;
    row->total_size = 4096;
    atomic_store(&row->bytes_downloaded, 1234);
    queue_manager_add_existing(row);
    queue_manager_set_transfer_metrics(
        7, (DownloadTransferMetrics){.speed_bps = 512, .eta_seconds = 42});
    inserted = true;
    ipc_server_poll(0);

    ok = send_list(healthy);
    ipc_broadcast_status(7, "ACTIVE", 0.5f);
    ipc_server_poll(0);
    ok = ok && read_empty_list(healthy) && read_progress_events(subscriber);
  }
  if (ok) {
    /* Beat the pipe's output buffer without reading from the subscriber.
     * Check the other connection during the burst as well as after it. */
    ULONGLONG deadline = GetTickCount64() + FIXTURE_TIMEOUT_MS;
    for (int i = 0; ok && i < 512; ++i) {
      ipc_broadcast_status(7, "ACTIVE", 0.5f);
      if (i % 32 == 0)
        ok = dispatcher_list(healthy) && GetTickCount64() < deadline;
    }
    ok = ok && stalled_subscriber_closed(subscriber) && dispatcher_list(healthy);
  }
  ipc_win_pipe_close(subscriber);
  if (inserted) {
    queue_manager_update_status(7, DOWNLOAD_DONE);
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    queue_manager_forget_locked(7);
    dm_mutex_unlock(mutex);
  } else {
    free(row);
  }
  return ok;
}

static DWORD WINAPI dispatcher_until_stop(void *ready) {
  SetEvent(ready);
  while (!ipc_daemon_shutdown_requested())
    ipc_server_poll(100);
  ipc_server_stop();
  return 0;
}

static bool dispatcher_stop(IpcWinEndpoint *endpoint) {
  IpcWinPipe *partial = ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS);
  bool ok = dispatcher_hello(partial, false) &&
            ipc_win_pipe_write(partial, hello_bytes, 3, FIXTURE_TIMEOUT_MS);
  if (ok)
    ipc_server_poll(0);
  HANDLE ready = ok ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
  HANDLE worker = ready ? CreateThread(NULL, 0, dispatcher_until_stop, ready, 0, NULL) : NULL;
  ok = worker && WaitForSingleObject(ready, FIXTURE_TIMEOUT_MS) == WAIT_OBJECT_0;
  if (worker) {
    bool requested = ipc_win_request_shutdown(endpoint);
    if (WaitForSingleObject(worker, FIXTURE_TIMEOUT_MS) != WAIT_OBJECT_0) {
      fputs("Dispatcher did not release the listener on shutdown\n", stderr);
      exit(1);
    }
    ok = ok && requested && pipe_closed(partial);
    CloseHandle(worker);
  }
  if (ready)
    CloseHandle(ready);
  ipc_win_pipe_close(partial);
  return ok;
}

static bool test_dispatcher(uint32_t instance) {
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(instance);
  IpcDaemonLock lock = IPC_INVALID_DAEMON_LOCK;
  bool started = endpoint && db_init(":memory:") == 0 &&
                 ipc_win_daemon_lock_acquire(instance, &lock) == 0 &&
                 ipc_server_start() == 0;
  IpcWinPipe *healthy = started ? ipc_win_pipe_connect(endpoint, FIXTURE_TIMEOUT_MS) : NULL;
  bool hello = dispatcher_hello(healthy, true);
  bool malformed = hello &&
      dispatcher_rejects(endpoint, healthy, MSG_BROWSER_OFFER_V2,
                         IPC_MAX_FRAME_SIZE + 1) &&
      dispatcher_rejects(endpoint, healthy, MSG_HELLO, 1);
  bool capacity = malformed && dispatcher_capacity(endpoint, healthy);
  bool events = capacity && dispatcher_events(endpoint, healthy);
  bool stopped = events && dispatcher_stop(endpoint);
  if (started && !stopped)
    ipc_server_stop();
  ipc_win_pipe_close(healthy);
  if (lock != IPC_INVALID_DAEMON_LOCK)
    ipc_daemon_lock_release(lock);
  IpcWinPipe *leftover = endpoint ? ipc_win_pipe_connect(endpoint, 0) : NULL;
  bool released = stopped && !leftover && GetLastError() == ERROR_FILE_NOT_FOUND &&
                  ipc_win_singleton_acquire(endpoint) == 0;
  ipc_win_pipe_close(leftover);
  ipc_win_endpoint_destroy(endpoint);
  db_close();
  if (!released)
    fprintf(stderr, "Dispatcher fixture failed (start=%d, HELLO=%d, malformed=%d, "
                    "capacity=%d, events=%d, stop=%d, release=%d)\n",
            started, hello, malformed, capacity, events, stopped, released);
  return released;
}

int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "daemon") == 0)
    return detached_main();
  if (argc == 2)
    return client_main((uint32_t)strtoul(argv[1], NULL, 10));
  if (argc == 3 && strcmp(argv[2], "stop") == 0) {
    IpcWinEndpoint *endpoint =
        ipc_win_endpoint_create((uint32_t)strtoul(argv[1], NULL, 10));
    Sleep(50);
    bool ok = endpoint && ipc_win_request_shutdown(endpoint);
    if (!ok)
      fprintf(stderr, "IPC stop fixture client failed: %lu\n", GetLastError());
    ipc_win_endpoint_destroy(endpoint);
    return ok ? 0 : 1;
  }
  if (argc != 1 || !framing_is_valid())
    return 1;
  uint32_t instance = GetCurrentProcessId();
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(instance);
  if (!endpoint || ipc_win_singleton_acquire(endpoint) != 0) {
    fprintf(stderr, "Could not acquire IPC fixture singleton: %lu\n",
            GetLastError());
    ipc_win_endpoint_destroy(endpoint);
    return 1;
  }
  bool ok = test_hello(endpoint, instance) && test_shutdown(endpoint, instance);
  ipc_win_endpoint_destroy(endpoint);
  endpoint = ipc_win_endpoint_create(instance);
  ok = endpoint && ipc_win_singleton_acquire(endpoint) == 0 && ok;
  ipc_win_endpoint_destroy(endpoint);
  return ok && test_detached_launch(instance) && test_dispatcher(instance) ? 0 : 1;
}
