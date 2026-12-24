use super::windows_path::has_drive_root;
use std::ffi::OsStr;
use std::os::windows::{ffi::OsStrExt as _, process::CommandExt as _};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::ptr::{null, null_mut};

use windows_sys::Win32::Foundation::{INVALID_HANDLE_VALUE, RPC_E_CHANGED_MODE};
use windows_sys::Win32::System::Com::{
    COINIT_APARTMENTTHREADED, COINIT_DISABLE_OLE1DDE, CoInitializeEx, CoUninitialize,
};
use windows_sys::Win32::System::Console::{
    ATTACH_PARENT_PROCESS, AttachConsole, GetStdHandle, STD_ERROR_HANDLE, STD_OUTPUT_HANDLE,
};
use windows_sys::Win32::System::Threading::{CREATE_NEW_PROCESS_GROUP, DETACHED_PROCESS};
use windows_sys::Win32::UI::Shell::{
    ILFree, SHOpenFolderAndSelectItems, SHParseDisplayName, ShellExecuteW,
};
use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

pub(super) fn attach_parent_console() {
    // Command-line probes may already have redirected output. Desktop launches
    // never call this, so they stay independent of the parent console.
    unsafe {
        let has_output = [STD_OUTPUT_HANDLE, STD_ERROR_HANDLE]
            .into_iter()
            .any(|kind| {
                let handle = GetStdHandle(kind);
                !handle.is_null() && handle != INVALID_HANDLE_VALUE
            });
        if !has_output {
            AttachConsole(ATTACH_PARENT_PROCESS);
        }
    }
}

pub(crate) fn default_download_directory() -> PathBuf {
    download_directory(
        std::env::var_os("DOWNLOADMGR_ROOT").as_deref(),
        std::env::var_os("USERPROFILE").as_deref(),
    )
}

fn download_directory(root: Option<&OsStr>, profile: Option<&OsStr>) -> PathBuf {
    normalized_env_path(root)
        .or_else(|| {
            let downloads = normalized_env_path(profile)?.join("Downloads");
            super::validate_download_path(&downloads).ok()?;
            Some(downloads)
        })
        .unwrap_or_default()
}

fn normalized_env_path(value: Option<&OsStr>) -> Option<PathBuf> {
    let value = value?.to_str()?;
    if !has_drive_root(value) {
        return None;
    }
    // Match paths.c: normalize separators and retain the separator on a drive root.
    let mut path = value.replace('/', "\\");
    let length = path.trim_end_matches('\\').len().max(3);
    path.truncate(length);
    (path.len() < crate::ipc::MAX_PATH_LEN).then(|| PathBuf::from(path))
}

pub(crate) fn daemon_executable_candidates() -> Vec<PathBuf> {
    executable_candidates(
        std::env::var_os("CDM_BINARY").map(PathBuf::from),
        std::env::current_exe().ok(),
    )
}

fn executable_candidates(explicit: Option<PathBuf>, current: Option<PathBuf>) -> Vec<PathBuf> {
    let mut candidates: Vec<_> = explicit
        .into_iter()
        .filter(|path| path.is_absolute())
        .collect();
    if let Some(current) = current.filter(|path| path.is_absolute()) {
        let sibling = current.with_file_name("cdm.exe");
        if !candidates.contains(&sibling) {
            candidates.push(sibling);
        }
    }
    candidates
}

pub(super) fn detach_daemon(command: &mut Command) {
    command.creation_flags(DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP);
}

fn wide_string(text: &OsStr) -> Option<Vec<u16>> {
    let mut wide: Vec<_> = text.encode_wide().collect();
    if wide.is_empty() || wide.contains(&0) {
        return None;
    }
    wide.push(0);
    Some(wide)
}

struct ShellApartment {
    uninitialize: bool,
}

impl ShellApartment {
    fn enter() -> Option<Self> {
        // Initialize COM for this calling thread, including background file selection.
        let result = unsafe {
            CoInitializeEx(
                null(),
                (COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) as u32,
            )
        };
        (result >= 0 || result == RPC_E_CHANGED_MODE).then_some(Self {
            uninitialize: result >= 0,
        })
    }
}

impl Drop for ShellApartment {
    fn drop(&mut self) {
        if self.uninitialize {
            // Every successful CoInitializeEx call owns a reference on this thread.
            unsafe { CoUninitialize() };
        }
    }
}

pub(super) fn shell_open(item: &OsStr) -> bool {
    let Some(item) = wide_string(item) else {
        return false;
    };
    let Some(_apartment) = ShellApartment::enter() else {
        return false;
    };
    // ShellExecuteW takes the item separately from any arguments.
    unsafe {
        ShellExecuteW(
            null_mut(),
            windows_sys::core::w!("open"),
            item.as_ptr(),
            null(),
            null(),
            SW_SHOWNORMAL,
        ) as isize
            > 32
    }
}

pub(crate) fn open_path(path: &str) -> bool {
    let path = Path::new(path);
    path.is_absolute() && path.exists() && shell_open(path.as_os_str())
}

pub(crate) fn reveal_download(path: &Path) -> bool {
    if !path.is_absolute() {
        return false;
    }
    if path.is_file() && select_item(path) {
        return true;
    }
    path.parent()
        .is_some_and(|folder| folder.is_dir() && shell_open(folder.as_os_str()))
}

fn select_item(path: &Path) -> bool {
    let Some(item) = wide_string(path.as_os_str()) else {
        return false;
    };
    let Some(_apartment) = ShellApartment::enter() else {
        return false;
    };
    let mut id = null_mut();
    // With zero child IDs, the absolute PIDL identifies the item to select.
    unsafe {
        if SHParseDisplayName(item.as_ptr(), null_mut(), &mut id, 0, null_mut()) < 0 || id.is_null()
        {
            return false;
        }
        let selected = SHOpenFolderAndSelectItems(id, 0, null(), 0) >= 0;
        ILFree(id);
        selected
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn windows_defaults_use_profile_and_override_without_home() {
        let profile = Some(OsStr::new(r"C:\Users\测试"));
        assert_eq!(
            download_directory(None, profile),
            Path::new(r"C:\Users\测试\Downloads")
        );
        assert_eq!(
            download_directory(Some(OsStr::new("D:/传输/")), profile),
            Path::new(r"D:\传输"),
        );
        assert_eq!(
            download_directory(Some(OsStr::new("D:relative")), profile),
            Path::new(r"C:\Users\测试\Downloads"),
        );
        assert!(download_directory(None, None).as_os_str().is_empty());
    }

    #[test]
    fn windows_download_paths_validate_form_and_utf8_wire_length() {
        use crate::platform::validate_download_directory as validate;

        assert!(validate(Path::new(r"C:\用户\新下载")).is_ok());
        assert!(validate(Path::new("D:/下载/")).is_ok());
        for path in [
            r"\rooted",
            r"C:relative",
            r"\\host\share",
            r"\\?\C:\device",
            r"C:\..\outside",
            r"C:\file:stream",
        ] {
            assert!(validate(Path::new(path)).is_err(), "{path}");
        }
        let component = "界".repeat(170);
        let maximum = format!(r"C:\{component}\{component}");
        assert_eq!(maximum.len(), crate::ipc::MAX_PATH_LEN);
        assert!(validate(Path::new(&maximum[..maximum.len() - '界'.len_utf8()])).is_ok());
        assert_eq!(
            validate(Path::new(&maximum)).unwrap_err(),
            "The download path is too long."
        );
    }

    #[test]
    fn windows_daemon_candidates_prefer_the_absolute_override() {
        let gui = PathBuf::from(r"C:\Program Files\管理器\cdm-gui.exe");
        let sibling = gui.with_file_name("cdm.exe");
        assert_eq!(
            executable_candidates(Some(PathBuf::from(r".\cdm.exe")), Some(gui.clone())).as_slice(),
            std::slice::from_ref(&sibling),
        );
        let explicit = PathBuf::from(r"D:\cdm override\cdm.exe");
        assert_eq!(
            executable_candidates(Some(explicit.clone()), Some(gui)),
            [explicit, sibling],
        );
        assert!(executable_candidates(Some(PathBuf::from("cdm.exe")), None).is_empty());
    }

    #[test]
    fn windows_daemon_candidates_exclude_a_working_directory_decoy() {
        const PROBE: &str = "CDM_TEST_DAEMON_CANDIDATE_PROBE";
        let current = std::env::current_exe().unwrap();
        if std::env::var_os(PROBE).is_some() {
            assert!(Path::new("cdm.exe").is_file());
            assert_eq!(
                daemon_executable_candidates(),
                [current.with_file_name("cdm.exe")]
            );
            return;
        }
        let folder = std::env::temp_dir().join(format!("cdm-decoy-{}", std::process::id()));
        std::fs::create_dir(&folder).unwrap();
        let decoy = folder.join("cdm.exe");
        std::fs::write(&decoy, b"working directory decoy").unwrap();
        let result = Command::new(current)
            .args([
                "windows_daemon_candidates_exclude_a_working_directory_decoy",
                "--nocapture",
            ])
            .current_dir(&folder)
            .env("CDM_BINARY", "cdm.exe")
            .env(PROBE, "1")
            .output();
        std::fs::remove_file(decoy).unwrap();
        std::fs::remove_dir(folder).unwrap();
        let output = result.unwrap();
        assert!(output.status.success(), "{output:?}");
    }
}

/// Resolve the Windows monitor hosting the invoking foreground window, then
/// fall back to the pointer if Explorer has already released foreground focus.
pub(super) fn invoking_display_id() -> Option<gpui_kit::DisplayId> {
    use windows_sys::Win32::Foundation::POINT;
    use windows_sys::Win32::Graphics::Gdi::{
        MONITOR_DEFAULTTONULL, MonitorFromPoint, MonitorFromWindow,
    };
    use windows_sys::Win32::UI::WindowsAndMessaging::{GetCursorPos, GetForegroundWindow};

    // GPUI represents a Windows DisplayId with the same HMONITOR handle.
    unsafe {
        let foreground = GetForegroundWindow();
        let mut monitor = if foreground.is_null() {
            std::ptr::null_mut()
        } else {
            MonitorFromWindow(foreground, MONITOR_DEFAULTTONULL)
        };
        if monitor.is_null() {
            let mut cursor = POINT::default();
            if GetCursorPos(&mut cursor) != 0 {
                monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL);
            }
        }
        (!monitor.is_null()).then(|| gpui_kit::DisplayId::new(monitor as u64))
    }
}
