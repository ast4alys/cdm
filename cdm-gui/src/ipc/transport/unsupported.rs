//! Endpoint placeholder for targets without a local transport yet.

use std::io;
use std::path::{Path, PathBuf};
use std::time::Duration;

use super::Stream;

const MESSAGE: &str = "the cdm daemon transport is not implemented on this platform";

pub(crate) fn connect(_path: &Path, _timeout: Duration) -> io::Result<Stream> {
    Err(io::Error::new(io::ErrorKind::Unsupported, MESSAGE))
}

pub(crate) fn socket_path() -> io::Result<PathBuf> {
    Err(io::Error::new(io::ErrorKind::Unsupported, MESSAGE))
}
