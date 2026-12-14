//! Host integration seams for the desktop client.
//!
//! Views never spawn processes or assume a desktop environment. Opening a file,
//! a folder, or a release-notes link uses the platform's desktop handler.
//! This module also owns daemon launch and download path preflight.

use gpui_kit::{App, Bounds, Pixels, Size, WindowBounds};
use std::io;
use std::path::Path;
#[cfg(not(windows))]
use std::path::PathBuf;
use std::process::{Command, Stdio};

#[cfg(target_os = "linux")]
mod storage;
#[cfg(target_os = "linux")]
pub(crate) use storage::read_storage;

#[cfg(windows)]
mod storage_windows;
#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub(crate) use storage_windows::read_storage;
#[cfg(windows)]
pub(crate) use windows::{
    daemon_executable_candidates, default_download_directory, open_path, reveal_download,
};

pub(crate) fn main_window_geometry(
    cx: &App,
    preferred_size: Size<Pixels>,
    minimum_size: Size<Pixels>,
) -> (WindowBounds, Size<Pixels>) {
    if cfg!(windows) {
        // Start with native maximization. Give the restored window room for its
        // frame even when display scaling makes the work area smaller than our
        // preferred size.
        let restore_size = cx.primary_display().map_or(preferred_size, |display| {
            preferred_size.min(&display.visible_bounds().size.map(|length| length * 0.9))
        });
        let restore_bounds = Bounds::centered(None, restore_size, cx);
        (
            WindowBounds::Maximized(restore_bounds),
            minimum_size.min(&restore_size),
        )
    } else {
        (
            WindowBounds::Windowed(Bounds::centered(None, preferred_size, cx)),
            minimum_size,
        )
    }
}

pub(crate) fn prepare_command_output() {
    #[cfg(windows)]
    windows::attach_parent_console();
}

#[cfg(not(any(target_os = "linux", windows)))]
pub(crate) fn read_storage() -> Vec<crate::model::StorageVolume> {
    Vec::new()
}

#[cfg(not(windows))]
pub(crate) fn default_download_directory() -> PathBuf {
    std::env::var_os("HOME")
        .map(|home| PathBuf::from(home).join("Downloads"))
        .unwrap_or_else(|| PathBuf::from("Downloads"))
}

/// Check the daemon wire format before sending a path.
pub(crate) fn validate_download_path(path: &Path) -> Result<(), String> {
    let text = path
        .to_str()
        .ok_or_else(|| "The download path must be valid UTF-8.".to_string())?;
    if text.len() >= crate::ipc::MAX_PATH_LEN {
        return Err("The download path is too long.".into());
    }
    if text.contains('\0') {
        return Err("The download path contains an invalid character.".into());
    }
    #[cfg(windows)]
    windows::validate_path_form(text)?;
    Ok(())
}

pub(crate) fn validate_download_directory(path: &Path) -> Result<(), String> {
    validate_download_path(path)?;
    // Keep the Unix settings check for existing deployments. On Windows the
    // daemon admits or rejects the destination against its own physical root.
    #[cfg(not(windows))]
    {
        use std::fs;

        if !path.is_absolute() {
            return Err("The default download directory must be an absolute path.".into());
        }
        let home = std::env::var_os("HOME").ok_or_else(|| {
            "HOME is not set; cannot validate the download directory.".to_string()
        })?;
        let home = fs::canonicalize(home)
            .map_err(|error| format!("Could not resolve the home directory: {error}"))?;
        fs::create_dir_all(path)
            .map_err(|error| format!("Could not create download directory: {error}"))?;
        let resolved = fs::canonicalize(path)
            .map_err(|error| format!("Could not resolve download directory: {error}"))?;
        if !resolved.starts_with(home) {
            return Err(
                "The default download directory must be inside your home directory.".into(),
            );
        }
    }
    Ok(())
}

#[cfg(not(windows))]
pub(crate) fn daemon_executable_candidates() -> Vec<PathBuf> {
    let mut candidates = Vec::new();
    candidates.extend(std::env::var_os("CDM_BINARY").map(PathBuf::from));
    if let Ok(executable) = std::env::current_exe() {
        candidates.push(executable.with_file_name("cdm"));
    }
    if let Ok(cwd) = std::env::current_dir() {
        candidates.push(cwd.join("cdm"));
        candidates.push(cwd.join("build/cdm"));
    }
    candidates.push(PathBuf::from("cdm"));
    candidates
}

pub(crate) fn launch_daemon(executable: &Path) -> io::Result<()> {
    let mut command = Command::new(executable);
    command
        .arg("daemon")
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    #[cfg(windows)]
    windows::detach_daemon(&mut command);
    command.spawn().map(drop)
}

pub(crate) fn daemon_endpoint_missing(error: &crate::ipc::IpcError) -> bool {
    let crate::ipc::IpcError::Io(error) = error else {
        return false;
    };
    error.kind() == io::ErrorKind::NotFound
        || (cfg!(unix) && error.kind() == io::ErrorKind::ConnectionRefused)
}

/// Compositor protocol backing the current window, for startup diagnostics.
///
/// GPUI already resolves the backend; this only names it so a blurry-text
/// report can be tied to Wayland, X11, or a platform-native window.
pub(crate) fn display_backend() -> &'static str {
    #[cfg(target_os = "linux")]
    {
        if std::env::var_os("WAYLAND_DISPLAY").is_some() {
            "wayland"
        } else if std::env::var_os("DISPLAY").is_some() {
            "x11"
        } else {
            "headless"
        }
    }
    #[cfg(not(target_os = "linux"))]
    {
        "native"
    }
}

/// Open a filesystem path with the desktop's default handler.
#[cfg(any(target_os = "linux", target_os = "macos"))]
pub(crate) fn open_path(path: &str) -> bool {
    !path.is_empty() && spawn(path_opener(), path)
}

/// Select a completed download in the desktop file manager, or open its folder.
#[cfg(target_os = "linux")]
pub(crate) fn reveal_download(path: &Path) -> bool {
    if !path.is_absolute() || !path.is_file() {
        return false;
    }
    let Some(folder) = path.parent() else {
        return false;
    };
    let uri = file_uri(path);
    let items = format!("['{uri}']");
    let show_items = desktop_command("gdbus")
        .args([
            "call",
            "--session",
            "--timeout=2",
            "--dest",
            "org.freedesktop.FileManager1",
            "--object-path",
            "/org/freedesktop/FileManager1",
            "--method",
            "org.freedesktop.FileManager1.ShowItems",
            &items,
            "''",
        ])
        .status();
    let selected = match show_items {
        Ok(status) => status.success(),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => desktop_command("dbus-send")
            .args([
                "--session",
                "--print-reply",
                "--reply-timeout=2000",
                "--dest=org.freedesktop.FileManager1",
                "/org/freedesktop/FileManager1",
                "org.freedesktop.FileManager1.ShowItems",
                &format!("array:string:{uri}"),
                "string:",
            ])
            .status()
            .is_ok_and(|status| status.success()),
        Err(_) => false,
    };
    selected
        || desktop_command("xdg-open")
            .arg(folder)
            .status()
            .is_ok_and(|status| status.success())
        || desktop_command("gio")
            .arg("open")
            .arg(folder)
            .status()
            .is_ok_and(|status| status.success())
}

#[cfg(target_os = "linux")]
fn file_uri(path: &Path) -> String {
    use std::{fmt::Write as _, os::unix::ffi::OsStrExt as _};

    let mut uri = String::from("file://");
    for &byte in path.as_os_str().as_bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'/' | b'-' | b'.' | b'_' | b'~') {
            uri.push(char::from(byte));
        } else {
            write!(uri, "%{byte:02X}").expect("writing to a String cannot fail");
        }
    }
    uri
}

#[cfg(target_os = "linux")]
fn desktop_command(program: &str) -> Command {
    let mut command = Command::new(program);
    command
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    // Host tools must use host libraries and desktop registrations from an AppImage.
    if let Some(appdir) = std::env::var_os("APPDIR").filter(|path| !path.is_empty()) {
        for key in [
            "PATH",
            "LD_LIBRARY_PATH",
            "XDG_DATA_DIRS",
            "GIO_EXTRA_MODULES",
        ] {
            if let Some(value) = std::env::var_os(key) {
                let host_paths = std::env::split_paths(&value)
                    .filter(|path| !path.starts_with(&appdir))
                    .collect::<Vec<_>>();
                if host_paths.is_empty() {
                    command.env_remove(key);
                } else if let Ok(paths) = std::env::join_paths(host_paths) {
                    command.env(key, paths);
                }
            }
        }
    }
    command
}

#[cfg(target_os = "macos")]
pub(crate) fn reveal_download(path: &Path) -> bool {
    path.is_absolute()
        && path.is_file()
        && Command::new("open")
            .arg("-R")
            .arg(path)
            .status()
            .is_ok_and(|status| status.success())
}

#[cfg(not(any(target_os = "linux", target_os = "macos", windows)))]
pub(crate) fn reveal_download(_path: &Path) -> bool {
    false
}

/// Open an HTTP(S) URL in the user's browser. Other schemes are ignored.
#[cfg(any(target_os = "linux", target_os = "macos"))]
pub(crate) fn open_url(url: &str) {
    if is_web_url(url) {
        let _ = spawn(path_opener(), url);
    }
}

#[cfg(windows)]
pub(crate) fn open_url(url: &str) {
    if is_web_url(url) {
        windows::shell_open(url.as_ref());
    }
}

#[cfg_attr(
    not(any(target_os = "linux", target_os = "macos", windows)),
    allow(dead_code)
)]
fn is_web_url(url: &str) -> bool {
    url.starts_with("https://") || url.starts_with("http://")
}

/// Non-Linux/macOS targets have no desktop opener yet; the UI still renders,
/// but the external action is inert until the port supplies its own backend.
#[cfg(not(any(target_os = "linux", target_os = "macos", windows)))]
pub(crate) fn open_path(_path: &str) -> bool {
    false
}

/// Non-Linux/macOS targets have no desktop opener yet; see [`open_path`].
#[cfg(not(any(target_os = "linux", target_os = "macos", windows)))]
pub(crate) fn open_url(_url: &str) {}

#[cfg(target_os = "linux")]
fn path_opener() -> &'static str {
    "xdg-open"
}

#[cfg(target_os = "macos")]
fn path_opener() -> &'static str {
    "open"
}

#[cfg(any(target_os = "linux", target_os = "macos"))]
fn spawn(opener: &str, target: &str) -> bool {
    Command::new(opener)
        .arg(target)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .is_ok()
}

/// Tell the native host that the GPUI native window exists. The descriptor is
/// intentionally inherited only for this one-byte handshake.
#[cfg(unix)]
pub(crate) fn report_browser_ready() {
    let Some(value) = std::env::var_os("CDM_BROWSER_READY_FD") else {
        return;
    };
    let valid = value
        .to_str()
        .and_then(|text| text.parse::<i32>().ok())
        .is_some_and(|fd| (3..=1024).contains(&fd));
    if valid {
        let fd = value.to_str().unwrap().parse::<i32>().unwrap();
        let marker = b'R';
        unsafe {
            libc::write(fd, (&marker as *const u8).cast(), 1);
            libc::close(fd);
        }
    }
    unsafe { std::env::remove_var("CDM_BROWSER_READY_FD") };
}

#[cfg(windows)]
pub(crate) fn report_browser_ready() {
    use std::sync::Once;
    use windows_sys::Win32::Foundation::{
        CloseHandle, GetHandleInformation, HANDLE, HANDLE_FLAG_INHERIT,
    };
    use windows_sys::Win32::System::Threading::SetEvent;

    static REPORT: Once = Once::new();
    REPORT.call_once(|| {
        let Some(raw) = std::env::var("CDM_BROWSER_READY_HANDLE")
            .ok()
            .and_then(|value| value.parse::<usize>().ok())
            .filter(|value| *value != 0 && *value != usize::MAX)
        else {
            return;
        };
        let handle = raw as HANDLE;
        let mut flags = 0;
        // The launcher supplies a real, inheritable event in the child's handle table.
        unsafe {
            if GetHandleInformation(handle, &mut flags) != 0
                && flags & HANDLE_FLAG_INHERIT != 0
                && SetEvent(handle) != 0
            {
                CloseHandle(handle);
            }
        }
    });
}

#[cfg(not(any(unix, windows)))]
pub(crate) fn report_browser_ready() {}

#[cfg(test)]
pub(crate) fn test_download_directory() -> &'static str {
    if cfg!(windows) {
        r"C:\Downloads"
    } else {
        "/downloads"
    }
}

#[cfg(test)]
mod tests {
    use super::is_web_url;

    #[test]
    fn daemon_autostart_requires_an_absent_endpoint() {
        use super::{daemon_endpoint_missing, io};
        use crate::ipc::IpcError;

        assert!(daemon_endpoint_missing(
            &io::Error::from(io::ErrorKind::NotFound).into()
        ));
        assert!(!daemon_endpoint_missing(
            &io::Error::from(io::ErrorKind::PermissionDenied).into()
        ));
        assert!(!daemon_endpoint_missing(
            &io::Error::from(io::ErrorKind::TimedOut).into()
        ));
        assert!(!daemon_endpoint_missing(&IpcError::Protocol(
            "version mismatch".into()
        )));
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn file_uri_escapes_file_manager_arguments() {
        use std::{ffi::OsStr, os::unix::ffi::OsStrExt as _, path::Path};

        let path = Path::new(OsStr::from_bytes(b"/tmp/a b,#'[%]\xc3\xa9\xff"));
        assert_eq!(
            super::file_uri(path),
            "file:///tmp/a%20b%2C%23%27%5B%25%5D%C3%A9%FF"
        );
    }

    #[test]
    fn url_scheme_guard_accepts_only_http() {
        assert!(is_web_url("https://example.com/releases"));
        assert!(is_web_url("http://127.0.0.1/file"));
        assert!(!is_web_url("file:///etc/passwd"));
        assert!(!is_web_url("javascript:alert(1)"));
    }
}
