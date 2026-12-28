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
#[cfg(any(windows, test))]
mod windows_path;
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
    let bounds = cx.primary_display().map_or_else(
        || Bounds::centered(None, preferred_size, cx),
        |display| window_bounds_in_work_area(display.visible_bounds(), preferred_size),
    );
    (
        WindowBounds::Windowed(bounds),
        minimum_size.min(&bounds.size),
    )
}

pub(crate) fn main_window_titlebar() -> gpui_kit::TitlebarOptions {
    gpui_kit::TitlebarOptions {
        title: Some("CDM".into()),
        // GPUI Kit supplies the caption and Win32 hit regions on Windows.
        appears_transparent: cfg!(windows),
        ..Default::default()
    }
}

pub(crate) fn preferred_window_decorations(cx: &App, tiling: bool) -> gpui_kit::WindowDecorations {
    #[cfg(target_os = "linux")]
    {
        let desktop = std::env::var("XDG_CURRENT_DESKTOP").unwrap_or_default();
        linux_window_decorations(cx.compositor_name(), &desktop, tiling)
    }
    #[cfg(not(target_os = "linux"))]
    {
        let _ = (cx, tiling);
        gpui_kit::WindowDecorations::Server
    }
}

#[cfg(target_os = "linux")]
fn linux_window_decorations(
    compositor: &str,
    desktop: &str,
    tiling: bool,
) -> gpui_kit::WindowDecorations {
    use gpui_kit::WindowDecorations;

    // Mutter needs the client to draw the frame on native Wayland windows.
    if !tiling && compositor == "Wayland" && desktop.to_ascii_lowercase().contains("gnome") {
        WindowDecorations::Client
    } else {
        WindowDecorations::Server
    }
}

pub(crate) fn supports_negotiated_client_decorations() -> bool {
    cfg!(target_os = "linux")
}

fn has_linux_client_frame(window: &gpui_kit::Window) -> bool {
    supports_negotiated_client_decorations()
        && matches!(
            window.window_decorations(),
            gpui_kit::Decorations::Client { .. }
        )
}

pub(crate) fn draws_main_titlebar(window: &gpui_kit::Window, tiling: bool) -> bool {
    !window.is_fullscreen() && (cfg!(windows) || (!tiling && has_linux_client_frame(window)))
}

pub(crate) fn missing_client_window_buttons(
    _window: &gpui_kit::Window,
    _cx: &App,
) -> Vec<gpui_kit::WindowButton> {
    #[cfg(target_os = "linux")]
    if has_linux_client_frame(_window) {
        use gpui_kit::{WindowButton, WindowButtonLayout};

        let layout = _cx
            .button_layout()
            .unwrap_or_else(WindowButtonLayout::linux_default);
        let supported = _window.window_controls();
        return [
            (WindowButton::Minimize, supported.minimize),
            (WindowButton::Maximize, supported.maximize),
            (WindowButton::Close, true),
        ]
        .into_iter()
        .filter_map(|(button, supported)| {
            (supported
                && !layout.left.contains(&Some(button))
                && !layout.right.contains(&Some(button)))
            .then_some(button)
        })
        .collect();
    }

    Vec::new()
}

fn window_bounds_in_work_area(
    work_area: Bounds<Pixels>,
    preferred_size: Size<Pixels>,
) -> Bounds<Pixels> {
    Bounds::centered_at(work_area.center(), preferred_size.min(&work_area.size))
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
    windows_path::validate_path_form(text)?;
    Ok(())
}

pub(crate) fn sanitize_suggested_filename(filename: &str) -> String {
    #[cfg(windows)]
    {
        windows_path::sanitize_suggested_filename(filename)
    }
    #[cfg(not(windows))]
    {
        filename.to_owned()
    }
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

pub(crate) fn browser_offer_window_options(
    cx: &mut App,
    preferred: Size<Pixels>,
    margin: Pixels,
) -> gpui_kit::WindowOptions {
    let tiling = is_tiling_session();
    let compact = cfg!(any(target_os = "linux", windows)) && !tiling;
    let owner = cx.active_window().and_then(|handle| {
        handle
            .update(cx, |_, window, cx| window.display(cx))
            .ok()
            .flatten()
    });
    let display = owner
        .or_else(|| invoking_display(cx))
        .or_else(|| cx.primary_display());
    let display_id = display.as_ref().map(|display| display.id());
    let bounds = display.map_or_else(
        || Bounds::centered(None, preferred, cx),
        |display| {
            let area = display.visible_bounds();
            let mut size = preferred.min(&area.size);
            size.width = size
                .width
                .min((area.size.width - margin).max(gpui_kit::px(0.)));
            window_bounds_in_work_area(area, size)
        },
    );
    gpui_kit::WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        display_id,
        titlebar: Some(gpui_kit::TitlebarOptions {
            title: Some("Download with CDM".into()),
            ..Default::default()
        }),
        kind: if compact {
            gpui_kit::WindowKind::Dialog
        } else {
            gpui_kit::WindowKind::Normal
        },
        // GPUI can disable its resize handles here. Linux compositor-level
        // resizing is still possible because the backend sends no fixed-size hints.
        is_resizable: !compact,
        window_decorations: Some(preferred_window_decorations(cx, tiling)),
        focus: true,
        show: true,
        ..Default::default()
    }
}

pub(crate) fn draws_browser_offer_titlebar(window: &gpui_kit::Window) -> bool {
    // Resizable Linux offers use the tiling layout with a Cancel button in the footer.
    !window.is_resizable() && has_linux_client_frame(window)
}

pub(crate) fn is_tiling_session() -> bool {
    #[cfg(target_os = "linux")]
    {
        tiling_session(
            [
                "XDG_CURRENT_DESKTOP",
                "XDG_SESSION_DESKTOP",
                "DESKTOP_SESSION",
            ]
            .into_iter()
            .filter_map(|key| std::env::var(key).ok()),
            [
                "HYPRLAND_INSTANCE_SIGNATURE",
                "SWAYSOCK",
                "I3SOCK",
                "BSPWM_SOCKET",
            ]
            .into_iter()
            .any(|key| std::env::var_os(key).is_some_and(|value| !value.is_empty())),
        )
    }
    #[cfg(not(target_os = "linux"))]
    {
        false
    }
}

#[cfg(target_os = "linux")]
fn tiling_session(desktops: impl IntoIterator<Item = impl AsRef<str>>, wm_marker: bool) -> bool {
    wm_marker
        || desktops.into_iter().any(|desktop| {
            desktop.as_ref().split(':').any(|name| {
                matches!(
                    name.trim().to_ascii_lowercase().as_str(),
                    "hyprland"
                        | "sway"
                        | "swayfx"
                        | "i3"
                        | "bspwm"
                        | "awesome"
                        | "dwm"
                        | "herbstluftwm"
                        | "leftwm"
                        | "niri"
                        | "qtile"
                        | "river"
                        | "spectrwm"
                        | "xmonad"
                )
            })
        })
}

#[cfg(windows)]
fn invoking_display(cx: &App) -> Option<std::rc::Rc<dyn gpui_kit::PlatformDisplay>> {
    let id = windows::invoking_display_id()?;
    cx.displays().into_iter().find(|display| display.id() == id)
}

#[cfg(not(windows))]
fn invoking_display(_: &App) -> Option<std::rc::Rc<dyn gpui_kit::PlatformDisplay>> {
    None
}

pub(crate) fn browser_offer_available_height(
    window: &gpui_kit::Window,
    cx: &App,
    fraction: f32,
) -> Pixels {
    window
        .display(cx)
        .map_or(window.viewport_size().height, |display| {
            let work = display.visible_bounds();
            (work.size.height * fraction)
                .min(work.bottom() - window.bounds().origin.y)
                .max(gpui_kit::px(0.))
                .floor()
        })
}

pub(crate) fn can_fit_browser_offer(window: &gpui_kit::Window) -> bool {
    !window.is_resizable()
        && !window.is_maximized()
        && !window.is_fullscreen()
        && !matches!(window.window_decorations(), gpui_kit::Decorations::Client { tiling } if tiling.is_tiled())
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

/// Choose the most specific enumerated mount containing a destination.
pub(crate) fn destination_volume<'a>(
    destination: &str,
    volumes: &'a [crate::model::StorageVolume],
) -> Option<&'a crate::model::StorageVolume> {
    let normalized = |value: &str| {
        if cfg!(windows) {
            value.replace('/', "\\").to_lowercase()
        } else {
            value.to_owned()
        }
    };
    let destination = normalized(destination);
    let path = std::path::Path::new(&destination);
    volumes
        .iter()
        .filter(|volume| path.starts_with(normalized(volume.mount_point())))
        .max_by_key(|volume| volume.mount_point().len())
}

#[cfg(test)]
mod tests {
    use super::is_web_url;

    #[cfg(target_os = "linux")]
    #[test]
    fn recognizes_tiling_sessions() {
        use super::tiling_session;

        for desktop in ["Hyprland", "sway", "i3", "BSPWM", "KDE:i3"] {
            assert!(tiling_session([desktop], false), "{desktop}");
        }
        for desktop in ["GNOME", "ubuntu:GNOME", "KDE", "XFCE", ""] {
            assert!(!tiling_session([desktop], false), "{desktop}");
        }
        assert!(tiling_session([""], true));
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn requests_client_decorations_on_gnome_wayland() {
        use super::linux_window_decorations;
        use gpui_kit::WindowDecorations::{Client, Server};

        for (compositor, desktop, tiling, expected) in [
            ("Wayland", "GNOME", false, Client),
            ("Wayland", "ubuntu:GNOME", false, Client),
            ("Wayland", "GNOME-Classic:GNOME", false, Client),
            ("Wayland", "GNOME", true, Server),
            ("Wayland", "KDE", false, Server),
            ("Wayland", "Hyprland", true, Server),
            ("Wayland", "sway", true, Server),
            ("X11", "GNOME", false, Server),
            ("X11", "i3", true, Server),
        ] {
            assert_eq!(
                linux_window_decorations(compositor, desktop, tiling),
                expected,
                "{compositor}, {desktop}, tiling={tiling}"
            );
        }
    }

    #[cfg(windows)]
    #[test]
    fn windows_main_window_fits_an_offset_work_area() {
        use gpui_kit::{Bounds, point, px, size};

        let work_area = Bounds {
            origin: point(px(-1400.), px(50.)),
            size: size(px(1200.), px(540.)),
        };
        let actual = super::window_bounds_in_work_area(work_area, size(px(1000.), px(640.)));
        assert_eq!(actual.origin, point(px(-1300.), px(50.)));
        assert_eq!(actual.size, size(px(1000.), px(540.)));
    }

    #[cfg(windows)]
    #[gpui_kit::test]
    fn windows_main_window_starts_compact_and_windowed(cx: &mut gpui_kit::TestAppContext) {
        use gpui_kit::{WindowBounds, point, px, size};

        cx.update(|cx| {
            let minimum = size(px(900.), px(600.));
            let (bounds, actual_minimum) =
                super::main_window_geometry(cx, size(px(1120.), px(700.)), minimum);
            let WindowBounds::Windowed(bounds) = bounds else {
                panic!("the Windows main window must start in windowed mode");
            };
            assert_eq!(bounds.size, size(px(1120.), px(700.)));
            assert_eq!(actual_minimum, minimum);
            if let Some(display) = cx.primary_display() {
                let area = display.visible_bounds();
                assert_eq!(
                    bounds.origin,
                    point(
                        area.origin.x + (area.size.width - bounds.size.width) / 2.,
                        area.origin.y + (area.size.height - bounds.size.height) / 2.,
                    )
                );
            }
        });
    }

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
