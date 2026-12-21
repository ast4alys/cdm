// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <msi.h>
#include <shellapi.h>
#include <stdlib.h>
#include <strsafe.h>
#include <wchar.h>
#include <wctype.h>

#include <BootstrapperEngine.h>
#include <BootstrapperApplication.h>
#include <BAFunctions.h>

namespace {
enum Control {
    license_accept, license_next, license_back, install_dir, space_text,
    destination_next, tasks_next, remove_data, launch, finish, browser_setup,
    control_count,
};

constexpr LPCWSTR control_names[] = {
    L"CdmLicenseAccepted", L"CdmLicenseNext", L"CdmLicenseBack", L"CdmInstallDir", L"CdmSpace",
    L"CdmDestinationNext", L"CdmTasksNext", L"CdmRemoveData",
    L"CdmLaunch", L"CdmFinishInstall", L"CdmBrowserSetup",
};
static_assert(_countof(control_names) == control_count);

struct Wizard {
    PFN_BOOTSTRAPPER_ENGINE_PROC engine;
    void *engine_context;
    HWND controls[control_count];
};

Wizard wizard;

bool get_string(LPCWSTR name, WCHAR (&value)[MAX_PATH]) {
    BAENGINE_GETVARIABLESTRING_ARGS args = {sizeof(args), name};
    BAENGINE_GETVARIABLESTRING_RESULTS result = {sizeof(result), value, _countof(value)};
    return SUCCEEDED(wizard.engine(BOOTSTRAPPER_ENGINE_MESSAGE_GETVARIABLESTRING,
                                   &args, &result, wizard.engine_context)) && *value;
}

LONGLONG get_number(LPCWSTR name) {
    BAENGINE_GETVARIABLENUMERIC_ARGS args = {sizeof(args), name};
    BAENGINE_GETVARIABLENUMERIC_RESULTS result = {sizeof(result), 0};
    wizard.engine(BOOTSTRAPPER_ENGINE_MESSAGE_GETVARIABLENUMERIC,
                  &args, &result, wizard.engine_context);
    return result.llValue;
}

void set_number(LPCWSTR name, LONGLONG value) {
    BAENGINE_SETVARIABLENUMERIC_ARGS args = {sizeof(args), name, value};
    BAENGINE_SETVARIABLENUMERIC_RESULTS result = {sizeof(result)};
    wizard.engine(BOOTSTRAPPER_ENGINE_MESSAGE_SETVARIABLENUMERIC,
                  &args, &result, wizard.engine_context);
}

// WixStdBA owns the visibility and execution of these named buttons. Keep its
// handlers while preventing the buttons from appearing in the wrong step.
LRESULT CALLBACK restrict_bundle_button(HWND button, UINT message, WPARAM wparam, LPARAM lparam,
                                        UINT_PTR id, DWORD_PTR install_button) {
    if (message == WM_WINDOWPOSCHANGING || message == BM_CLICK) {
        const bool allowed = install_button ? get_number(L"CdmWizardReview") != 0
            : get_number(L"WixBundleCommandLineAction") != BOOTSTRAPPER_ACTION_UNINSTALL;
        if (!allowed) {
            if (message == BM_CLICK)
                return 0;
            auto &position = *reinterpret_cast<WINDOWPOS *>(lparam);
            if (position.flags & SWP_SHOWWINDOW)
                position.flags = (position.flags & ~SWP_SHOWWINDOW) | SWP_HIDEWINDOW;
        }
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(button, restrict_bundle_button, id);
    }
    return DefSubclassProc(button, message, wparam, lparam);
}

LRESULT CALLBACK display_license(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                 UINT_PTR id, DWORD_PTR) {
    switch (message) {
    case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
        if (GetFocus() == window)
            DestroyCaret();
        return 0;
    case WM_SETFOCUS: {
        const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
        DestroyCaret();
        return result;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(window, display_license, id);
        break;
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

BOOL CALLBACK find_license_control(HWND window, LPARAM) {
    WCHAR class_name[32];
    if (GetClassNameW(window, class_name, _countof(class_name)) &&
        !_wcsnicmp(class_name, L"RichEdit", 8)) {
        SetWindowSubclass(window, display_license, 0, 0);
        return FALSE;
    }
    return TRUE;
}

bool checked(Control control) {
    return SendMessageW(wizard.controls[control], BM_GETCHECK, 0, 0) == BST_CHECKED;
}

void read_field(Control control, WCHAR (&text)[MAX_PATH]) {
    HWND field = wizard.controls[control];
    if (GetWindowTextLengthW(field) >= static_cast<int>(_countof(text))) {
        *text = L'\0';
        return;
    }
    GetWindowTextW(field, text, _countof(text));
}

bool valid_segment(LPCWSTR text, size_t length) {
    if (!length || text[length - 1] == L'.' || text[length - 1] == L' ' ||
        wcscspn(text, L"<>:\"/\\|?*\r\n\t[]") < length)
        return false;

    const size_t base = wcscspn(text, L".\\");
    if (base == 3 && (!_wcsnicmp(text, L"CON", 3) || !_wcsnicmp(text, L"PRN", 3) ||
                      !_wcsnicmp(text, L"AUX", 3) || !_wcsnicmp(text, L"NUL", 3)))
        return false;
    return base != 4 || !iswdigit(text[3]) ||
           (_wcsnicmp(text, L"COM", 3) && _wcsnicmp(text, L"LPT", 3));
}

bool empty_directory(LPCWSTR path) {
    WCHAR query[MAX_PATH];
    if (FAILED(StringCchPrintfW(query, _countof(query), L"%ls\\*", path)))
        return false;

    WIN32_FIND_DATAW item;
    HANDLE scan = FindFirstFileW(query, &item);
    if (scan == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool empty = true;
    do {
        empty = !wcscmp(item.cFileName, L".") || !wcscmp(item.cFileName, L"..");
    } while (empty && FindNextFileW(scan, &item));
    empty = empty && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(scan);
    return empty;
}

bool is_default_destination(LPCWSTR path) {
    WCHAR value[MAX_PATH];
    BAENGINE_FORMATSTRING_ARGS args = {sizeof(args), L"[CdmDefaultInstallDir]"};
    BAENGINE_FORMATSTRING_RESULTS result = {sizeof(result), value, _countof(value)};
    return SUCCEEDED(wizard.engine(BOOTSTRAPPER_ENGINE_MESSAGE_FORMATSTRING,
                                   &args, &result, wizard.engine_context)) && !_wcsicmp(path, value);
}

LPCWSTR inspect_destination(WCHAR (&path)[MAX_PATH], ULONGLONG &available) {
    LPCWSTR invalid = L"Choose a dedicated folder on a local NTFS drive.";
    if (wcslen(path) < 4 || !iswalpha(path[0]) || path[1] != L':' || path[2] != L'\\')
        return invalid;

    size_t length = wcslen(path);
    if (path[length - 1] == L'\\')
        path[--length] = L'\0';
    if (length >= MAX_PATH - 64)
        return L"Choose a shorter installation path.";
    for (LPCWSTR segment = path + 3; *segment;) {
        size_t segment_length = wcscspn(segment, L"\\");
        if (!valid_segment(segment, segment_length))
            return invalid;
        segment += segment_length;
        if (*segment)
            ++segment;
    }
    if (length <= 3 || path[length - 1] == L'\\')
        return invalid;

    WCHAR registered[MAX_PATH] = {};
    bool installed = get_number(L"CdmHasInstall") != 0;
    if (installed) {
        if (!get_string(L"CdmInstallDir", registered))
            return L"Setup could not locate the installed copy of CDM.";
        size_t registered_length = wcslen(registered);
        if (registered[registered_length - 1] == L'\\')
            registered[registered_length - 1] = L'\0';
        if (_wcsicmp(path, registered))
            return L"Upgrades use the folder where CDM is already installed.";
    }

    WCHAR ancestor[MAX_PATH];
    StringCchCopyW(ancestor, _countof(ancestor), path);
    DWORD attributes = GetFileAttributesW(ancestor);
    if (!installed && attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) && !is_default_destination(path) && !empty_directory(path))
        return L"Choose a new or empty folder for CDM.";
    while (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err != ERROR_PATH_NOT_FOUND && err != ERROR_FILE_NOT_FOUND)
            return L"Windows cannot access that folder.";
        WCHAR *slash = wcsrchr(ancestor, L'\\');
        if (!slash || (slash == ancestor + 2 && !slash[1]))
            return invalid;
        slash[slash == ancestor + 2 ? 1 : 0] = L'\0';
        attributes = GetFileAttributesW(ancestor);
    }

    WCHAR volume[MAX_PATH], filesystem[32];
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        !GetVolumePathNameW(ancestor, volume, _countof(volume)) ||
        GetDriveTypeW(volume) != DRIVE_FIXED ||
        !GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr,
                               filesystem, _countof(filesystem)) || _wcsicmp(filesystem, L"NTFS"))
        return invalid;

    ULARGE_INTEGER free_bytes;
    if (!GetDiskFreeSpaceExW(ancestor, &free_bytes, nullptr, nullptr))
        return L"Windows could not read the free space for this location.";
    available = free_bytes.QuadPart;
    return nullptr;
}

bool update_space() {
    if (!wizard.controls[space_text])
        return true;
    WCHAR path[MAX_PATH] = {}, text[256];
    read_field(install_dir, path);
    ULONGLONG available = 0;
    LPCWSTR error = inspect_destination(path, available);
    const auto required = static_cast<ULONGLONG>(get_number(L"CdmEstimatedSizeKiB")) * 1024;
    constexpr double mib = 1024. * 1024.;
    if (error) {
        StringCchPrintfW(text, _countof(text), L"%ls\r\nRequired disk space: %.1f MB", error,
                         static_cast<double>(required) / mib);
    } else {
        StringCchPrintfW(text, _countof(text), L"Required: %.1f MB   Available: %.1f MB%ls",
                         static_cast<double>(required) / mib, static_cast<double>(available) / mib,
                         available < required ? L"\r\nFree more space or choose another drive." : L"");
    }
    SetWindowTextW(wizard.controls[space_text], text);
    return !error && available >= required;
}

bool open_installed(HWND parent, LPCWSTR relative) {
    WCHAR directory[MAX_PATH], target[MAX_PATH];
    DWORD size = sizeof(directory);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\org.cdm",
                     L"InstallLocation", RRF_RT_REG_SZ, nullptr, directory, &size) == ERROR_SUCCESS &&
        SUCCEEDED(StringCchPrintfW(target, _countof(target), L"%ls\\%ls", directory, relative)) &&
        reinterpret_cast<INT_PTR>(ShellExecuteW(parent, L"open", target, nullptr, directory,
                                                SW_SHOWNORMAL)) > 32)
        return true;
    MessageBoxW(parent, L"Windows could not open the installed file. You can close setup and try again from Start.",
                L"Core Download Manager Setup", MB_OK | MB_ICONWARNING);
    return false;
}

void on_command(const BA_FUNCTIONS_ONTHEMECONTROLWMCOMMAND_ARGS &args,
                BA_FUNCTIONS_ONTHEMECONTROLWMCOMMAND_RESULTS &result) {
    if (args.wId < BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID)
        return;
    const auto control = args.wId - BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID;
    if (control == install_dir && HIWORD(args.wParam) == EN_CHANGE)
        update_space();
    if (HIWORD(args.wParam) != BN_CLICKED)
        return;

    HWND parent = GetAncestor(args.hWnd, GA_ROOT);
    switch (control) {
    case license_next:
        if (!checked(license_accept)) {
            MessageBoxW(parent, L"Accept the license terms to continue.", L"License", MB_OK | MB_ICONINFORMATION);
            result.fProcessed = TRUE;
        }
        break;
    case license_back:
        set_number(L"CdmWizardReview", 0);
        break;
    case destination_next:
        if (!update_space()) {
            SetFocus(wizard.controls[install_dir]);
            result.fProcessed = TRUE;
        }
        break;
    case tasks_next:
        set_number(L"CdmWizardReview", 1);
        break;
    case remove_data:
        set_number(L"CdmRemoveData", checked(remove_data));
        break;
    case finish:
        if (checked(launch) && !open_installed(parent, L"cdm-gui.exe"))
            result.fProcessed = TRUE;
        break;
    case browser_setup:
        open_installed(parent, L"browser\\setup.html");
        result.fProcessed = TRUE;
        break;
    }
}

HRESULT WINAPI wizard_proc(BA_FUNCTIONS_MESSAGE message, const LPVOID args, LPVOID results, LPVOID) {
    switch (message) {
    case BA_FUNCTIONS_MESSAGE_ONTHEMELOADED:
        // WixStdBA handles its reserved EulaRichedit control before forwarding the load callback.
        EnumChildWindows(static_cast<BA_FUNCTIONS_ONTHEMELOADED_ARGS *>(args)->hWnd,
                         find_license_control, 0);
        return S_OK;
    case BA_FUNCTIONS_MESSAGE_ONTHEMECONTROLLOADING: {
        const auto &control = *static_cast<BA_FUNCTIONS_ONTHEMECONTROLLOADING_ARGS *>(args);
        for (WORD i = 0; control.wzName && i < control_count; ++i) {
            if (!wcscmp(control.wzName, control_names[i])) {
                auto &result = *static_cast<BA_FUNCTIONS_ONTHEMECONTROLLOADING_RESULTS *>(results);
                result.wId = BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID + i;
                result.fProcessed = TRUE;
                break;
            }
        }
        return S_OK;
    }
    case BA_FUNCTIONS_MESSAGE_ONTHEMECONTROLLOADED: {
        const auto &control = *static_cast<BA_FUNCTIONS_ONTHEMECONTROLLOADED_ARGS *>(args);
        if (control.wzName && !wcscmp(control.wzName, L"InstallButton"))
            SetWindowSubclass(control.hWnd, restrict_bundle_button, 0, 1);
        if (control.wzName && !wcscmp(control.wzName, L"RepairButton"))
            SetWindowSubclass(control.hWnd, restrict_bundle_button, 0, 0);
        if (control.wId >= BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID &&
            control.wId < BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID + control_count)
            wizard.controls[control.wId - BAFUNCTIONS_FIRST_ASSIGN_CONTROL_ID] = control.hWnd;
        return S_OK;
    }
    case BA_FUNCTIONS_MESSAGE_ONTHEMECONTROLWMCOMMAND:
        on_command(*static_cast<BA_FUNCTIONS_ONTHEMECONTROLWMCOMMAND_ARGS *>(args),
                   *static_cast<BA_FUNCTIONS_ONTHEMECONTROLWMCOMMAND_RESULTS *>(results));
        return S_OK;
    default:
        return E_NOTIMPL;
    }
}
} // namespace

extern "C" __declspec(dllexport) HRESULT WINAPI BAFunctionsCreate(
    const BA_FUNCTIONS_CREATE_ARGS *args, BA_FUNCTIONS_CREATE_RESULTS *result) {
    wizard = {};
    wizard.engine = args->pBootstrapperCreateArgs->pfnBootstrapperEngineProc;
    wizard.engine_context = args->pBootstrapperCreateArgs->pvBootstrapperEngineProcContext;
    result->pfnBAFunctionsProc = wizard_proc;
    result->pvBAFunctionsProcContext = nullptr;
    return S_OK;
}
