// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "ipc_transport_windows.h"
#include "ipc_protocol.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <limits.h>
#include <stdlib.h>
#include <wchar.h>

struct IpcWinEndpoint {
  TOKEN_USER *user;
  PSECURITY_DESCRIPTOR security;
  HANDLE singleton;
  HANDLE shutdown;
  wchar_t pipe_name[256];
  wchar_t mutex_name[256];
  wchar_t shutdown_name[256];
};

struct IpcWinPipe {
  HANDLE handle;
  HANDLE cancelled;
  HANDLE shutdown;
  volatile LONG refs;
  uint32_t timeout_ms;
};

static bool current_user(TOKEN_USER **user) {
  HANDLE token;
#ifdef CDM_MSI_CUSTOM_ACTION
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token) &&
      (GetLastError() != ERROR_NO_TOKEN ||
       !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)))
#else
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
#endif
    return false;
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, NULL, 0, &size);
  DWORD error = GetLastError();
  if (error == ERROR_INSUFFICIENT_BUFFER && size) {
    *user = malloc(size);
    if (!*user)
      error = ERROR_NOT_ENOUGH_MEMORY;
    else
      error = GetTokenInformation(token, TokenUser, *user, size, &size)
                  ? ERROR_SUCCESS
                  : GetLastError();
  }
  CloseHandle(token);
  SetLastError(error);
  return error == ERROR_SUCCESS;
}

IpcWinEndpoint *ipc_win_endpoint_create(uint32_t instance) {
  IpcWinEndpoint *endpoint = calloc(1, sizeof(*endpoint));
  if (!endpoint) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  wchar_t *sid = NULL;
  DWORD error;
  if (!current_user(&endpoint->user) ||
      !ConvertSidToStringSidW(endpoint->user->User.Sid, &sid)) {
    error = GetLastError();
  } else {
    wchar_t descriptor[512];
    if (swprintf(endpoint->pipe_name, _countof(endpoint->pipe_name),
                 L"\\\\.\\pipe\\cdm-%ls-%08lx", sid, (unsigned long)instance) < 0 ||
        swprintf(endpoint->mutex_name, _countof(endpoint->mutex_name),
                 L"Global\\cdm-daemon-%ls-%08lx", sid,
                 (unsigned long)instance) < 0 ||
        swprintf(endpoint->shutdown_name, _countof(endpoint->shutdown_name),
                 L"Global\\cdm-stop-%ls-%08lx", sid,
                 (unsigned long)instance) < 0 ||
        swprintf(descriptor, _countof(descriptor), L"O:%lsD:P(A;;GA;;;%ls)",
                 sid, sid) < 0) {
      error = ERROR_BUFFER_OVERFLOW;
    } else {
      error = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                  descriptor, SDDL_REVISION_1, &endpoint->security, NULL)
                  ? ERROR_SUCCESS
                  : GetLastError();
    }
    LocalFree(sid);
  }
  if (error != ERROR_SUCCESS) {
    ipc_win_endpoint_destroy(endpoint);
    SetLastError(error);
    return NULL;
  }
  return endpoint;
}

void ipc_win_endpoint_destroy(IpcWinEndpoint *endpoint) {
  if (!endpoint)
    return;
  if (endpoint->shutdown)
    CloseHandle(endpoint->shutdown);
  if (endpoint->singleton)
    CloseHandle(endpoint->singleton);
  LocalFree(endpoint->security);
  free(endpoint->user);
  free(endpoint);
}

void ipc_win_endpoint_path(const IpcWinEndpoint *endpoint, char *out,
                           size_t out_size) {
  if (!out || !out_size)
    return;
  out[0] = '\0';
  if (endpoint) {
    int capacity = out_size > INT_MAX ? INT_MAX : (int)out_size;
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, endpoint->pipe_name,
                            -1, out, capacity, NULL, NULL))
      out[0] = '\0';
  }
}

static bool same_owner(HANDLE handle, const IpcWinEndpoint *endpoint) {
  PSID owner = NULL;
  PSECURITY_DESCRIPTOR descriptor = NULL;
  DWORD error = GetSecurityInfo(handle, SE_KERNEL_OBJECT,
                                OWNER_SECURITY_INFORMATION, &owner, NULL,
                                NULL, NULL, &descriptor);
  if (error == ERROR_SUCCESS &&
      (!owner || !EqualSid(owner, endpoint->user->User.Sid)))
    error = ERROR_ACCESS_DENIED;
  LocalFree(descriptor);
  SetLastError(error);
  return error == ERROR_SUCCESS;
}

int ipc_win_singleton_acquire(IpcWinEndpoint *endpoint) {
  if (endpoint->singleton)
    return 0;
  SECURITY_ATTRIBUTES security = {
      .nLength = sizeof(security), .lpSecurityDescriptor = endpoint->security};
  /* Hold a reference rather than relying on mutex ownership by a thread. */
  SetLastError(ERROR_SUCCESS);
  HANDLE mutex = CreateMutexExW(&security, endpoint->mutex_name, 0, READ_CONTROL);
  DWORD error = GetLastError();
  if (!mutex)
    return -1;
  if (error == ERROR_ALREADY_EXISTS) {
    bool owner_matches = same_owner(mutex, endpoint);
    error = GetLastError();
    CloseHandle(mutex);
    SetLastError(error);
    return owner_matches ? 1 : -1;
  }
  SetLastError(ERROR_SUCCESS);
  HANDLE shutdown = CreateEventW(&security, TRUE, FALSE, endpoint->shutdown_name);
  error = GetLastError();
  if (!shutdown || error == ERROR_ALREADY_EXISTS) {
    if (shutdown)
      CloseHandle(shutdown);
    CloseHandle(mutex);
    SetLastError(error);
    return -1;
  }
  endpoint->singleton = mutex;
  endpoint->shutdown = shutdown;
  return 0;
}

bool ipc_win_request_shutdown(const IpcWinEndpoint *endpoint) {
  HANDLE event = OpenEventW(READ_CONTROL | EVENT_MODIFY_STATE, FALSE,
                            endpoint->shutdown_name);
  if (!event)
    return false;
  bool ok = same_owner(event, endpoint) && SetEvent(event);
  DWORD error = GetLastError();
  CloseHandle(event);
  SetLastError(error);
  return ok;
}

#ifdef CDM_MSI_CUSTOM_ACTION
bool ipc_win_stop_installed_daemon(const wchar_t *executable, uint32_t timeout_ms,
                                   bool *requested) {
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(0);
  if (!endpoint)
    return false;
  /* Open the signal before resolving the server PID. Keeping it open prevents
   * a replacement daemon from creating a new event under the same name. */
  HANDLE signal = OpenEventW(READ_CONTROL | EVENT_MODIFY_STATE, FALSE,
                             endpoint->shutdown_name);
  IpcWinPipe *pipe = ipc_win_pipe_connect(endpoint, 750);
  bool ok = !pipe && GetLastError() == ERROR_FILE_NOT_FOUND;
  uint32_t pid;
  if (pipe && ipc_win_pipe_server_pid(pipe, &pid)) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                 FALSE, pid);
    if (process) {
      wchar_t image[4096];
      DWORD length = _countof(image);
      if (QueryFullProcessImageNameW(process, 0, image, &length)) {
        if (CompareStringOrdinal(image, -1, executable, -1, TRUE) != CSTR_EQUAL)
          ok = true;
        else if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
          ok = true;
        else if (signal && same_owner(signal, endpoint) && SetEvent(signal)) {
          *requested = true;
          ok = WaitForSingleObject(process, timeout_ms) == WAIT_OBJECT_0;
        }
      } else {
        ok = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
      }
      CloseHandle(process);
    }
  }
  if (pipe)
    ipc_win_pipe_close(pipe);
  if (signal)
    CloseHandle(signal);
  ipc_win_endpoint_destroy(endpoint);
  return ok;
}
#endif

bool ipc_win_shutdown_requested(const IpcWinEndpoint *endpoint) {
  return endpoint->shutdown &&
         WaitForSingleObject(endpoint->shutdown, 0) == WAIT_OBJECT_0;
}

static IpcWinPipe *pipe_wrap(HANDLE handle, HANDLE shutdown) {
  IpcWinPipe *pipe = malloc(sizeof(*pipe));
  if (pipe) {
    pipe->handle = handle;
    pipe->shutdown = NULL;
    pipe->refs = 1;
    pipe->timeout_ms = shutdown ? 1500 : 30000;
    pipe->cancelled = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (pipe->cancelled &&
        (!shutdown || DuplicateHandle(GetCurrentProcess(), shutdown,
                                      GetCurrentProcess(), &pipe->shutdown,
                                      SYNCHRONIZE, FALSE, 0)))
      return pipe;
  }
  DWORD error = pipe ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY;
  if (pipe && pipe->cancelled)
    CloseHandle(pipe->cancelled);
  free(pipe);
  CloseHandle(handle);
  SetLastError(error);
  return NULL;
}

IpcWinPipe *ipc_win_pipe_listen(const IpcWinEndpoint *endpoint,
                               bool first_instance) {
  if (!endpoint->singleton) {
    SetLastError(ERROR_ACCESS_DENIED);
    return NULL;
  }
  if (ipc_win_shutdown_requested(endpoint)) {
    SetLastError(ERROR_OPERATION_ABORTED);
    return NULL;
  }
  SECURITY_ATTRIBUTES security = {
      .nLength = sizeof(security), .lpSecurityDescriptor = endpoint->security};
  DWORD flags = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
  if (first_instance)
    flags |= FILE_FLAG_FIRST_PIPE_INSTANCE;
  HANDLE pipe = CreateNamedPipeW(
      endpoint->pipe_name, flags, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
      /* 16 clients plus the listener. */
      17, IPC_MAX_FRAME_SIZE, IPC_MAX_FRAME_SIZE, 0, &security);
  if (pipe == INVALID_HANDLE_VALUE)
    return NULL;
  if (same_owner(pipe, endpoint))
    return pipe_wrap(pipe, endpoint->shutdown);
  DWORD error = GetLastError();
  CloseHandle(pipe);
  SetLastError(error);
  return NULL;
}

static DWORD time_left(ULONGLONG deadline) {
  ULONGLONG now = GetTickCount64();
  return now < deadline ? (DWORD)(deadline - now) : 0;
}

IpcWinPipe *ipc_win_pipe_connect(const IpcWinEndpoint *endpoint,
                                uint32_t timeout_ms) {
  if (timeout_ms == INFINITE) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
  }
  ULONGLONG deadline = GetTickCount64() + timeout_ms;
  for (;;) {
    HANDLE pipe = CreateFileW(endpoint->pipe_name,
                             FILE_READ_DATA | FILE_WRITE_DATA | READ_CONTROL |
                                 SYNCHRONIZE,
                             0, NULL, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
                                 SECURITY_IDENTIFICATION,
                             NULL);
    if (pipe != INVALID_HANDLE_VALUE) {
      if (same_owner(pipe, endpoint))
        return pipe_wrap(pipe, NULL);
      DWORD error = GetLastError();
      CloseHandle(pipe);
      SetLastError(error);
      return NULL;
    }
    if (GetLastError() != ERROR_PIPE_BUSY)
      return NULL;
    DWORD remaining = time_left(deadline);
    if (!remaining) {
      SetLastError(ERROR_SEM_TIMEOUT);
      return NULL;
    }
    if (!WaitNamedPipeW(endpoint->pipe_name, remaining))
      return NULL;
  }
}

bool ipc_win_pipe_server_pid(const IpcWinPipe *pipe, uint32_t *pid) {
  if (!pid) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  ULONG server;
  if (!GetNamedPipeServerProcessId(pipe->handle, &server))
    return false;
  *pid = server;
  return true;
}

static bool pipe_cancelled(const IpcWinPipe *pipe) {
  return WaitForSingleObject(pipe->cancelled, 0) == WAIT_OBJECT_0 ||
         (pipe->shutdown &&
          WaitForSingleObject(pipe->shutdown, 0) == WAIT_OBJECT_0);
}

static bool wait_io(IpcWinPipe *pipe, OVERLAPPED *overlap, DWORD timeout,
                    DWORD *transferred) {
  HANDLE events[] = {pipe->cancelled, overlap->hEvent, pipe->shutdown};
  DWORD count = pipe->shutdown ? 3 : 2;
  DWORD status = WaitForMultipleObjects(count, events, FALSE, timeout);
  if (status == WAIT_OBJECT_0 + 1 && !pipe_cancelled(pipe))
    return GetOverlappedResult(pipe->handle, overlap, transferred, FALSE) != 0;

  DWORD error = GetLastError();
  if (status >= WAIT_OBJECT_0 && status < WAIT_OBJECT_0 + count)
    error = ERROR_OPERATION_ABORTED;
  else if (status == WAIT_TIMEOUT)
    error = ERROR_SEM_TIMEOUT;
  CancelIoEx(pipe->handle, overlap);
  /* The operation owns the buffer and OVERLAPPED until completion. */
  GetOverlappedResult(pipe->handle, overlap, transferred, TRUE);
  SetLastError(error);
  return false;
}

static bool begin_io(IpcWinPipe *pipe, OVERLAPPED *overlap, uint32_t timeout_ms) {
  if (timeout_ms == INFINITE) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  if (pipe_cancelled(pipe)) {
    SetLastError(ERROR_OPERATION_ABORTED);
    return false;
  }
  overlap->hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  return overlap->hEvent != NULL;
}

static bool end_io(OVERLAPPED *overlap, bool ok) {
  DWORD error = GetLastError();
  CloseHandle(overlap->hEvent);
  SetLastError(error);
  return ok;
}

bool ipc_win_pipe_accept(IpcWinPipe *pipe, uint32_t timeout_ms) {
  OVERLAPPED overlap = {0};
  if (!begin_io(pipe, &overlap, timeout_ms))
    return false;
  bool ok = ConnectNamedPipe(pipe->handle, &overlap) != 0;
  if (!ok) {
    DWORD error = GetLastError();
    DWORD transferred;
    ok = error == ERROR_PIPE_CONNECTED ||
         (error == ERROR_IO_PENDING &&
          wait_io(pipe, &overlap, timeout_ms, &transferred));
  }
  return end_io(&overlap, ok);
}

static bool transfer_exact(IpcWinPipe *pipe, char *read_buffer,
                           const char *write_buffer, size_t size,
                           uint32_t timeout_ms) {
  OVERLAPPED overlap = {0};
  if (!begin_io(pipe, &overlap, timeout_ms))
    return false;
  ULONGLONG deadline = GetTickCount64() + timeout_ms;
  size_t offset = 0;
  while (offset < size) {
    if (pipe_cancelled(pipe)) {
      SetLastError(ERROR_OPERATION_ABORTED);
      break;
    }
    if (offset && !time_left(deadline)) {
      SetLastError(ERROR_SEM_TIMEOUT);
      break;
    }
    const size_t chunk = IPC_MAX_FRAME_SIZE + sizeof(MsgHeader);
    DWORD count = size - offset > chunk
                      ? (DWORD)chunk
                      : (DWORD)(size - offset);
    DWORD transferred = 0;
    ResetEvent(overlap.hEvent);
    BOOL ok = read_buffer
                  ? ReadFile(pipe->handle, read_buffer + offset, count,
                             &transferred, &overlap)
                  : WriteFile(pipe->handle, write_buffer + offset, count,
                              &transferred, &overlap);
    if (!ok && (GetLastError() != ERROR_IO_PENDING ||
                !wait_io(pipe, &overlap, time_left(deadline), &transferred)))
      break;
    if (!transferred) {
      SetLastError(ERROR_BROKEN_PIPE);
      break;
    }
    offset += transferred;
  }
  return end_io(&overlap, offset == size);
}

bool ipc_win_pipe_read(IpcWinPipe *pipe, void *data, size_t size,
                       uint32_t timeout_ms) {
  if (!data && size) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  return transfer_exact(pipe, data, NULL, size, timeout_ms);
}

bool ipc_win_pipe_write(IpcWinPipe *pipe, const void *data, size_t size,
                        uint32_t timeout_ms) {
  if (!data && size) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  return transfer_exact(pipe, NULL, data, size, timeout_ms);
}

void ipc_win_pipe_cancel(IpcWinPipe *pipe) { SetEvent(pipe->cancelled); }

int ipc_win_pipe_try_read(IpcWinPipe *pipe, void *data, size_t size) {
  if (pipe_cancelled(pipe))
    return -1;
  DWORD available;
  if (!PeekNamedPipe(pipe->handle, NULL, 0, NULL, &available, NULL))
    return -1;
  size_t count = size < available ? size : available;
  if (count > IPC_MAX_FRAME_SIZE)
    count = IPC_MAX_FRAME_SIZE;
  if (!count)
    return 0;
  return ipc_win_pipe_read(pipe, data, count, 0) ? (int)count : -1;
}

IpcWinPipe *ipc_win_pipe_retain(IpcWinPipe *pipe) {
  InterlockedIncrement(&pipe->refs);
  return pipe;
}

void ipc_win_pipe_set_timeout(IpcWinPipe *pipe, uint32_t timeout_ms) {
  pipe->timeout_ms = timeout_ms;
}

uint32_t ipc_win_pipe_timeout(const IpcWinPipe *pipe) { return pipe->timeout_ms; }

void ipc_win_pipe_close(IpcWinPipe *pipe) {
  if (!pipe || InterlockedDecrement(&pipe->refs) != 0)
    return;
  CloseHandle(pipe->handle);
  CloseHandle(pipe->cancelled);
  if (pipe->shutdown)
    CloseHandle(pipe->shutdown);
  free(pipe);
}
