// SPDX-License-Identifier: MIT

#include "native_host_io_windows.h"

#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

struct NativeHostInput {
  HANDLE stop;
  HANDLE ready;
  HANDLE empty;
  HANDLE thread;
  int (*read_frame)(char **);
  void (*discard_frame)(char *);
  char *frame;
  int result;
};

static unsigned int __stdcall read_browser(void *arg) {
  NativeHostInput *input = arg;
  HANDLE signals[] = {input->stop, input->empty};
  while (WaitForMultipleObjects(2, signals, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
    if (WaitForSingleObject(input->stop, 0) == WAIT_OBJECT_0)
      break;
    int result = input->read_frame(&input->frame);
    input->result = result;
    SetEvent(input->ready);
    if (result != 1)
      break;
  }
  return 0;
}

NativeHostInput *native_host_input_start(int (*read_frame)(char **),
                                         void (*discard_frame)(char *)) {
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
      _setmode(_fileno(stdout), _O_BINARY) == -1 ||
      setvbuf(stdin, NULL, _IONBF, 0) != 0)
    return NULL;

  NativeHostInput *input = calloc(1, sizeof(*input));
  if (!input)
    return NULL;
  input->read_frame = read_frame;
  input->discard_frame = discard_frame;
  input->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  input->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
  input->empty = CreateEventW(NULL, FALSE, TRUE, NULL);
  if (input->stop && input->ready && input->empty)
    input->thread = (HANDLE)_beginthreadex(NULL, 0, read_browser, input, 0, NULL);
  if (!input->thread) {
    native_host_input_stop(input);
    return NULL;
  }
  return input;
}

int native_host_input_wait(NativeHostInput *input, unsigned int timeout_ms,
                           char **frame) {
  DWORD status = WaitForSingleObject(input->ready, timeout_ms);
  if (status == WAIT_TIMEOUT)
    return 2;
  if (status != WAIT_OBJECT_0)
    return -1;
  int result = input->result;
  if (result == 1) {
    *frame = input->frame;
    input->frame = NULL;
    SetEvent(input->empty);
  }
  return result;
}

void native_host_input_stop(NativeHostInput *input) {
  if (input->thread) {
    SetEvent(input->stop);
    /* Cancellation can race with entry into fread or its next OS read. */
    while (WaitForSingleObject(input->thread, 0) == WAIT_TIMEOUT) {
      CancelSynchronousIo(input->thread);
      if (WaitForSingleObject(input->thread, 10) != WAIT_TIMEOUT)
        break;
    }
    CloseHandle(input->thread);
  }
  if (input->frame)
    input->discard_frame(input->frame);
  if (input->empty) CloseHandle(input->empty);
  if (input->ready) CloseHandle(input->ready);
  if (input->stop) CloseHandle(input->stop);
  free(input);
}
