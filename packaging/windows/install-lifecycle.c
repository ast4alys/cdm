// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <msiquery.h>
#include <stdbool.h>
#include <stdlib.h>
#include <wchar.h>

#include "../../src/platform/browser_registration_windows.h"
#include "../../src/platform/daemon_autostart.h"
#include "../../src/platform/ipc_transport_windows.h"

#define PATH_CAP 4096
#define INSTALL_DIRECTORY L"CdmInstallFolder"

static bool join_path(const wchar_t *directory, const wchar_t *name, wchar_t *path) {
  size_t length = wcslen(directory);
  if (length < 3 || directory[1] != L':' || directory[2] != L'\\')
    return false;
  return swprintf(path, PATH_CAP, L"%ls%ls%ls", directory,
                  directory[length - 1] == L'\\' ? L"" : L"\\", name) >= 0;
}

static bool can_replace(const wchar_t *path) {
  /* A mapped executable image prevents a write open. DELETE access also
   * detects handles that would block replacement of an unmapped file. */
  HANDLE file = CreateFileW(path, GENERIC_WRITE | DELETE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return GetLastError() == ERROR_FILE_NOT_FOUND;
  CloseHandle(file);
  return true;
}

static bool files_available(const wchar_t *directory) {
  wchar_t path[PATH_CAP];
  if (!join_path(directory, L"*", path))
    return false;
  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW(path, &entry);
  if (search == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
  }

  bool ok = true;
  do {
    const wchar_t *extension = wcsrchr(entry.cFileName, L'.');
    if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && extension &&
        (!_wcsicmp(extension, L".exe") || !_wcsicmp(extension, L".dll")))
      ok = join_path(directory, entry.cFileName, path) && can_replace(path);
  } while (ok && FindNextFileW(search, &entry));
  ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
  FindClose(search);
  return ok;
}

static int quiesce(const wchar_t *directory, bool *requested) {
  wchar_t executable[PATH_CAP];
  if (!join_path(directory, L"cdm.exe", executable) ||
      !ipc_win_stop_installed_daemon(executable, 10000, requested))
    return 1;
  return files_available(directory) ? 0 : 1;
}

static int cleanup(const wchar_t *directory) {
  wchar_t executable[PATH_CAP], host[PATH_CAP];
  if (!join_path(directory, L"cdm.exe", executable) ||
      !join_path(directory, L"cdm_native_host.exe", host))
    return 1;
  int login = daemon_autostart_windows_remove_install(executable);
  int browsers = browser_registration_windows_remove_install(host);
  return login || browsers;
}

static int message(MSIHANDLE install, INSTALLMESSAGE type, const wchar_t *text) {
  MSIHANDLE record = MsiCreateRecord(1);
  if (!record)
    return 0;
  MsiRecordSetStringW(record, 0, L"[1]");
  MsiRecordSetStringW(record, 1, text);
  int answer = MsiProcessMessage(install, type, record);
  MsiCloseHandle(record);
  return answer;
}

__declspec(dllexport) UINT WINAPI CdmQuiesce(MSIHANDLE install) {
  wchar_t directory[PATH_CAP];
  DWORD length = _countof(directory);
  if (MsiGetTargetPathW(install, INSTALL_DIRECTORY, directory, &length) != ERROR_SUCCESS)
    return ERROR_INSTALL_FAILURE;
  bool requested = false;
  while (quiesce(directory, &requested)) {
    int answer = message(install, INSTALLMESSAGE_USER | MB_RETRYCANCEL | MB_ICONWARNING,
        requested
          ? L"Setup is waiting for cdm to stop or release its files. Close any cdm windows "
            L"and browsers using cdm, then choose Retry. If you cancel, reopen cdm from "
            L"Start once setup closes and choose Resume for interrupted downloads."
          : L"Setup could not release the installed cdm files. Close any cdm windows "
            L"and browsers using cdm, then choose Retry or Cancel.");
    if (answer != IDRETRY)
      return answer == IDCANCEL ? ERROR_INSTALL_USEREXIT : ERROR_INSTALL_FAILURE;
  }
  return requested ? MsiSetPropertyW(install, L"CdmShutdownRequested", L"1") : ERROR_SUCCESS;
}

__declspec(dllexport) UINT WINAPI CdmCheckFiles(MSIHANDLE install) {
  wchar_t directory[PATH_CAP];
  DWORD length = _countof(directory);
  if (MsiGetPropertyW(install, L"CustomActionData", directory, &length) != ERROR_SUCCESS)
    return ERROR_INSTALL_FAILURE;
  while (!files_available(directory)) {
    int answer = message(install, INSTALLMESSAGE_USER | MB_RETRYCANCEL | MB_ICONWARNING,
        L"An app is using the installed cdm files. Close cdm and any browser using it, "
        L"then choose Retry. Keep them closed until setup finishes.");
    if (answer != IDRETRY)
      return answer == IDCANCEL ? ERROR_INSTALL_USEREXIT : ERROR_INSTALL_FAILURE;
  }
  return ERROR_SUCCESS;
}

__declspec(dllexport) UINT WINAPI CdmUninstallCommit(MSIHANDLE install) {
  wchar_t directory[PATH_CAP], executable[PATH_CAP];
  DWORD length = _countof(directory);
  if (MsiGetPropertyW(install, L"CustomActionData", directory, &length) != ERROR_SUCCESS ||
      !join_path(directory, L"cdm.exe", executable))
    return ERROR_SUCCESS;

  /* MSI can keep a file when another product still owns the component. */
  DWORD attributes = GetFileAttributesW(executable);
  DWORD error = GetLastError();
  if (attributes != INVALID_FILE_ATTRIBUTES ||
      (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND))
    message(install, INSTALLMESSAGE_WARNING,
            L"Windows Installer kept the cdm executable. Its login and browser registrations "
            L"were left in place.");
  else if (cleanup(directory))
    message(install, INSTALLMESSAGE_WARNING,
            L"Windows could not remove all cdm login or browser registrations.");
  return ERROR_SUCCESS;
}

__declspec(dllexport) UINT WINAPI CdmRollbackNotice(MSIHANDLE install) {
  message(install, INSTALLMESSAGE_WARNING | MB_OK,
          L"Setup stopped cdm. When setup closes, reopen cdm from Start and choose "
          L"Resume for interrupted downloads.");
  return ERROR_SUCCESS;
}

__declspec(dllexport) UINT WINAPI CdmPublishDisplayVersion(MSIHANDLE install) {
  wchar_t data[96], key_path[128];
  DWORD length = _countof(data);
  if (MsiGetPropertyW(install, L"CustomActionData", data, &length) != ERROR_SUCCESS ||
      length < 40 || data[0] != L'{' || data[37] != L'}' || data[38] != L'|' ||
      wcsspn(data + 1, L"0123456789ABCDEFabcdef-") != 36)
    return ERROR_INSTALL_FAILURE;
  data[38] = L'\0';
  const wchar_t *version = data + 39;
  if (swprintf(key_path, _countof(key_path),
               L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\%ls", data) < 0)
    return ERROR_INSTALL_FAILURE;

  HKEY key;
  LSTATUS result = RegOpenKeyExW(HKEY_CURRENT_USER, key_path, 0,
                                 KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
  if (result == ERROR_SUCCESS) {
    wchar_t upgrade_code[64];
    DWORD bytes = sizeof(upgrade_code);
    result = RegGetValueW(key, NULL, L"BundleUpgradeCode", RRF_RT_REG_MULTI_SZ,
                          NULL, upgrade_code, &bytes);
    if (result == ERROR_SUCCESS &&
        !_wcsicmp(upgrade_code, L"{2C443C61-223A-4865-8615-99BF7850E40F}"))
      result = RegSetValueExW(key, L"DisplayVersion", 0, REG_SZ, (const BYTE *)version,
                              (DWORD)((wcslen(version) + 1) * sizeof(wchar_t)));
    else
      result = ERROR_INVALID_DATA;
    RegCloseKey(key);
  }
  if (result != ERROR_SUCCESS)
    message(install, INSTALLMESSAGE_WARNING, L"Windows could not set the cdm display version.");
  return result == ERROR_SUCCESS ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
}

#ifdef CDM_ENABLE_TEST_FAILPOINTS
__declspec(dllexport) UINT WINAPI CdmTestFailAfterInstallFiles(MSIHANDLE install) {
  message(install, INSTALLMESSAGE_ERROR, L"Forced upgrade rollback for the cdm test fixture.");
  return ERROR_INSTALL_FAILURE;
}

__declspec(dllexport) int WINAPI CdmTestQuiesce(const wchar_t *directory) {
  bool requested = false;
  return quiesce(directory, &requested);
}

__declspec(dllexport) int WINAPI CdmTestCleanup(const wchar_t *directory) {
  return cleanup(directory);
}
#endif
