#include "../src/utils/path.h"
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char test_dir[128];

static void setup(void) {
  strcpy(test_dir, "/tmp/cdm_path_XXXXXX");
  cr_assert_not_null(mkdtemp(test_dir));
}

static void teardown(void) {
  char path[256];
  const char *names[] = {"report.txt", "report(1).txt", "report(2).txt",
                         "report(3).txt", "archive.tar.gz", "README",
                         "missing.apk", "missing(1).apk"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    snprintf(path, sizeof(path), "%s/%s", test_dir, names[i]);
    unlink(path);
  }
  rmdir(test_dir);
}

static void create_file(const char *path) {
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  fclose(file);
}

TestSuite(path, .init = setup, .fini = teardown);

Test(path, keeps_unused_path) {
  char input[256];
  char output[256];
  snprintf(input, sizeof(input), "%s/report.txt", test_dir);
  cr_assert(path_make_unique(input, output, sizeof(output)));
  cr_assert_str_eq(output, input);
}

Test(path, adds_suffix_before_extension) {
  char input[256];
  char output[256];
  snprintf(input, sizeof(input), "%s/report.txt", test_dir);
  create_file(input);

  cr_assert(path_make_unique(input, output, sizeof(output)));
  char expected[256];
  snprintf(expected, sizeof(expected), "%s/report(1).txt", test_dir);
  cr_assert_str_eq(output, expected);
}

Test(path, increments_existing_suffixes) {
  char input[256];
  char occupied[256];
  snprintf(input, sizeof(input), "%s/report.txt", test_dir);
  snprintf(occupied, sizeof(occupied), "%s/report(1).txt", test_dir);
  create_file(input);
  create_file(occupied);

  char output[256];
  cr_assert(path_make_unique(input, output, sizeof(output)));
  char expected[256];
  snprintf(expected, sizeof(expected), "%s/report(2).txt", test_dir);
  cr_assert_str_eq(output, expected);

  create_file(output);
  cr_assert(path_make_unique(input, output, sizeof(output)));
  snprintf(expected, sizeof(expected), "%s/report(3).txt", test_dir);
  cr_assert_str_eq(output, expected);
}

Test(path, adds_suffix_to_extensionless_file) {
  char input[256];
  char output[256];
  snprintf(input, sizeof(input), "%s/README", test_dir);
  create_file(input);

  cr_assert(path_make_unique(input, output, sizeof(output)));
  char expected[256];
  snprintf(expected, sizeof(expected), "%s/README(1)", test_dir);
  cr_assert_str_eq(output, expected);
}

Test(path, keeps_compound_archive_extension) {
  char input[256];
  char output[256];
  char expected[256];
  snprintf(input, sizeof(input), "%s/archive.tar.gz", test_dir);
  create_file(input);
  cr_assert(path_make_unique(input, output, sizeof(output)));
  snprintf(expected, sizeof(expected), "%s/archive(1).tar.gz", test_dir);
  cr_assert_str_eq(output, expected);
}

Test(path, deleted_file_frees_its_name) {
  char input[256];
  char output[256];
  snprintf(input, sizeof(input), "%s/report.txt", test_dir);
  create_file(input);
  cr_assert_eq(unlink(input), 0);
  cr_assert(path_make_unique(input, output, sizeof(output)));
  cr_assert_str_eq(output, input);
}

Test(path, dangling_symlink_occupies_its_name) {
  char input[256];
  char output[256];
  char expected[256];
  snprintf(input, sizeof(input), "%s/missing.apk", test_dir);
  cr_assert_eq(symlink("nonexistent-target", input), 0);
  cr_assert(path_make_unique(input, output, sizeof(output)));
  snprintf(expected, sizeof(expected), "%s/missing(1).apk", test_dir);
  cr_assert_str_eq(output, expected);
}

Test(path, parses_content_disposition_filenames) {
  struct {
    const char *header;
    const char *expected;
  } cases[] = {
      {"attachment; filename=report.txt", "report.txt"},
      {"Content-Disposition: attachment; filename=\"quarter; one.txt\"",
       "quarter; one.txt"},
      {"attachment; filename=plain.txt; filename*=UTF-8''caf%C3%A9.txt",
       "caf\xC3\xA9.txt"},
      {"attachment; filename=\" DM Book.pdf \"", "DM Book.pdf"},
      {"attachment; FILENAME*=Utf-8''%20DM%20Book.pdf%20", "DM Book.pdf"},
      {"inline; filename*=UTF-8'en'%E2%82%AC-rates.csv",
       "\xE2\x82\xAC-rates.csv"},
      {"attachment; filename*=UTF-8''bad%GG; filename=fallback.txt",
       "fallback.txt"},
      {"attachment; filename*=UTF-8''bad%C3%28; filename=fallback.txt",
       "fallback.txt"},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    char name[128];
    cr_assert(path_filename_from_disposition(cases[i].header, name,
                                             sizeof(name)),
              "case %zu", i);
    cr_assert_str_eq(name, cases[i].expected);
  }
}

Test(path, rejects_unsafe_content_disposition_filenames) {
  const char *headers[] = {
      "attachment; filename=../../secret", "attachment; filename=\\evil.txt",
      "attachment; filename=two..dots", "attachment; filename*=UTF-8''%2Fetc",
      "attachment; filename*=UTF-8''bad%00name", "attachment; filename=\"\"",
  };
  for (size_t i = 0; i < sizeof(headers) / sizeof(headers[0]); i++) {
    char name[128] = "unchanged";
    cr_assert(!path_filename_from_disposition(headers[i], name, sizeof(name)),
              "case %zu", i);
    cr_assert_eq(name[0], '\0');
  }
}

Test(path, decodes_safe_url_filename_escapes_once) {
  struct {
    const char *url;
    const char *expected;
  } cases[] = {
      {"https://example.test/report%20one.txt?token=abc", "report one.txt"},
      {"https://example.test/caf%C3%A9.txt#section", "caf\xC3\xA9.txt"},
      {"https://example.test/a%2Fb.txt", "a%2Fb.txt"},
      {"https://example.test/a%5Cb.txt", "a%5Cb.txt"},
      {"https://example.test/%2e%2e", "%2e%2e"},
      {"https://example.test/a%ZZb.txt", "a%ZZb.txt"},
      {"https://example.test/a%2520b.txt", "a%20b.txt"},
      {"https://example.test/file.txt?path=/wrong#fragment", "file.txt"},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    char name[128];
    path_filename_from_url(cases[i].url, name, sizeof(name));
    cr_assert_str_eq(name, cases[i].expected, "case %zu", i);
  }
}
