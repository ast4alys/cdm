// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_FILE_IO_H
#define PLATFORM_FILE_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#include <windows.h>
typedef struct WindowsDownloadFile *FileHandle;

/* One event per writer with one outstanding positional write at a time. */
HANDLE file_write_event_create(void);
void file_write_event_close(HANDLE event);
int file_pwrite_with_event(FileHandle file, const void *buf, size_t n,
                           uint64_t offset, HANDLE event);
#define INVALID_FILE_HANDLE NULL

/* Identity returned when a Windows download exclusively creates its output. */
typedef struct {
  uint64_t volume;
  unsigned char id[16];
} FileIdentity;

/* Create one subfolder under a validated download directory. */
bool file_download_create_subfolder(const char *base_path, const char *name);
/* Capture the identity at exclusive creation. Use it for later job mutations. */
int file_download_reserve(const char *path, uint64_t size, FileIdentity *identity);
FileHandle file_download_open_owned(const char *path, const FileIdentity *identity);
FILE *file_download_read_owned(const char *path, const FileIdentity *identity,
                              uint64_t *size);
int file_download_resize_owned(const char *path, uint64_t size,
                               const FileIdentity *identity);
int file_download_reset_owned(const char *path, uint64_t size,
                              const FileIdentity *identity);
bool file_download_flush(FileHandle file);
bool file_download_handle_size(FileHandle file, uint64_t *size);
bool file_download_disk_full(void);

/* On failure, GetLastError distinguishes missing paths from open errors. */
bool file_download_size(const char *path, uint64_t *size);
bool file_download_size_owned(const char *path, const FileIdentity *identity,
                              uint64_t *size);
/* Hold an output and its parents stable while an external reader scans it. */
FileHandle file_download_guard_output(const char *path, const FileIdentity *expected,
                                      FileIdentity *actual);
int file_download_quarantine(const char *path, const FileIdentity *identity,
                             char *out, size_t out_size);
/* Roll back the move if commit fails. -2 means the move could not be undone. */
int file_download_quarantine_commit(const char *path, const FileIdentity *identity,
                                    char *out, size_t out_size,
                                    bool (*commit)(const char *, void *), void *context);
#else
typedef int FileHandle;
#define INVALID_FILE_HANDLE (-1)
typedef struct {
  uint64_t device;
  uint64_t inode;
} FileIdentity;
bool file_handle_identity(FileHandle file, FileIdentity *identity);
#endif

/* 1 for the expected file, 0 for a missing path, -1 for other failures. */
int file_download_owned_status(const char *path, const FileIdentity *identity,
                               uint64_t *size);
int file_download_remove_owned(const char *path, const FileIdentity *identity);
/* Same-directory atomic rename that refuses to replace a destination. */
int file_download_move_owned(const char *from, const char *to,
                             const FileIdentity *identity);
bool file_download_partial_path(const char *dest, uint32_t id, char *out,
                                size_t capacity);

/**
 * Open an existing file for writing.
 *
 * The file must have been created previously (e.g. by file_preallocate).
 */
FileHandle file_open_rw(const char *path);

/**
 * Write `n` bytes from `buf` at the exact byte `offset`.
 *
 * Returns 0 after writing the entire buffer, or -1 on error. A failed write
 * may leave a partial result that callers must not checkpoint.
 */
int file_pwrite(FileHandle fd, const void *buf, size_t n, uint64_t offset);
bool file_handle_flush(FileHandle file);
bool file_handle_size(FileHandle file, uint64_t *size);
bool file_handle_resize(FileHandle file, uint64_t size);
/* Extend the file, reserving storage where supported. */
bool file_handle_preallocate(FileHandle file, uint64_t size);
uint64_t file_handle_allocated_size(FileHandle file);

/* Private scratch beside a download destination, or in the temp directory
 * when destination is NULL. Closing the stream removes its backing file. */
FILE *file_open_scratch(const char *destination);
const void *file_map_readonly(FILE *file, size_t size);
void file_unmap_readonly(const void *data, size_t size);

/**
 * Create a new file and pre‑allocate it to `total_size` bytes.
 *
 * Creates a sparse file on supporting filesystems. Fails if the path
 * already exists (O_EXCL / CREATE_NEW semantics).
 *
 * @return 0 on success, -1 on failure, -2 if the destination path already
 * exists (non-retryable retrying will never succeed since O_EXCL always refuses
 * it)
 */
int file_preallocate(const char *path, uint64_t total_size);
/**
 * Resize a zero-length file previously claimed for a queued download.
 * Windows queue callers should use file_download_resize_owned to check the
 * reservation's identity during the resize.
 */
int file_preallocate_reserved(const char *path, uint64_t total_size);

/**
 * Get the current size of a file.
 *
 * @return Size in bytes, or 0 if the file cannot be stat’ed.
 */
uint64_t file_get_size(const char *path);

/** Close a file handle. */
void file_close(FileHandle fd);

/** Move a downloaded file to the OS trash. A missing file is already handled. */
bool file_trash(const char *path);
/** Remove a UTF-8 file path. Returns 0 on success, or -1 and sets errno. */
int file_remove(const char *path);

/** Open a UTF-8 path using stdio. */
FILE *file_fopen(const char *path, const char *mode);
/** Rename a UTF-8 path. On Windows the destination must not exist. */
int file_rename(const char *from, const char *to);

bool file_stdin_is_terminal(void);
bool file_path_exists(const char *path);

/** Resolve an existing file to an absolute UTF-8 path. */
bool file_resolve_existing(const char *path, char *out, size_t out_size);
/** Make a path absolute without resolving or following its final component. */
bool file_absolute_path(const char *path, char *out, size_t out_size);

/** Read a nonempty regular file without following the final link. */
char *file_read_bounded(const char *path, size_t limit);
char *file_read_bounded_sized(const char *path, size_t limit, size_t *length);

/** Publish bytes through an exclusively created sibling temporary file. */
bool file_write_replace(const char *path, const void *data, size_t length);

/** Serialize to the same temporary file used by file_write_replace. */
bool file_write_replace_stream(const char *path, bool (*writer)(FILE *, void *),
                               void *context);
/** Give the writer a private sibling path and publish it without replacing a
 * destination. Returns 0 on success, -2 on collision, or -1 on other errors. */
int file_write_new_path(const char *path, bool (*writer)(const char *, void *),
                        void *context);

/** Create a directory and any missing parent directories. */
int file_ensure_directory(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_FILE_IO_H */
