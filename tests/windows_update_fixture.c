// SPDX-License-Identifier: MIT
#include "ipc_protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv) {
  if (argc == 2 && wcscmp(argv[1], L"--ipc-version") == 0) {
    printf("%u\n", (unsigned)IPC_PROTOCOL_VERSION);
    return 0;
  }

  const wchar_t *key;
  if (argc == 3 && wcscmp(argv[1], L"/quiet") == 0 &&
      wcscmp(argv[2], L"/norestart") == 0)
    key = L"CDM_TEST_SETUP_LAUNCHED";
  else if (argc == 1)
    key = L"CDM_TEST_DESKTOP_REOPENED";
  else
    return 2;

  const wchar_t *path = _wgetenv(key);
  FILE *file = path ? _wfopen(path, L"wb") : NULL;
  if (!file)
    return 1;
  return fclose(file) == 0 ? 0 : 1;
}
