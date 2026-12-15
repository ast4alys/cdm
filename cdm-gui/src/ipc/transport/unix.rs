//! Unix-domain socket endpoint for Linux, macOS, and other Unix targets.
//!
//! Paths mirror `get_socket_path()` in the C daemon: `$XDG_RUNTIME_DIR`,
//! `$HOME/.local/share/cdm`, then a per-user `/tmp` fallback. `sun_path` is
//! 108 bytes on Linux and 104 on macOS/BSD, including the trailing NUL, so a
//! candidate that does not fit falls through to the next one.

use std::env;
use std::io::{self, Read};
use std::net::Shutdown;
use std::os::fd::AsRawFd;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use super::{STOP_POLL_MS, Stream, Transport, check_stop};

#[cfg(any(target_os = "linux", target_os = "android"))]
const SUN_PATH_MAX: usize = 108;
#[cfg(not(any(target_os = "linux", target_os = "android")))]
const SUN_PATH_MAX: usize = 104;

/// Connect to `path`, applying the client's optional read/write timeout.
pub(crate) fn connect(path: &Path, timeout: Duration) -> io::Result<Stream> {
    let stream = UnixStream::connect(path)?;
    if !timeout.is_zero() {
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(timeout))?;
    }
    Ok(Box::new(stream))
}

/// Resolve the daemon socket with the same precedence as the C daemon.
pub(crate) fn socket_path() -> io::Result<PathBuf> {
    if let Some(runtime_dir) = env::var_os("XDG_RUNTIME_DIR") {
        let runtime_dir = PathBuf::from(runtime_dir);
        if runtime_dir.is_absolute() {
            let candidate = runtime_dir.join("cdm.sock");
            if path_fits_sun_path(&candidate) {
                return Ok(candidate);
            }
        }
    }

    if let Some(home) = env::var_os("HOME") {
        let home = PathBuf::from(home);
        if home.is_absolute() {
            let candidate = home.join(".local/share/cdm/ipc.sock");
            if path_fits_sun_path(&candidate) {
                return Ok(candidate);
            }
        }
    }

    // Any remaining Unix target can use the per-user temp fallback. The daemon
    // prints the same `/tmp/cdm_<uid>.sock` path when no runtime directory is
    // available.
    let uid = unsafe { libc::getuid() };
    Ok(PathBuf::from(format!("/tmp/cdm_{uid}.sock")))
}

fn path_fits_sun_path(path: &Path) -> bool {
    path.as_os_str().as_bytes().len() < SUN_PATH_MAX
}

impl Transport for UnixStream {
    fn read_idle(&mut self, first: &mut [u8; 1], stop: &AtomicBool) -> io::Result<()> {
        let mut readiness = libc::pollfd {
            fd: self.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        loop {
            check_stop(stop)?;
            // The poll descriptor stays live for the call and has one entry.
            match unsafe { libc::poll(&mut readiness, 1, STOP_POLL_MS as i32) } {
                0 => {}
                -1 => {
                    let error = io::Error::last_os_error();
                    if error.kind() != io::ErrorKind::Interrupted {
                        return Err(error);
                    }
                }
                _ => {
                    check_stop(stop)?;
                    return self.read_exact(first);
                }
            }
        }
    }

    fn invalidate(&mut self) {
        let _ = self.shutdown(Shutdown::Both);
    }
}
