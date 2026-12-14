// SPDX-License-Identifier: MIT

#ifndef PLATFORM_NATIVE_HOST_IO_WINDOWS_H
#define PLATFORM_NATIVE_HOST_IO_WINDOWS_H

typedef struct NativeHostInput NativeHostInput;

/* Enable binary stdio and start a reader with a single pending frame.
 * read_frame returns 1 for a frame, 0 for EOF, or -1 for an error. */
NativeHostInput *native_host_input_start(int (*read_frame)(char **),
                                         void (*discard_frame)(char *));

/* 1 transfers a frame to the caller, 0 is EOF, -1 is an error, 2 is idle. */
int native_host_input_wait(NativeHostInput *input, unsigned int timeout_ms,
                           char **frame);

/* Cancel pending stdin I/O, join the reader, and discard any pending frame. */
void native_host_input_stop(NativeHostInput *input);

#endif
