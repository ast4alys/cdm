//! Same-user Win32 byte-mode named pipe, matching ipc_transport_windows.c.

use std::io::{self, Read, Write};
use std::mem::size_of;
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::path::{Path, PathBuf};
use std::ptr::{null, null_mut};
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::time::{Duration, Instant};

use windows_sys::Win32::Foundation::{
    ERROR_ACCESS_DENIED, ERROR_IO_PENDING, ERROR_PIPE_BUSY, ERROR_SEM_TIMEOUT, HANDLE,
    INVALID_HANDLE_VALUE, LocalFree, WAIT_OBJECT_0, WAIT_TIMEOUT,
};
use windows_sys::Win32::Security::Authorization::{
    ConvertSidToStringSidW, GetSecurityInfo, SE_KERNEL_OBJECT,
};
use windows_sys::Win32::Security::{
    EqualSid, GetTokenInformation, OWNER_SECURITY_INFORMATION, PSID, TOKEN_QUERY, TOKEN_USER,
    TokenUser,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, FILE_FLAG_OVERLAPPED, FILE_READ_DATA, FILE_WRITE_DATA, OPEN_EXISTING,
    READ_CONTROL, ReadFile, SECURITY_IDENTIFICATION, SECURITY_SQOS_PRESENT, SYNCHRONIZE, WriteFile,
};
use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
use windows_sys::Win32::System::Pipes::WaitNamedPipeW;
use windows_sys::Win32::System::Threading::{
    CreateEventW, GetCurrentProcess, INFINITE, OpenProcessToken, WaitForSingleObject,
};
use windows_sys::core::PWSTR;

use super::{STOP_POLL_MS, Stream, Transport, check_stop};

const PREFIX: &str = r"\\.\pipe\cdm-";
const MAX_WAIT_MS: u32 = INFINITE - 1;

struct LocalAllocation(*mut std::ffi::c_void);

impl Drop for LocalAllocation {
    fn drop(&mut self) {
        // These Win32 APIs allocate their output with LocalAlloc.
        unsafe { LocalFree(self.0) };
    }
}

fn token_user() -> io::Result<Vec<usize>> {
    let mut token = null_mut();
    let mut length = 0;
    // TokenUser stores an aligned TOKEN_USER and its SID in the supplied buffer.
    unsafe {
        if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
            return Err(io::Error::last_os_error());
        }
        let token = OwnedHandle::from_raw_handle(token);
        GetTokenInformation(token.as_raw_handle(), TokenUser, null_mut(), 0, &mut length);
        if length < size_of::<TOKEN_USER>() as u32 {
            return Err(io::Error::last_os_error());
        }
        let mut user = vec![0usize; (length as usize).div_ceil(size_of::<usize>())];
        if GetTokenInformation(
            token.as_raw_handle(),
            TokenUser,
            user.as_mut_ptr().cast(),
            length,
            &mut length,
        ) == 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(user)
    }
}

pub(crate) fn socket_path() -> io::Result<PathBuf> {
    let user = token_user()?;
    let mut sid: PWSTR = null_mut();
    // The SID points into user. ConvertSidToStringSidW returns a NUL-terminated string.
    unsafe {
        if ConvertSidToStringSidW((*user.as_ptr().cast::<TOKEN_USER>()).User.Sid, &mut sid) == 0 {
            return Err(io::Error::last_os_error());
        }
        let _allocation = LocalAllocation(sid.cast());
        let mut length = 0;
        while *sid.add(length) != 0 {
            length += 1;
        }
        let sid = String::from_utf16_lossy(std::slice::from_raw_parts(sid, length));
        Ok(PathBuf::from(format!("{PREFIX}{sid}-00000000")))
    }
}

fn verify_owner(handle: HANDLE, expected: PSID) -> io::Result<()> {
    let mut owner = null_mut();
    let mut descriptor = null_mut();
    // The returned owner SID remains valid until the security descriptor is freed.
    unsafe {
        let result = GetSecurityInfo(
            handle,
            SE_KERNEL_OBJECT,
            OWNER_SECURITY_INFORMATION,
            &mut owner,
            null_mut(),
            null_mut(),
            null_mut(),
            &mut descriptor,
        );
        if result != 0 {
            return Err(io::Error::from_raw_os_error(result as i32));
        }
        let _allocation = LocalAllocation(descriptor);
        if owner.is_null() || EqualSid(owner, expected) == 0 {
            return Err(io::Error::from_raw_os_error(ERROR_ACCESS_DENIED as i32));
        }
    }
    Ok(())
}

pub(crate) fn connect(path: &Path, timeout: Duration) -> io::Result<Stream> {
    open(path, timeout, None)
}

pub(crate) fn connect_until(
    path: &Path,
    timeout: Duration,
    stop: Arc<AtomicBool>,
) -> io::Result<Stream> {
    open(path, timeout, Some(stop))
}

fn open(path: &Path, timeout: Duration, stop: Option<Arc<AtomicBool>>) -> io::Result<Stream> {
    let user = token_user()?;
    // The SID is backed by the aligned token buffer for the entire open.
    let sid = unsafe { (*user.as_ptr().cast::<TOKEN_USER>()).User.Sid };
    open_for_owner(path, timeout, stop, sid).map(|pipe| Box::new(pipe) as Stream)
}

fn open_for_owner(
    path: &Path,
    timeout: Duration,
    stop: Option<Arc<AtomicBool>>,
    owner: PSID,
) -> io::Result<Pipe> {
    if !path
        .to_str()
        .and_then(|path| path.strip_prefix(PREFIX))
        .is_some_and(|name| !name.is_empty() && !name.contains(['\\', '/', '\0']))
    {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid local daemon pipe",
        ));
    }
    let name: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    let timeout = timeout.min(Duration::from_millis(u64::from(MAX_WAIT_MS)));
    let deadline = Instant::now() + timeout;
    loop {
        if let Some(stop) = &stop {
            check_stop(stop)?;
        }
        // The local name is NUL-terminated. Limit server impersonation to identification.
        let handle = unsafe {
            CreateFileW(
                name.as_ptr(),
                FILE_READ_DATA | FILE_WRITE_DATA | READ_CONTROL | SYNCHRONIZE,
                0,
                null(),
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                null_mut(),
            )
        };
        if handle != INVALID_HANDLE_VALUE {
            // CreateFileW returned an owned handle, even if the identity check fails.
            let handle = unsafe { OwnedHandle::from_raw_handle(handle) };
            verify_owner(handle.as_raw_handle(), owner)?;
            // The event is private, manual-reset, and initially clear.
            let event = unsafe { CreateEventW(null(), 1, 0, null()) };
            if event.is_null() {
                return Err(io::Error::last_os_error());
            }
            return Ok(Pipe {
                handle: Some(handle),
                event: unsafe { OwnedHandle::from_raw_handle(event) },
                timeout,
                deadline,
                stop,
            });
        }
        let error = io::Error::last_os_error();
        if error.raw_os_error() != Some(ERROR_PIPE_BUSY as i32) {
            return Err(error);
        }
        let wait = wait_millis(Some(deadline), stop.as_deref())?;
        // WaitNamedPipeW only observes availability. CreateFileW can race another client.
        if unsafe { WaitNamedPipeW(name.as_ptr(), wait) } == 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() != Some(ERROR_SEM_TIMEOUT as i32) {
                return Err(error);
            }
            wait_millis(Some(deadline), stop.as_deref())?;
        }
    }
}

fn wait_millis(deadline: Option<Instant>, stop: Option<&AtomicBool>) -> io::Result<u32> {
    if let Some(stop) = stop {
        check_stop(stop)?;
    }
    let mut wait = INFINITE;
    if let Some(deadline) = deadline {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "daemon pipe timed out",
            ));
        }
        wait = remaining
            .as_nanos()
            .div_ceil(1_000_000)
            .min(MAX_WAIT_MS.into()) as u32;
    }
    Ok(if stop.is_some() {
        wait.min(STOP_POLL_MS)
    } else {
        wait
    })
}

struct Pipe {
    handle: Option<OwnedHandle>,
    event: OwnedHandle,
    timeout: Duration,
    deadline: Instant,
    stop: Option<Arc<AtomicBool>>,
}

impl Pipe {
    fn transfer(
        &mut self,
        len: usize,
        idle: bool,
        start: impl FnOnce(HANDLE, u32, *mut OVERLAPPED) -> i32,
    ) -> io::Result<usize> {
        if len == 0 {
            return Ok(0);
        }
        let result = self.transfer_inner(len, idle, start);
        if result.is_err() {
            self.invalidate();
        }
        result
    }

    fn transfer_inner(
        &self,
        len: usize,
        idle: bool,
        start: impl FnOnce(HANDLE, u32, *mut OVERLAPPED) -> i32,
    ) -> io::Result<usize> {
        let handle = self
            .handle
            .as_ref()
            .ok_or_else(|| io::Error::new(io::ErrorKind::BrokenPipe, "daemon pipe is closed"))?
            .as_raw_handle();
        let deadline = (!idle).then_some(self.deadline);
        wait_millis(deadline, self.stop.as_deref())?;
        let event = self.event.as_raw_handle();
        let mut operation = OVERLAPPED {
            hEvent: event,
            ..Default::default()
        };
        let size = len.min(u32::MAX as usize) as u32;
        let mut transferred = 0;
        if start(handle, size, &mut operation) == 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() != Some(ERROR_IO_PENDING as i32) {
                return Err(error);
            }
            let completion = loop {
                let wait = match wait_millis(deadline, self.stop.as_deref()) {
                    Ok(wait) => wait,
                    Err(error) => break Err(error),
                };
                // The I/O call resets this event and the kernel signals completion.
                match unsafe { WaitForSingleObject(event, wait) } {
                    WAIT_OBJECT_0 => break Ok(()),
                    WAIT_TIMEOUT => {}
                    _ => break Err(io::Error::last_os_error()),
                }
            };
            if let Err(error) = completion {
                // Cancellation races completion. Drain either outcome before dropping
                // the operation or letting the caller reuse its borrowed buffer.
                unsafe {
                    CancelIoEx(handle, &operation);
                    GetOverlappedResult(handle, &operation, &mut transferred, 1);
                }
                return Err(error);
            }
        }
        // A synchronous success or a signaled event makes the result available.
        if unsafe { GetOverlappedResult(handle, &operation, &mut transferred, 0) } == 0 {
            return Err(io::Error::last_os_error());
        }
        if transferred == 0 {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "daemon pipe closed",
            ));
        }
        Ok(transferred as usize)
    }

    fn read_bytes(&mut self, buffer: &mut [u8], idle: bool) -> io::Result<usize> {
        self.transfer(buffer.len(), idle, |handle, size, operation| {
            // transfer keeps the buffer and OVERLAPPED alive through completion.
            unsafe { ReadFile(handle, buffer.as_mut_ptr(), size, null_mut(), operation) }
        })
    }
}

impl Read for Pipe {
    fn read(&mut self, buffer: &mut [u8]) -> io::Result<usize> {
        self.read_bytes(buffer, false)
    }
}

impl Write for Pipe {
    fn write(&mut self, buffer: &[u8]) -> io::Result<usize> {
        self.transfer(buffer.len(), false, |handle, size, operation| {
            // transfer keeps the buffer and OVERLAPPED alive through completion.
            unsafe { WriteFile(handle, buffer.as_ptr(), size, null_mut(), operation) }
        })
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

impl Transport for Pipe {
    fn begin_frame(&mut self) {
        self.deadline = Instant::now() + self.timeout;
    }

    fn read_idle(&mut self, first: &mut [u8; 1], stop: &AtomicBool) -> io::Result<()> {
        check_stop(stop)?;
        self.read_bytes(first, true)?;
        self.begin_frame();
        Ok(())
    }

    fn invalidate(&mut self) {
        self.handle = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ipc::{EventRead, IpcClient, IpcEvent, PROTOCOL_VERSION, open_and_negotiate};
    use std::fs::File;
    use std::sync::atomic::Ordering;
    use std::sync::mpsc;
    use std::thread;
    use windows_sys::Win32::Foundation::ERROR_PIPE_CONNECTED;
    use windows_sys::Win32::Security::Authorization::{
        ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1,
    };
    use windows_sys::Win32::Security::{CreateWellKnownSid, SECURITY_ATTRIBUTES, WinWorldSid};
    use windows_sys::Win32::Storage::FileSystem::{
        FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_ACCESS_DUPLEX,
    };
    use windows_sys::Win32::System::Pipes::{
        ConnectNamedPipe, CreateNamedPipeW, PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE,
    };

    fn fixture_pipe(case: &str) -> (PathBuf, File) {
        let endpoint = socket_path().unwrap();
        let endpoint = endpoint.to_str().unwrap().strip_prefix(PREFIX).unwrap();
        let sid = endpoint.strip_suffix("-00000000").unwrap();
        let path = PathBuf::from(format!("{PREFIX}{sid}-test-{}-{case}", std::process::id()));
        let name: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
        let sddl: Vec<_> = format!("O:{sid}D:P(A;;GA;;;{sid})")
            .encode_utf16()
            .chain([0])
            .collect();
        let mut descriptor = null_mut();
        // The descriptor and pipe name are live throughout creation.
        unsafe {
            assert_ne!(
                ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl.as_ptr(),
                    SDDL_REVISION_1,
                    &mut descriptor,
                    null_mut(),
                ),
                0,
                "{}",
                io::Error::last_os_error()
            );
            let _allocation = LocalAllocation(descriptor);
            let attributes = SECURITY_ATTRIBUTES {
                nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
                lpSecurityDescriptor: descriptor,
                bInheritHandle: 0,
            };
            let handle = CreateNamedPipeW(
                name.as_ptr(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                4096,
                4096,
                0,
                &attributes,
            );
            assert_ne!(
                handle,
                INVALID_HANDLE_VALUE,
                "{}",
                io::Error::last_os_error()
            );
            (path, File::from_raw_handle(handle))
        }
    }

    fn accept(server: &File) {
        // Fixture instances use synchronous server I/O. The client may open first.
        let connected = unsafe { ConnectNamedPipe(server.as_raw_handle(), null_mut()) };
        assert!(
            connected != 0
                || io::Error::last_os_error().raw_os_error() == Some(ERROR_PIPE_CONNECTED as i32)
        );
    }

    #[test]
    fn windows_pipe_rejects_wrong_owner() {
        let (path, mut server) = fixture_pipe("owner");
        // Supply a different expected SID so this mismatch works for standard users
        // too. The comparison still queries the real owner of the opened handle.
        let mut sid = [0u32; 17];
        let mut size = size_of::<[u32; 17]>() as u32;
        let sid = sid.as_mut_ptr().cast();
        assert_ne!(
            unsafe { CreateWellKnownSid(WinWorldSid, null_mut(), sid, &mut size) },
            0
        );
        let error = open_for_owner(&path, Duration::from_secs(2), None, sid)
            .err()
            .unwrap();
        assert_eq!(error.kind(), io::ErrorKind::PermissionDenied);
        // A client connected and closed its handle without writing a HELLO.
        let mut byte = [0];
        let result = server.read(&mut byte);
        assert!(matches!(result, Ok(0)) || result.is_err(), "{result:?}");
    }

    #[test]
    fn windows_pipe_rejects_protocol_mismatch() {
        let (path, mut server) = fixture_pipe("protocol");
        let worker = thread::spawn(move || {
            accept(&server);
            let mut header = [0; 8];
            server.read_exact(&mut header).unwrap();
            assert_eq!(header, [0, 0, 0, 0, 41, 0, 0, 0]);
            server
                .write_all(&(PROTOCOL_VERSION - 1).to_ne_bytes())
                .unwrap();
            // Keep the server alive until the mismatch closes the client.
            assert_eq!(server.read(&mut header).unwrap_or(0), 0);
        });
        let result = open_and_negotiate(&path, Duration::from_secs(2), None);
        assert!(matches!(result, Err(crate::ipc::IpcError::Protocol(_))));
        worker.join().unwrap();
    }

    #[test]
    fn windows_pipe_reads_fragmented_frame() {
        let (path, mut server) = fixture_pipe("fragmented");
        let (partial_tx, partial_rx) = mpsc::channel();
        let (closed_tx, closed_rx) = mpsc::channel();
        let worker = thread::spawn(move || {
            accept(&server);
            let mut header = [0; 8];
            server.read_exact(&mut header).unwrap();
            assert_eq!(header, [0, 0, 0, 0, 41, 0, 0, 0]);
            server.write_all(&[21]).unwrap();
            thread::sleep(Duration::from_millis(25));
            server.write_all(&[0]).unwrap();
            server.read_exact(&mut header).unwrap();
            assert_eq!(header, [0, 0, 0, 0, 34, 0, 0, 0]);
            // MSG_STATUS_EVENT with ID 42, progress 0.5 and a 4-byte status.
            let frame = [
                16, 0, 0, 0, 6, 0, 0, 0, 42, 0, 0, 0, 0, 0, 0, 63, 4, 0, 0, 0, b'D', b'O', b'N',
                b'E',
            ];
            for fragment in frame.chunks(3) {
                server.write_all(fragment).unwrap();
                thread::sleep(Duration::from_millis(10));
            }
            // Send only part of the next header and wait for the client to cancel.
            server.write_all(&frame[..3]).unwrap();
            partial_tx.send(()).unwrap();
            assert_eq!(server.read(&mut header).unwrap_or(0), 0);
            closed_tx.send(()).unwrap();
        });
        let stop = Arc::new(AtomicBool::new(false));
        let timeout = Duration::from_secs(2);
        let (stream, version) = open_and_negotiate(&path, timeout, Some(stop.clone())).unwrap();
        assert_eq!(version, 21);
        assert_eq!(version, PROTOCOL_VERSION);
        let mut client = IpcClient {
            stream,
            version,
            path,
            timeout,
            stop: Some(stop.clone()),
        };
        client.subscribe().unwrap();
        let EventRead::Event(IpcEvent::Status(event)) = client.next_event().unwrap() else {
            panic!("expected a status event");
        };
        assert_eq!(
            (event.id, event.progress, event.status.as_deref()),
            (42, 0.5, Some("DONE"))
        );
        partial_rx.recv_timeout(Duration::from_secs(1)).unwrap();
        let canceller = thread::spawn(move || {
            thread::sleep(Duration::from_millis(250));
            stop.store(true, Ordering::Relaxed);
        });
        let start = Instant::now();
        assert!(client.next_event().is_err());
        assert!(start.elapsed() < Duration::from_secs(1));
        // Verify closure while the client is still alive.
        closed_rx.recv_timeout(Duration::from_secs(1)).unwrap();
        worker.join().unwrap();
        canceller.join().unwrap();
    }
}
