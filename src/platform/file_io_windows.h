// SPDX-License-Identifier: MIT
#ifndef CDM_FILE_IO_WINDOWS_H
#define CDM_FILE_IO_WINDOWS_H

#include <stdbool.h>
#include <wchar.h>

/* Caller frees the result. */
wchar_t *file_wide_path(const char *path);
bool file_download_destination_allowed(const char *root, const char *path);
bool file_download_directory_allowed(const char *root, const char *path);

#endif
