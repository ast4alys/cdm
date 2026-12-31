// SPDX-License-Identifier: MIT
#pragma once
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Give GIO a private home trash on the same filesystem as the download. */
static void isolate_trash(const char *dir) {
  cr_assert_eq(setenv("HOME", dir, 1), 0);
  cr_assert_eq(setenv("XDG_DATA_HOME", dir, 1), 0);
}

static void check_trashed_file(const char *dir, const char *name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/Trash/files/%s", dir, name);
  cr_assert_eq(unlink(path), 0);
  snprintf(path, sizeof(path), "%s/Trash/info/%s.trashinfo", dir, name);
  cr_assert_eq(unlink(path), 0);
}

static void clean_trash(const char *dir) {
  char path[512];
  const char *subdirs[] = {"Trash/files", "Trash/info", "Trash"};
  for (size_t i = 0; i < 3; ++i) {
    snprintf(path, sizeof(path), "%s/%s", dir, subdirs[i]);
    cr_assert_eq(rmdir(path), 0);
  }
}
