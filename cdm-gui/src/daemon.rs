//! Live daemon connection: a command socket plus a reconnecting listener.
//!
//! One connection is used synchronously for commands. A subscribed connection
//! runs on a background thread and forwards [`DaemonEvent`]s to the UI. The module
//! is pure Rust with no GPUI types so it can be exercised in unit tests.
//!
//! The listener reconnects every [`RECONNECT_DELAY`] after a transport
//! failure, emitting [`DaemonEvent::Disconnected`] once and then
//! [`DaemonEvent::Connected`] when a new subscription succeeds.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::thread;
use std::time::{Duration, Instant};

use crate::ipc::{
    self, AddOptions, AddOutcome, CategoryRecord, EventProgressV2, EventRead, IpcClient, IpcEvent,
    IpcResult, Page,
};
use crate::model::{ProgressV2, TransferControl};
use serde_json::Value;

/// How often the UI refreshes its snapshot even without an event.
pub const REFRESH_INTERVAL: Duration = Duration::from_millis(2000);

/// Delay before retrying the listener connection.
pub const RECONNECT_DELAY: Duration = Duration::from_millis(1000);

const HISTORY_CHANGED: &str = "HISTORY_CHANGED";
const REMOVED: &str = "REMOVED";
const CATS_CHANGED: &str = "CATS_CHANGED";
const QUEUES_CHANGED: &str = "QUEUES_CHANGED";

/// One update produced by the background listener.
#[derive(Clone, Debug, PartialEq)]
pub enum DaemonEvent {
    /// The listener (re)subscribed successfully.
    Connected,
    /// The listener lost its connection and will retry.
    Disconnected,
    /// v1 status event, or a v2 event whose row could not be classified.
    Status {
        id: u32,
        status: Option<String>,
        progress: f32,
    },
    /// A normal v2 progress event.
    Progress(ProgressV2),
    /// The database changed; refresh the download snapshot.
    HistoryChanged,
    /// A download was removed; drop its row.
    Removed(u32),
    /// The category table changed; reload it.
    CategoriesChanged,
    /// The queue table changed; reload it.
    QueuesChanged,
    /// The daemon's settings changed; adopt the new version and values.
    ConfigChanged(Value),
    /// A release became available; adopt the daemon's status object.
    UpdateAvailable(Value),
}

impl From<EventProgressV2> for ProgressV2 {
    fn from(event: EventProgressV2) -> Self {
        Self {
            download_id: event.download_id,
            bytes_received: event.bytes_received,
            total_bytes: event.total_bytes,
            speed_bps: event.speed_bps,
            eta_seconds: event.eta_seconds,
            progress: event.progress,
            status: event.status,
            error: event.error,
        }
    }
}

/// Map a v1 status frame onto a semantic event.
pub fn classify_status(id: u32, status: Option<String>, progress: f32) -> DaemonEvent {
    match status.as_deref() {
        Some(HISTORY_CHANGED) => DaemonEvent::HistoryChanged,
        Some(REMOVED) => DaemonEvent::Removed(id),
        Some(CATS_CHANGED) => DaemonEvent::CategoriesChanged,
        Some(QUEUES_CHANGED) => DaemonEvent::QueuesChanged,
        _ => DaemonEvent::Status {
            id,
            status,
            progress,
        },
    }
}

/// Map a v2 progress frame onto a semantic event.
pub fn classify_progress(progress: EventProgressV2) -> DaemonEvent {
    match progress.status.as_str() {
        HISTORY_CHANGED => DaemonEvent::HistoryChanged,
        REMOVED => DaemonEvent::Removed(progress.download_id),
        CATS_CHANGED => DaemonEvent::CategoriesChanged,
        QUEUES_CHANGED => DaemonEvent::QueuesChanged,
        _ => DaemonEvent::Progress(progress.into()),
    }
}

/// A command connection plus the event stream from its listener.
pub struct DaemonClient {
    command: IpcClient,
    events: Receiver<DaemonEvent>,
    stop: Arc<AtomicBool>,
}

impl DaemonClient {
    /// Connect to the daemon, launching it when the local endpoint is missing.
    pub fn connect_or_start() -> Result<Self, ipc::IpcError> {
        let mut missing = match IpcClient::connect() {
            Ok(command) => return Self::with_command(command),
            Err(error) if crate::platform::daemon_endpoint_missing(&error) => error,
            Err(error) => return Err(error),
        };

        for candidate in crate::platform::daemon_executable_candidates() {
            match crate::platform::launch_daemon(&candidate) {
                Ok(()) => return Self::wait_for_daemon(),
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
                Err(error) => missing = error.into(),
            }
        }
        Err(missing)
    }

    fn wait_for_daemon() -> ipc::Result<Self> {
        let deadline = Instant::now() + ipc::DEFAULT_TIMEOUT;
        loop {
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::TimedOut,
                    "the daemon did not become available within five seconds",
                )
                .into());
            }
            match IpcClient::connect_with_timeout(remaining) {
                Ok(command) => return Self::with_command(command),
                Err(error) if crate::platform::daemon_endpoint_missing(&error) => {}
                Err(error) => return Err(error),
            }
            thread::sleep(
                deadline
                    .saturating_duration_since(Instant::now())
                    .min(Duration::from_millis(100)),
            );
        }
    }

    /// Connect the command socket and start the listener thread.
    pub fn connect() -> Result<Self, ipc::IpcError> {
        Self::with_command(IpcClient::connect()?)
    }

    fn with_command(command: IpcClient) -> ipc::Result<Self> {
        let (tx, events) = mpsc::channel();
        let stop = Arc::new(AtomicBool::new(false));
        let thread_stop = stop.clone();
        thread::Builder::new()
            .name("cdm-gui-ipc".to_string())
            .spawn(move || listener_loop(tx, thread_stop))
            .map_err(ipc::IpcError::Io)?;
        Ok(Self {
            command,
            events,
            stop,
        })
    }

    /// Non-blocking drain of pending listener events.
    pub fn try_recv(&self) -> Option<DaemonEvent> {
        self.events.try_recv().ok()
    }

    /// Protocol version negotiated on the command socket (`1` for pre-HELLO
    /// daemons). Used as a version fallback when the daemon does not answer the
    /// update-status message.
    pub fn protocol_version(&self) -> u16 {
        self.command.version()
    }

    /// Fetch one page including sizes and category IDs.
    #[cfg(test)]
    pub fn page(&mut self, offset: u32, limit: u32) -> ipc::Result<Page> {
        self.retry(|client| client.list_page_with_category(offset, limit))
    }

    pub fn history(&mut self) -> ipc::Result<Page> {
        self.retry(IpcClient::history)
    }

    pub fn save_category(&mut self, category: &crate::model::CategoryDraft) -> ipc::Result<()> {
        self.command.save_category(category)
    }

    pub fn delete_category(&mut self, id: u32) -> ipc::Result<()> {
        self.command.delete_category(id)
    }

    /// Fetch the category table (protocol v7+).
    pub fn save_queue(&mut self, queue: &crate::model::Queue) -> ipc::Result<()> {
        self.command.save_queue(queue)
    }
    pub fn delete_queue(&mut self, id: u32) -> ipc::Result<()> {
        self.command.delete_queue(id)
    }
    pub fn queues(&mut self) -> ipc::Result<Vec<crate::model::Queue>> {
        self.retry(IpcClient::queues)
    }

    pub fn categories(&mut self) -> ipc::Result<Vec<CategoryRecord>> {
        self.retry(IpcClient::categories)
    }

    /// Queue a download. Unlike reads, an add is not retried: a lost reply
    /// could otherwise enqueue the same URL twice. The next command reconnects.
    pub fn add_download(
        &mut self,
        url: &str,
        dest_path: &str,
        options: &AddOptions,
        auto_filename: bool,
    ) -> ipc::Result<AddOutcome> {
        match self
            .command
            .add_download(url, dest_path, options, auto_filename)
        {
            Ok(outcome) => Ok(outcome),
            Err(error) => {
                if matches!(error, ipc::IpcError::Io(_) | ipc::IpcError::Protocol(_)) {
                    let _ = self.command.reconnect();
                }
                Err(error)
            }
        }
    }

    /// Read the daemon-owned settings (protocol v18+).
    pub fn config_get(&mut self) -> ipc::Result<Value> {
        self.retry(IpcClient::config_get)
    }

    /// Validate, persist, and apply settings. `request` carries
    /// `base_version` plus the changed config groups.
    pub fn config_set(&mut self, request: &Value) -> ipc::Result<Value> {
        self.retry(|client| client.config_set(request))
    }

    /// Fetch the daemon-owned update status (protocol v19+).
    pub fn update_status(&mut self) -> ipc::Result<Value> {
        self.retry(IpcClient::update_status)
    }

    /// Ask the daemon to run an update check (protocol v19+).
    pub fn update_check(&mut self, force: bool) -> ipc::Result<Value> {
        self.retry(|client| client.update_check(force))
    }

    /// Start a verified update. Status and progress arrive through the daemon.
    pub fn update_apply(&mut self) -> ipc::Result<Value> {
        self.retry(IpcClient::update_apply)
    }

    pub fn assign_category(&mut self, category: u32, ids: &[u32]) -> ipc::Result<IpcResult> {
        self.retry(|client| client.assign_category(category, ids))
    }

    /// Fetch the persisted request options for the details dialog.
    pub fn set_speed_limit(&mut self, id: u32, cap: u64) -> ipc::Result<ipc::IpcResult> {
        self.retry(|client| client.set_speed_limit(id, cap))
    }

    pub fn details(&mut self, id: u32) -> ipc::Result<Option<ipc::DownloadDetails>> {
        self.retry(|client| client.get_details(id))
    }

    pub fn details_with_mirrors(&mut self, id: u32) -> ipc::Result<Option<ipc::DownloadDetails>> {
        match self.retry(|client| client.get_details_with_mirrors(id)) {
            Ok(details) => Ok(details),
            Err(_) => self.details(id),
        }
    }

    pub fn change_mirror(&mut self, id: u32, url: &str, add: bool) -> ipc::Result<ipc::IpcResult> {
        self.retry(|client| client.change_mirror(id, url, add))
    }

    pub fn list_mirrors(&mut self, id: u32) -> ipc::Result<Vec<ipc::MirrorRecord>> {
        self.retry(|client| client.list_mirrors(id))
    }

    /// Run a command, reconnecting once if the socket desynchronized.
    fn retry<T>(&mut self, mut op: impl FnMut(&mut IpcClient) -> ipc::Result<T>) -> ipc::Result<T> {
        match op(&mut self.command) {
            Ok(value) => Ok(value),
            Err(ipc::IpcError::Io(_) | ipc::IpcError::Protocol(_)) => {
                self.command.reconnect()?;
                op(&mut self.command)
            }
            Err(other) => Err(other),
        }
    }
}

/// Use a separate connection so a transfer command can run off the UI thread.
pub fn control_download(id: u32, control: TransferControl) -> ipc::Result<IpcResult> {
    let mut client = IpcClient::connect()?;
    match control {
        TransferControl::Pause => client.pause(id),
        TransferControl::Resume => client.resume(id),
        TransferControl::Cancel => client.cancel(id),
    }
}

/// Enqueue a batch over a dedicated command socket. A lost reply leaves the
/// current URL unconfirmed. Subsequent items use a fresh connection.
pub(crate) fn add_batch(requests: Vec<(String, String)>, options: AddOptions) -> BatchAddOutcome {
    let mut result = BatchAddOutcome::default();
    let mut client = None;
    let mut requests = requests.into_iter();
    while let Some((url, destination)) = requests.next() {
        if destination.len() >= ipc::MAX_PATH_LEN {
            result.failed += 1;
            continue;
        }
        if client.is_none() {
            client = IpcClient::connect().ok();
        }
        let Some(connection) = &mut client else {
            result.failed += 1 + requests.len();
            result.disconnected = true;
            break;
        };
        match connection.add_download(&url, &destination, &options, true) {
            Ok(outcome) if outcome.is_duplicate() => result.duplicates += 1,
            Ok(outcome) if outcome.result.is_ok() => result.added += 1,
            Err(ipc::IpcError::Io(_) | ipc::IpcError::Protocol(_)) => {
                result.unconfirmed += 1;
                client = None;
            }
            _ => result.failed += 1,
        }
    }
    result
}

#[derive(Default)]
pub(crate) struct BatchAddOutcome {
    added: usize,
    duplicates: usize,
    failed: usize,
    unconfirmed: usize,
    disconnected: bool,
}

impl BatchAddOutcome {
    pub(crate) fn with_added(added: usize) -> Self {
        Self {
            added,
            ..Default::default()
        }
    }

    pub(crate) fn summary(&self, invalid_lines: usize, local_duplicates: usize) -> String {
        let skipped = self.duplicates + local_duplicates;
        let mut summary = format!(
            "{} added · {skipped} duplicate URLs skipped · {invalid_lines} invalid lines skipped · {} failed",
            self.added, self.failed,
        );
        if self.unconfirmed != 0 {
            summary.push_str(&format!(" · {} unconfirmed", self.unconfirmed));
        }
        if self.disconnected {
            summary.push_str(". Could not reach the daemon.");
        }
        summary
    }

    pub(crate) fn has_failures(&self) -> bool {
        self.failed > 0 || self.unconfirmed > 0
    }
}

pub fn remove_downloads(requests: &[(u32, bool)]) -> Vec<u32> {
    let Ok(mut client) = IpcClient::connect() else {
        return Vec::new();
    };
    let mut removed = Vec::new();
    for &(id, delete_file) in requests {
        match client.remove_download(id, delete_file) {
            Ok(IpcResult::Ok | IpcResult::NotFound) => removed.push(id),
            Ok(_) => {}
            Err(_) => break,
        }
    }
    removed
}

impl Drop for DaemonClient {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
    }
}

fn listener_loop(tx: Sender<DaemonEvent>, stop: Arc<AtomicBool>) {
    while !stop.load(Ordering::Relaxed) {
        let mut client =
            match IpcClient::connect_listener_until(stop.clone()).and_then(|mut client| {
                client.subscribe()?;
                Ok(client)
            }) {
                Ok(client) => client,
                Err(error) => {
                    if stop.load(Ordering::Relaxed) {
                        return;
                    }
                    tracing::debug!("daemon listener connection or subscription failed: {error}");
                    thread::sleep(RECONNECT_DELAY);
                    continue;
                }
            };

        if stop.load(Ordering::Relaxed) || tx.send(DaemonEvent::Connected).is_err() {
            return;
        }
        tracing::info!("daemon listener connected");

        let v2 = client.version() >= 2;
        loop {
            if stop.load(Ordering::Relaxed) {
                return;
            }
            match client.next_event() {
                Ok(EventRead::Event(IpcEvent::ProgressV2(progress))) => {
                    if tx.send(classify_progress(progress)).is_err() {
                        return;
                    }
                }
                Ok(EventRead::Event(IpcEvent::Status(status))) => {
                    // A v2 daemon sends a v1 fallback right after each v2
                    // frame; ignore it so metrics are not cleared.
                    if v2 {
                        continue;
                    }
                    let event = classify_status(status.id, status.status, status.progress);
                    if tx.send(event).is_err() {
                        return;
                    }
                }
                Ok(EventRead::Event(IpcEvent::ConfigChanged(value))) => {
                    if tx.send(DaemonEvent::ConfigChanged(value)).is_err() {
                        return;
                    }
                }
                Ok(EventRead::Event(IpcEvent::UpdateAvailable(value))) => {
                    if tx.send(DaemonEvent::UpdateAvailable(value)).is_err() {
                        return;
                    }
                }
                Ok(EventRead::Ignored) => {}
                Err(_) => break,
            }
        }

        if stop.load(Ordering::Relaxed) || tx.send(DaemonEvent::Disconnected).is_err() {
            return;
        }
        tracing::warn!("daemon connection lost; reconnecting");
        thread::sleep(RECONNECT_DELAY);
    }
}

#[cfg(all(test, windows))]
mod windows_tests {
    use super::*;
    use std::fs;
    use std::path::PathBuf;
    use std::process::{Child, Command, Output, Stdio};

    struct DaemonFixture {
        binary: PathBuf,
        root: PathBuf,
        child: Option<Child>,
    }

    impl DaemonFixture {
        fn new(case: &str) -> Self {
            let binary = std::env::var_os("CDM_TEST_WINDOWS_BINARY")
                .expect("set CDM_TEST_WINDOWS_BINARY to the staged cdm.exe");
            let binary = fs::canonicalize(binary).unwrap();
            let root = std::env::temp_dir().join(format!("cdm-{case}-{}", std::process::id()));
            fs::create_dir(&root).unwrap();
            fs::create_dir(root.join("downloads")).unwrap();
            Self {
                binary,
                root,
                child: None,
            }
        }

        fn command(&self, args: &[&str]) -> Command {
            let mut command = Command::new(&self.binary);
            for (key, _) in std::env::vars_os() {
                if key.to_string_lossy().starts_with("CDM_") {
                    command.env_remove(key);
                }
            }
            for kind in ["CONFIG", "DATA", "CACHE", "STATE"] {
                command.env(format!("CDM_{kind}_HOME"), self.root.join(kind));
            }
            command
                .args(args)
                .env("CDM_DISABLE_KEYRING", "1")
                .env("DOWNLOADMGR_ROOT", self.root.join("downloads"))
                .stdin(Stdio::null());
            command
        }

        fn run(&self, args: &[&str]) -> Output {
            let output = self.command(args).output().unwrap();
            assert!(output.status.success(), "{args:?}: {output:?}");
            output
        }

        fn start(&mut self) {
            let status = self.run(&["daemon", "status"]);
            assert!(String::from_utf8_lossy(&status.stdout).contains("Daemon: not running"));
            self.child = Some(
                self.command(&["daemon"])
                    .stdout(Stdio::null())
                    .spawn()
                    .unwrap(),
            );
            let expected = format!(
                "Daemon: running (pid {})",
                self.child.as_ref().unwrap().id()
            );
            let deadline = Instant::now() + Duration::from_secs(8);
            while Instant::now() < deadline {
                let status = self.run(&["daemon", "status"]);
                if String::from_utf8_lossy(&status.stdout)
                    .lines()
                    .any(|line| line == expected)
                {
                    return;
                }
                assert!(self.child.as_mut().unwrap().try_wait().unwrap().is_none());
                thread::sleep(Duration::from_millis(50));
            }
            panic!("fixture daemon failed to start");
        }

        fn stop(&mut self) {
            assert!(self.child.as_mut().unwrap().try_wait().unwrap().is_none());
            self.run(&["daemon", "stop"]);
            assert!(self.child.as_mut().unwrap().wait().unwrap().success());
            self.child = None;
        }
    }

    impl Drop for DaemonFixture {
        fn drop(&mut self) {
            if let Some(child) = &mut self.child {
                let _ = child.kill();
                let _ = child.wait();
            }
            let _ = fs::remove_dir_all(&self.root);
        }
    }

    #[test]
    #[ignore = "requires the staged Windows cdm.exe"]
    fn windows_endpoint_matches_doctor() {
        let fixture = DaemonFixture::new("endpoint");
        let doctor = fixture.run(&["doctor"]);
        let stdout = String::from_utf8(doctor.stdout).unwrap();
        let reported = stdout
            .lines()
            .find_map(|line| {
                line.trim_start()
                    .strip_prefix("socket")?
                    .split_whitespace()
                    .next()
            })
            .expect("doctor socket path");
        assert_eq!(ipc::socket_path().unwrap(), PathBuf::from(reported));
    }

    #[test]
    #[ignore = "starts the staged Windows daemon on the current user's production endpoint"]
    fn windows_listener_reconnects_and_stops() {
        let mut fixture = DaemonFixture::new("reconnect");
        fixture.start();
        let stop = Arc::new(AtomicBool::new(false));
        let (tx, rx) = mpsc::channel();
        let listener_stop = stop.clone();
        let worker = thread::spawn(move || listener_loop(tx, listener_stop));
        let expect = |event| assert_eq!(rx.recv_timeout(Duration::from_secs(8)).unwrap(), event);
        expect(DaemonEvent::Connected);
        let mut command = IpcClient::connect().unwrap();
        assert_eq!(command.version(), 21);
        assert!(command.list_all().unwrap().is_empty());
        drop(command);

        fixture.stop();
        expect(DaemonEvent::Disconnected);
        // Give the retry loop time to fail at least once with the daemon down.
        assert_eq!(
            rx.recv_timeout(RECONNECT_DELAY * 2),
            Err(mpsc::RecvTimeoutError::Timeout)
        );
        fixture.start();
        expect(DaemonEvent::Connected);
        // An idle subscription survives past the normal command deadline.
        assert_eq!(
            rx.recv_timeout(ipc::DEFAULT_TIMEOUT + Duration::from_millis(250)),
            Err(mpsc::RecvTimeoutError::Timeout)
        );
        stop.store(true, Ordering::Relaxed);
        assert_eq!(
            rx.recv_timeout(Duration::from_secs(1)),
            Err(mpsc::RecvTimeoutError::Disconnected)
        );
        worker.join().unwrap();
        fixture.stop();
    }

    #[test]
    #[ignore = "starts the staged Windows daemon on the current user's production endpoint"]
    fn windows_daemon_rejects_a_retargeted_destination() {
        use crate::config::{config_request, parse_config_response};
        use crate::offer::join_path;
        use std::ffi::OsString;
        use std::os::windows::{ffi::OsStringExt as _, process::CommandExt as _};
        use windows_sys::Win32::System::SystemInformation::GetSystemDirectoryW;

        let mut fixture = DaemonFixture::new("destination");
        let downloads = fixture.root.join("downloads");
        let saved = downloads.join("已保存");
        let changed = downloads.join("更改");
        let outside = fixture.root.join("outside");
        for path in [&saved, &outside] {
            fs::create_dir(path).unwrap();
        }
        fixture.start();
        let mut client = IpcClient::connect().unwrap();
        let (version, mut settings) = parse_config_response(&client.config_get().unwrap()).unwrap();
        settings.default_directory = saved.to_str().unwrap().into();
        let request = config_request(version, settings.to_request_config().unwrap());
        let (version, mut settings) =
            parse_config_response(&client.config_set(&request).unwrap()).unwrap();
        assert_eq!(settings.default_directory, saved.to_str().unwrap());

        let mut system = [0u16; 260];
        // Use the system command interpreter and pass the two fixture paths
        // via environment variables into a fixed, quoted mklink command.
        let length =
            unsafe { GetSystemDirectoryW(system.as_mut_ptr(), system.len() as u32) } as usize;
        assert!(length > 0 && length < system.len());
        let shell = PathBuf::from(OsString::from_wide(&system[..length])).join("cmd.exe");
        let make_junction = |target: &std::path::Path| {
            let output = Command::new(&shell)
                .args(["/d", "/v:off", "/c"])
                .raw_arg(r#"mklink /J "%CDM_TEST_JUNCTION%" "%CDM_TEST_TARGET%""#)
                .env("CDM_TEST_JUNCTION", &changed)
                .env("CDM_TEST_TARGET", target)
                .output()
                .unwrap();
            assert!(output.status.success(), "{output:?}");
            assert_eq!(
                fs::canonicalize(&changed).unwrap(),
                fs::canonicalize(target).unwrap()
            );
        };
        make_junction(&saved);
        settings.default_directory = changed.to_str().unwrap().into();
        let request = config_request(version, settings.to_request_config().unwrap());
        fs::remove_dir(&changed).unwrap();
        make_junction(&outside);

        // Lexical preflight still accepts the spelling. The daemon checks the
        // current directory handles when admitting either request.
        settings.to_request_config().unwrap();
        let path = join_path(changed.to_str().unwrap(), "blocked.bin").unwrap();
        let config = fixture.root.join("CONFIG").join("config.toml");
        let before = fs::read(&config).unwrap();
        let response = client.config_set(&request).unwrap();
        let error = parse_config_response(&response).unwrap_err();
        assert!(error.contains("download directory"), "{response}");
        assert_eq!(fs::read(config).unwrap(), before);
        let (after_version, after) = parse_config_response(&client.config_get().unwrap()).unwrap();
        assert_eq!(after_version, version);
        assert_eq!(after.default_directory, saved.to_str().unwrap());
        let outcome = client
            .add_download(
                "http://127.0.0.1:1/blocked.bin",
                &path,
                &AddOptions::default(),
                false,
            )
            .unwrap();
        assert!(!outcome.result.is_ok() && outcome.id == 0, "{outcome:?}");
        assert!(client.list_all().unwrap().is_empty());
        assert!(fs::read_dir(&outside).unwrap().next().is_none());
        fs::remove_dir(changed).unwrap();
        drop(client);
        fixture.stop();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;
    use std::process::{Command, Stdio};

    #[test]
    fn special_statuses_become_semantic_events() {
        assert_eq!(
            classify_status(0, Some(HISTORY_CHANGED.to_string()), 0.0),
            DaemonEvent::HistoryChanged
        );
        assert_eq!(
            classify_status(0, Some(CATS_CHANGED.to_string()), 0.0),
            DaemonEvent::CategoriesChanged
        );
        assert_eq!(
            classify_status(0, Some(QUEUES_CHANGED.to_string()), 0.0),
            DaemonEvent::QueuesChanged
        );
        assert_eq!(
            classify_status(42, Some(REMOVED.to_string()), 0.0),
            DaemonEvent::Removed(42)
        );
    }

    #[test]
    fn ordinary_statuses_stay_row_updates() {
        assert_eq!(
            classify_status(7, Some("PAUSED".to_string()), 0.25),
            DaemonEvent::Status {
                id: 7,
                status: Some("PAUSED".to_string()),
                progress: 0.25
            }
        );
        assert_eq!(
            classify_status(7, None, 0.5),
            DaemonEvent::Status {
                id: 7,
                status: None,
                progress: 0.5
            }
        );
    }

    /// Manual smoke test against a running daemon. Run with
    /// `CDM_LIVE_TEST=1 cargo test -- --ignored live_daemon_smoke`.
    #[test]
    #[ignore = "requires a live cdm daemon"]
    fn live_daemon_smoke() {
        if std::env::var_os("CDM_LIVE_TEST").is_none() {
            return;
        }
        let mut daemon = DaemonClient::connect().expect("connect to live daemon");
        let page = daemon.page(0, ipc::LIST_PAGE_MAX).expect("fetch live page");
        let categories = daemon.categories().expect("fetch live categories");
        tracing::info!(
            "live daemon: {} rows (total {}), {} categories",
            page.rows.len(),
            page.total,
            categories.len()
        );

        // Wait for the listener subscription before triggering a broadcast.
        let deadline = std::time::Instant::now() + Duration::from_secs(3);
        let mut connected = false;
        while std::time::Instant::now() < deadline && !connected {
            while let Some(event) = daemon.try_recv() {
                tracing::info!("live event: {event:?}");
                if event == DaemonEvent::Connected {
                    connected = true;
                }
            }
            std::thread::sleep(Duration::from_millis(25));
        }
        assert!(connected, "listener did not subscribe");
        // `Connected` is announced once SUBSCRIBE is written; give the daemon
        // a moment to register it before triggering a broadcast.
        std::thread::sleep(Duration::from_millis(250));

        // Removing a seeded history row broadcasts `REMOVED` (id != 0), which
        // exercises the subscribed listener and event framing end to end.
        if daemon
            .command
            .remove_download(1, false)
            .expect("remove echo")
            .is_ok()
        {
            let deadline = std::time::Instant::now() + Duration::from_secs(3);
            let mut seen = false;
            while std::time::Instant::now() < deadline && !seen {
                while let Some(event) = daemon.try_recv() {
                    tracing::info!("live event: {event:?}");
                    if event == DaemonEvent::Removed(1) {
                        seen = true;
                    }
                }
                std::thread::sleep(Duration::from_millis(25));
            }
            assert!(seen, "listener did not deliver the REMOVED event");
        }
    }

    /// End-to-end add: start a temporary HTTP server, enqueue a real download
    /// through the daemon, and verify the file reaches disk. Requires
    /// `CDM_LIVE_TEST=1` and a temp `HOME`/`XDG_RUNTIME_DIR`; the daemon is
    /// started from `$CDM_BINARY` (or a sibling `cdm`).
    #[test]
    #[ignore = "starts a daemon and local HTTP server"]
    fn live_add_download_smoke() {
        use std::fs;
        use std::net::{TcpListener, TcpStream};

        if std::env::var_os("CDM_LIVE_TEST").is_none() {
            return;
        }

        struct HttpServer {
            child: std::process::Child,
            root: PathBuf,
            port: u16,
        }
        impl Drop for HttpServer {
            fn drop(&mut self) {
                let _ = self.child.kill();
                let _ = self.child.wait();
                let _ = fs::remove_dir_all(&self.root);
            }
        }

        let root = std::env::temp_dir().join(format!("cdm-gui-http-{}", std::process::id()));
        fs::create_dir_all(&root).expect("create HTTP root");
        fs::write(root.join("sample.bin"), b"cdm-gui live add").expect("seed HTTP file");
        for part in ["01", "02"] {
            fs::write(root.join(format!("part_{part}.bin")), part).expect("seed batch file");
        }

        let listener = TcpListener::bind("127.0.0.1:0").expect("reserve port");
        let port = listener.local_addr().expect("read port").port();
        drop(listener);

        let child = Command::new("python3")
            .args([
                "-m",
                "http.server",
                &port.to_string(),
                "--bind",
                "127.0.0.1",
                "--directory",
            ])
            .arg(&root)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .expect("start python http.server");
        let server = HttpServer { child, root, port };

        let url = format!("http://127.0.0.1:{}/sample.bin", server.port);
        let deadline = Instant::now() + Duration::from_secs(5);
        while Instant::now() < deadline && TcpStream::connect(("127.0.0.1", server.port)).is_err() {
            thread::sleep(Duration::from_millis(50));
        }

        let home = std::env::var("HOME").expect("HOME is set for the live test");
        let downloads = PathBuf::from(&home).join("Downloads");
        fs::create_dir_all(&downloads).expect("create Downloads");
        let destination = downloads.join("sample.bin");

        let mut daemon = DaemonClient::connect_or_start().expect("connect to live daemon");
        let options = AddOptions {
            auto_directory: true,
            ..AddOptions::default()
        };
        let outcome = daemon
            .add_download(&url, destination.to_str().unwrap(), &options, true)
            .expect("add request");
        assert!(
            outcome.result.is_ok(),
            "daemon rejected the add: {:?}",
            outcome.result
        );

        let deadline = Instant::now() + Duration::from_secs(15);
        let mut completed = false;
        while Instant::now() < deadline {
            let page = daemon.page(0, ipc::LIST_PAGE_MAX).expect("poll page");
            if page
                .rows
                .iter()
                .any(|row| row.url == url && row.status == "DONE")
            {
                completed = true;
                break;
            }
            thread::sleep(Duration::from_millis(100));
        }

        assert!(completed, "download did not reach DONE");
        assert_eq!(
            fs::read(&destination).expect("download file exists"),
            b"cdm-gui live add"
        );

        let mut batch = crate::model::batch::BatchAddDraft::new(downloads.display().to_string());
        batch.set_text(&format!(
            "http://127.0.0.1:{}/part_[01-02].bin",
            server.port
        ));
        let requests: Vec<_> = batch
            .preview()
            .urls()
            .iter()
            .zip(["01", "02"])
            .map(|(url, part)| {
                (
                    url.clone(),
                    downloads
                        .join(format!("part_{part}.bin"))
                        .display()
                        .to_string(),
                )
            })
            .collect();
        assert_eq!(requests.len(), 2);

        daemon
            .save_queue(&crate::model::Queue {
                name: "Batch smoke".into(),
                ..Default::default()
            })
            .expect("create batch queue");
        let queue = daemon
            .queues()
            .unwrap()
            .into_iter()
            .find(|q| q.name == "Batch smoke")
            .unwrap();
        let category = daemon
            .categories()
            .unwrap()
            .into_iter()
            .find(|c| c.id != 0)
            .unwrap();
        let outcome = add_batch(
            requests,
            AddOptions {
                queue_id: queue.id,
                category_id: category.id,
                ..Default::default()
            },
        );
        assert_eq!(outcome.added, 2, "{}", outcome.summary(0, 0));

        let deadline = Instant::now() + Duration::from_secs(15);
        loop {
            let page = daemon.page(0, ipc::LIST_PAGE_MAX).expect("poll batch");
            if batch.preview().urls().iter().all(|url| {
                page.rows.iter().any(|row| {
                    row.url == *url && row.status == "DONE" && row.category_id == category.id
                })
            }) {
                break;
            }
            assert!(
                Instant::now() < deadline,
                "batch did not reach DONE in the selected category"
            );
            thread::sleep(Duration::from_millis(100));
        }
        for part in ["01", "02"] {
            assert_eq!(
                fs::read(downloads.join(format!("part_{part}.bin"))).unwrap(),
                part.as_bytes()
            );
        }
    }

    #[test]
    fn progress_v2_is_classified_and_converted() {
        let event = EventProgressV2 {
            download_id: 3,
            bytes_received: 10,
            total_bytes: 40,
            speed_bps: 2,
            eta_seconds: 15,
            progress: 0.25,
            status: "ACTIVE".to_string(),
            error: String::new(),
        };
        assert_eq!(
            classify_progress(event),
            DaemonEvent::Progress(ProgressV2 {
                download_id: 3,
                bytes_received: 10,
                total_bytes: 40,
                speed_bps: 2,
                eta_seconds: 15,
                progress: 0.25,
                status: "ACTIVE".to_string(),
                error: String::new(),
            })
        );

        let removed = EventProgressV2 {
            download_id: 9,
            status: REMOVED.to_string(),
            ..Default::default()
        };
        assert_eq!(classify_progress(removed), DaemonEvent::Removed(9));
    }
}
