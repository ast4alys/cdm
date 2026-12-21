#include "../src/platform/file_io.h"
#include <criterion/criterion.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

#define PREALLOC_FILE "/tmp/test_file_io_preallocate.tmp"
#define MISSING_FILE "/tmp/test_file_io_missing.tmp"
#define ZERO_FILE "/tmp/test_file_io_zero.tmp"

TestSuite(file_io);

static int allocation_error;
static unsigned write_faults;
int __real_posix_fallocate(int fd, off_t offset, off_t size);
int __wrap_posix_fallocate(int fd, off_t offset, off_t size) {
  return allocation_error ? allocation_error : __real_posix_fallocate(fd, offset, size);
}

ssize_t __real_pwrite(int fd, const void *data, size_t size, off_t offset);
ssize_t __wrap_pwrite(int fd, const void *data, size_t size, off_t offset) {
  if (write_faults == 2) {
    write_faults--;
    errno = EINTR;
    return -1;
  }
  if (write_faults == 1) {
    write_faults--;
    size /= 2;
  }
  return __real_pwrite(fd, data, size, offset);
}

Test(file_io, preallocate_and_pwrite) {
  unlink(PREALLOC_FILE);
  int ret = file_preallocate(PREALLOC_FILE, 1024);
  cr_assert_eq(ret, 0);

  FileHandle fd = file_open_rw(PREALLOC_FILE);
  cr_assert_neq(fd, INVALID_FILE_HANDLE);

  char data[] = "Hello world";
  ret = file_pwrite(fd, data, sizeof(data) - 1, 500);
  cr_assert_eq(ret, 0);

  uint64_t size = file_get_size(PREALLOC_FILE);
  cr_assert_eq(size, 1024);

  file_close(fd);
  unlink(PREALLOC_FILE);
}

Test(file_io, open_rw_fails_if_not_exists) {
  unlink(MISSING_FILE);
  FileHandle fd = file_open_rw(MISSING_FILE);
  cr_assert_eq(fd, INVALID_FILE_HANDLE);
}

Test(file_io, preallocate_zero_size) {
  unlink(ZERO_FILE);
  int ret = file_preallocate(ZERO_FILE, 0);
  cr_assert_eq(ret, 0);
  uint64_t size = file_get_size(ZERO_FILE);
  cr_assert_eq(size, 0);
  unlink(ZERO_FILE);
}

Test(file_io, ensure_directory_creates_missing_parents) {
  char root[128];
  char nested[160];
  snprintf(root, sizeof(root), "/tmp/cdm_file_io_%ld", (long)getpid());
  snprintf(nested, sizeof(nested), "%s/one/two", root);
  rmdir(nested);
  rmdir("/tmp/cdm_file_io_unused");
  rmdir(root);

  cr_assert_eq(file_ensure_directory(nested), 0);
  cr_assert_eq(access(nested, F_OK), 0);

  rmdir(nested);
  {
    char parent[144];
    snprintf(parent, sizeof(parent), "%s/one", root);
    rmdir(parent);
  }
  rmdir(root);
}

#include "../src/platform/thread.h"
#include <stdlib.h>

Test(file_io, unsupported_allocation_still_extends_file) {
  char path[] = "/tmp/cdm-fallocate-XXXXXX";
  FileHandle file = mkstemp(path);
  cr_assert_geq(file, 0);
  allocation_error = EOPNOTSUPP;
  cr_assert(file_handle_preallocate(file, 1024 * 1024));
  cr_assert_eq(file_get_size(path), 1024 * 1024);
  allocation_error = ENOSPC;
  cr_assert(!file_handle_preallocate(file, 2 * 1024 * 1024));
  cr_assert_eq(errno, ENOSPC);
  cr_assert_eq(file_get_size(path), 1024 * 1024);
  file_close(file);
  unlink(path);
}

Test(file_io, positional_write_retries_interruption_and_short_write) {
  char path[] = "/tmp/cdm-pwrite-XXXXXX";
  FileHandle file = mkstemp(path);
  cr_assert_geq(file, 0);
  const char expected[] = "positional bytes";
  const off_t offset = 1234;
  write_faults = 2;
  cr_assert_eq(file_pwrite(file, expected, sizeof(expected), offset), 0);
  char actual[sizeof(expected)];
  cr_assert_eq(pread(file, actual, sizeof(actual), offset), sizeof(actual));
  cr_assert_eq(memcmp(actual, expected, sizeof(actual)), 0);
  cr_assert_eq(lseek(file, 0, SEEK_CUR), 0);
  file_close(file);
  unlink(path);
}

typedef struct {
  FileHandle file;
  uint64_t offset;
  char value;
} PositionalWrite;

static int write_disjoint_block(void *context) {
  const PositionalWrite *write = context;
  char block[8192];
  memset(block, write->value, sizeof(block));
  for (uint64_t index = 0; index < 16; index++)
    if (file_pwrite(write->file, block, sizeof(block),
                    write->offset + index * sizeof(block)) != 0)
      return -1;
  return 0;
}

Test(file_io, concurrent_writes_share_a_descriptor) {
  char path[] = "/tmp/cdm-positional-XXXXXX";
  int reservation = mkstemp(path);
  cr_assert_geq(reservation, 0);
  cr_assert_eq(close(reservation), 0);
  cr_assert_eq(file_preallocate_reserved(path, 262144), 0);
  FileHandle file = file_open_rw(path);
  cr_assert_neq(file, INVALID_FILE_HANDLE);
  PositionalWrite writes[] = {{file, 0, 'a'}, {file, 131072, 'b'}};
  dm_thread_t threads[2];
  for (int i = 0; i < 2; i++)
    cr_assert_eq(dm_thread_create(&threads[i], write_disjoint_block, &writes[i]), 0);
  for (int i = 0; i < 2; i++) {
    int result = -1;
    cr_assert_eq(dm_thread_join(&threads[i], &result), 0);
    cr_assert_eq(result, 0);
  }
  cr_assert(file_handle_flush(file));
  file_close(file);
  FILE *stream = fopen(path, "rb");
  cr_assert_not_null(stream);
  char block[8192], expected[8192];
  for (int i = 0; i < 32; i++) {
    memset(expected, i < 16 ? 'a' : 'b', sizeof(expected));
    cr_assert_eq(fread(block, 1, sizeof(block), stream), sizeof(block));
    cr_assert_eq(memcmp(block, expected, sizeof(block)), 0);
  }
  fclose(stream);
  unlink(path);
}
