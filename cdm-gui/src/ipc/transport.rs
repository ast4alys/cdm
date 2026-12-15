//! Local stream transport seam for the daemon IPC socket.
//!
//! The wire protocol in [`super`] is byte-oriented and identical on every
//! host. Unix uses an `AF_UNIX` stream and Windows uses a same-user named pipe.

use std::io::{self, Read, Write};
#[cfg(not(windows))]
use std::path::Path;
#[cfg(not(windows))]
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
#[cfg(not(windows))]
use std::time::Duration;

#[cfg(unix)]
mod unix;
#[cfg(not(any(unix, windows)))]
mod unsupported;
#[cfg(windows)]
mod windows;

#[cfg(unix)]
pub(crate) use unix::{connect, socket_path};
#[cfg(not(any(unix, windows)))]
pub(crate) use unsupported::{connect, socket_path};
#[cfg(windows)]
pub(crate) use windows::{connect, connect_until, socket_path};

// UNIX daemons predate HELLO. The Windows daemon has always negotiated.
pub(crate) const LEGACY_HELLO_FALLBACK: bool = cfg!(unix);
const STOP_POLL_MS: u32 = 50;

pub(crate) trait Transport: Read + Write + Send {
    fn begin_frame(&mut self) {}

    /// Wait for the first byte of an event. The rest uses normal frame I/O.
    fn read_idle(&mut self, first: &mut [u8; 1], stop: &AtomicBool) -> io::Result<()>;

    fn invalidate(&mut self);
}

pub(crate) type Stream = Box<dyn Transport>;

#[cfg(not(windows))]
pub(crate) fn connect_until(
    path: &Path,
    timeout: Duration,
    stop: Arc<AtomicBool>,
) -> io::Result<Stream> {
    check_stop(&stop)?;
    connect(path, timeout)
}

fn check_stop(stop: &AtomicBool) -> io::Result<()> {
    if stop.load(Ordering::Relaxed) {
        return Err(io::Error::other("daemon listener stopped"));
    }
    Ok(())
}
