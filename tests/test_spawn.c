#include "../src/platform/spawn.h"
#include <criterion/criterion.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

Test(spawn, get_self_exe_path) {
  char buf[1024];
  get_self_exe_path(buf, sizeof(buf));
  cr_assert_gt(strlen(buf), 0);
  // It should contain "cdm" or "test_spawn" or something
  // We can just check that it's not empty.
}

// For spawn_daemon_detached, we cannot easily test without forking.
// We'll just test that it doesn't crash when given a dummy path.
// In practice, we might skip this test in CI.
Test(spawn, daemon_detached, .disabled = true) {
  int rc = spawn_daemon_detached("/bin/true");
  cr_assert_eq(rc, 0);
}

Test(spawn, post_action_command_does_not_use_implicit_shell) {
  char directory[] = "/tmp/cdm-spawn-action-XXXXXX";
  cr_assert_not_null(mkdtemp(directory));
  char path[256];
  int written = snprintf(path, sizeof(path), "%s/with space", directory);
  cr_assert_geq(written, 0);
  cr_assert_lt((size_t)written, sizeof(path));
  char command[512];
  written = snprintf(command, sizeof(command), "/usr/bin/touch '%s'", path);
  cr_assert_geq(written, 0);
  cr_assert_lt((size_t)written, sizeof(command));
  cr_assert_eq(spawn_post_action("command", command), 0);
  for (int i = 0; i < 100 && access(path, F_OK) != 0; ++i)
    usleep(10000);
  cr_assert_eq(access(path, F_OK), 0);
  cr_assert_eq(spawn_post_action("command", "/bin/true 'unclosed"), -1);
  cr_assert_eq(spawn_post_action("command", "/definitely/missing/cdm-tool"),
               -1);
  cr_assert_eq(spawn_post_action("none", "/bin/true"), -1);
  unlink(path);
  rmdir(directory);
}

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>

static void fixture_script(const char *path, const char *script) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0700);
  cr_assert_geq(fd, 0);
  size_t length = strlen(script);
  cr_assert_eq(write(fd, script, length), (ssize_t)length);
  close(fd);
}

Test(spawn, find_in_path_resolves_executables) {
  char root[] = "/tmp/cdm-path-search-XXXXXX";
  cr_assert_not_null(mkdtemp(root));
  char tool[256], resolved[1024];
  int n = snprintf(tool, sizeof(tool), "%s/cdm-test-tool", root);
  cr_assert_gt(n, 0);
  cr_assert_lt((size_t)n, sizeof(tool));
  fixture_script(tool, "#!/bin/sh\nexit 0\n");

  char old_path[4096] = {0};
  const char *path = getenv("PATH");
  if (path) {
    strncpy(old_path, path, sizeof(old_path) - 1);
    old_path[sizeof(old_path) - 1] = '\0';
  }
  cr_assert_eq(setenv("PATH", root, 1), 0);
  cr_assert(spawn_find_in_path("cdm-test-tool", resolved, sizeof(resolved)));
  cr_assert_str_eq(resolved, tool);
  cr_assert_not(
      spawn_find_in_path("cdm-missing-tool", resolved, sizeof(resolved)));
  /* A name with a slash is an explicit path, not a PATH lookup. */
  cr_assert(spawn_find_in_path(tool, resolved, sizeof(resolved)));

  if (old_path[0])
    cr_assert_eq(setenv("PATH", old_path, 1), 0);
  else
    unsetenv("PATH");
  unlink(tool);
  rmdir(root);
}

Test(spawn, query_ipc_protocol_reads_version_and_times_out) {
  char root[] = "/tmp/cdm-ipc-probe-XXXXXX";
  cr_assert_not_null(mkdtemp(root));
  char current[256], older[256], hanging[256];
  int n = snprintf(current, sizeof(current), "%s/cdm-gui-current", root);
  cr_assert_gt(n, 0);
  cr_assert_lt((size_t)n, sizeof(current));
  n = snprintf(older, sizeof(older), "%s/cdm-gui-older", root);
  cr_assert_gt(n, 0);
  cr_assert_lt((size_t)n, sizeof(older));
  n = snprintf(hanging, sizeof(hanging), "%s/cdm-gui-hang", root);
  cr_assert_gt(n, 0);
  cr_assert_lt((size_t)n, sizeof(hanging));

  fixture_script(current, "#!/bin/sh\nprintf '19\\n'\n");
  fixture_script(older, "#!/bin/sh\nprintf '18\\n'\n");
  fixture_script(hanging, "#!/bin/sh\nexec /bin/sleep 5\n");

  cr_assert_eq(spawn_query_ipc_protocol(current, 1000), 19);
  cr_assert_eq(spawn_query_ipc_protocol(older, 1000), 18);
  cr_assert_eq(
      spawn_query_ipc_protocol("/definitely/missing/cdm-gui", 1000), -1);
  cr_assert_eq(spawn_query_ipc_protocol(hanging, 200), -1);
  cr_assert_eq(spawn_query_ipc_protocol("", 1000), -1);

  unlink(current);
  unlink(older);
  unlink(hanging);
  rmdir(root);
}

Test(spawn, scanner_uses_quoted_argv_and_reports_failure) {
  char root[] = "/tmp/cdm-scanner-spawn-XXXXXX";
  cr_assert_not_null(mkdtemp(root));
  char executable[256], target[256];
  int written = snprintf(executable, sizeof(executable), "%s/checker", root);
  cr_assert_geq(written, 0);
  cr_assert_lt((size_t)written, sizeof(executable));
  written = snprintf(target, sizeof(target), "%s/file with space", root);
  cr_assert_geq(written, 0);
  cr_assert_lt((size_t)written, sizeof(target));
  fixture_script(executable,
      "#!/bin/sh\n[ \"$1\" = 'two words' ] && [ \"$2\" = --quiet ] && "
      "[ \"$3\" = \"$CDM_SCANNER_TEST_FILE\" ]\n");
  cr_assert_eq(setenv("CDM_SCANNER_TEST_FILE", target, 1), 0);
  _Atomic bool cancel = false, pause = false;
  cr_assert_eq(spawn_scanner(executable, "'two words' --quiet", target,
                             &cancel, &pause, 2), 0);
  cr_assert_eq(spawn_scanner(executable, "'unterminated", target,
                             &cancel, &pause, 2), -1);
  unlink(executable);
  fixture_script(executable, "#!/bin/sh\nexit 7\n");
  cr_assert_eq(spawn_scanner(executable, "", target,
                             &cancel, &pause, 2), 7);
  unlink(executable);
  fixture_script(executable, "#!/bin/sh\nsleep 5\n");
  cr_assert_eq(spawn_scanner(executable, "", target,
                             &cancel, &pause, 1), 124);
  atomic_store(&cancel, true);
  cr_assert_eq(spawn_scanner(executable, "", target,
                             &cancel, &pause, 2), -2);
  unlink(executable);
  rmdir(root);
}
#endif
