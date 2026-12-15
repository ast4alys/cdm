//! Process logging for the Rust/GPUI client.
//!
//! The line format intentionally matches the C logger in `src/utils/log.c`:
//! one text or JSON record per event, `gui.log` plus `.1`..`.N` rotation, and
//! the same state-directory rules as `src/platform/paths.c`. Diagnostics use
//! `tracing`; user-facing messages stay in the model and dialogs.

use std::env;
use std::fmt;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::panic::PanicHookInfo;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, Once, OnceLock};

use serde::ser::{Serialize, SerializeMap, SerializeStruct, Serializer};
use tracing::field::{Field, Visit};
use tracing::span::{Attributes, Id, Record as SpanRecord};
use tracing::{Event, Level, Subscriber};
use tracing_subscriber::EnvFilter;
use tracing_subscriber::fmt::format::Writer;
use tracing_subscriber::fmt::{FmtContext, FormatEvent, FormatFields, MakeWriter};
use tracing_subscriber::layer::{Context as LayerContext, SubscriberExt};
use tracing_subscriber::registry::LookupSpan;
use tracing_subscriber::util::SubscriberInitExt;

const DEFAULT_MAX_BYTES: u64 = 5 * 1024 * 1024;
const DEFAULT_MAX_FILES: u32 = 5;
const MESSAGE_MAX: usize = 4096;
const TRUNCATION_MARKER: &str = "...[truncated]";
const CONTEXT_FIELDS: [&str; 3] = ["download", "offer", "cmd"];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Format {
    Text,
    Json,
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct Record {
    timestamp: String,
    level: &'static str,
    category: String,
    pid: u64,
    tid: u64,
    context: Vec<(String, String)>,
    source: String,
    message: String,
    fields: Vec<(String, String)>,
}

impl Record {
    fn new(level: &'static str, category: &str, source: String, message: String) -> Self {
        Self {
            timestamp: timestamp_now(),
            level,
            category: category.to_string(),
            pid: std::process::id() as u64,
            tid: platform_tid(),
            context: Vec::new(),
            source,
            message,
            fields: Vec::new(),
        }
    }
}

/// Initialise the process logger once. Returns whether a file sink is active.
pub fn init() -> bool {
    static INIT: Once = Once::new();
    static ENABLED: OnceLock<bool> = OnceLock::new();
    INIT.call_once(|| {
        let enabled = init_impl();
        let _ = ENABLED.set(enabled);
    });
    ENABLED.get().copied().unwrap_or(false)
}

fn init_impl() -> bool {
    let Some(filter_spec) = env_filter_spec() else {
        return false;
    };
    let format = if env::var("CDM_LOG_FORMAT")
        .map(|value| value.eq_ignore_ascii_case("json"))
        .unwrap_or(false)
    {
        Format::Json
    } else {
        Format::Text
    };
    let stderr_configured =
        cfg!(debug_assertions) || env::var("CDM_LOG_STDERR").ok().as_deref() == Some("1");

    let path = log_path();
    let mut file_ok = false;
    let writer = match path.as_deref() {
        Some(path) => match RotatingWriter::file(
            path,
            DEFAULT_MAX_BYTES,
            DEFAULT_MAX_FILES,
            stderr_configured,
        ) {
            Ok(writer) => {
                file_ok = true;
                writer
            }
            Err(_) => RotatingWriter::disabled(true),
        },
        None => RotatingWriter::disabled(true),
    };
    let sink = Arc::clone(&writer.sink);
    install_panic_hook(sink);

    // Install the subscriber after the panic hook: a panic during subscriber
    // construction must still reach the same sink.
    let filter = EnvFilter::try_new(&filter_spec).unwrap_or_else(|_| EnvFilter::new("info"));
    let layer = tracing_subscriber::fmt::layer()
        .event_format(CdmFormat::new(format))
        .with_writer(writer);
    let _ = tracing_subscriber::registry()
        .with(filter)
        .with(layer)
        .with(ContextLayer)
        .try_init();

    if !file_ok {
        tracing::warn!("could not open the gui log file; using stderr");
    }
    file_ok
}

fn env_filter_spec() -> Option<String> {
    if let Some(level) = env::var("CDM_LOG_LEVEL")
        .ok()
        .filter(|v| !v.trim().is_empty())
    {
        if level.eq_ignore_ascii_case("off") {
            return None;
        }
        let mut spec = level;
        if let Ok(categories) = env::var("CDM_LOG")
            && !categories.trim().is_empty()
        {
            spec.push(',');
            spec.push_str(&translate_categories(&categories));
        }
        return Some(spec);
    }
    if let Ok(categories) = env::var("CDM_LOG")
        && !categories.trim().is_empty()
    {
        return Some(format!("info,{}", translate_categories(&categories)));
    }
    if let Ok(rust_log) = env::var("RUST_LOG")
        && !rust_log.trim().is_empty()
    {
        return Some(rust_log);
    }
    Some("info".to_string())
}

/// Map the C logger's category names onto Rust module targets.
fn translate_categories(spec: &str) -> String {
    spec.split(',')
        .filter_map(|pair| {
            let pair = pair.trim();
            if pair.is_empty() {
                return None;
            }
            let Some((name, level)) = pair.split_once('=') else {
                return Some(pair.to_string());
            };
            let name = name.trim();
            let mapped = if name == "gui" {
                "cdm_gui".to_string()
            } else if let Some(rest) = name.strip_prefix("gui.") {
                format!("cdm_gui::{rest}")
            } else {
                name.to_string()
            };
            Some(format!("{mapped}={}", level.trim()))
        })
        .collect::<Vec<_>>()
        .join(",")
}

fn log_path() -> Option<PathBuf> {
    if let Some(value) = env::var_os("CDM_LOG_FILE") {
        if value.is_empty() {
            return None;
        }
        return Some(PathBuf::from(value));
    }
    state_dir().map(|directory| directory.join("gui.log"))
}

/// Build the text copied by the GUI's "Copy diagnostics" action. It contains
/// connection state, project paths, and the tail of this process's log; it
/// never includes URLs, cookies, or settings values.
pub fn diagnostics(
    daemon_connected: bool,
    protocol_version: Option<u16>,
    config_version: u64,
    downloads: usize,
) -> String {
    let mut out = String::new();
    out.push_str(&format!("cdm-gui {}\n", env!("CDM_VERSION")));
    out.push_str(&format!(
        "platform: {} {}\n",
        env::consts::OS,
        env::consts::ARCH
    ));
    out.push_str(&format!(
        "daemon: {}\n",
        if daemon_connected {
            "connected"
        } else {
            "disconnected"
        }
    ));
    out.push_str(&format!(
        "daemon protocol: {}\n",
        protocol_version
            .map(|version| format!("v{version}"))
            .unwrap_or_else(|| "unavailable".to_string())
    ));
    out.push_str(&format!("config version: {config_version}\n"));
    out.push_str(&format!("downloads: {downloads}\n"));

    match log_path() {
        Some(path) => {
            let present = path.exists();
            out.push_str(&format!(
                "log file: {} ({})\n",
                path.display(),
                if present { "present" } else { "missing" }
            ));
            if present {
                out.push_str("recent gui log (last 100 lines):\n");
                if let Some(tail) = tail_lines(&path, 100) {
                    out.push_str(&tail);
                    if !tail.ends_with('\n') {
                        out.push('\n');
                    }
                }
            }
        }
        None => out.push_str("log file: (stderr only)\n"),
    }
    out
}

fn tail_lines(path: &Path, count: usize) -> Option<String> {
    let bytes = fs::read(path).ok()?;
    let text = String::from_utf8_lossy(&bytes);
    let lines = text.lines().collect::<Vec<_>>();
    let start = lines.len().saturating_sub(count);
    Some(lines[start..].join("\n"))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Platform {
    Linux,
    Macos,
    Windows,
}

fn current_platform() -> Platform {
    if cfg!(target_os = "macos") {
        Platform::Macos
    } else if cfg!(windows) {
        Platform::Windows
    } else {
        Platform::Linux
    }
}

fn absolute_path(value: Option<std::ffi::OsString>) -> Option<PathBuf> {
    let path = PathBuf::from(value?);
    path.is_absolute().then_some(path)
}

fn state_dir() -> Option<PathBuf> {
    let home = home_dir();
    let xdg_state = absolute_path(env::var_os("XDG_STATE_HOME"));
    let cdm_state = absolute_path(env::var_os("CDM_STATE_HOME"));
    let appdata = env::var_os("APPDATA").map(PathBuf::from);
    let portable = portable_root();
    resolve_state_dir(
        current_platform(),
        home.as_deref(),
        xdg_state.as_deref(),
        cdm_state.as_deref(),
        appdata.as_deref(),
        portable.as_deref(),
    )
}

fn home_dir() -> Option<PathBuf> {
    let value = if cfg!(windows) {
        env::var_os("USERPROFILE")
    } else {
        env::var_os("HOME")
    };
    value.filter(|value| !value.is_empty()).map(PathBuf::from)
}

fn portable_root() -> Option<PathBuf> {
    let executable = env::current_exe().ok()?;
    let directory = executable.parent()?;
    directory
        .join("cdm.portable")
        .exists()
        .then(|| directory.join("cdm-portable"))
}

#[allow(clippy::too_many_arguments)]
fn resolve_state_dir(
    platform: Platform,
    home: Option<&Path>,
    xdg_state: Option<&Path>,
    cdm_state: Option<&Path>,
    appdata: Option<&Path>,
    portable_root: Option<&Path>,
) -> Option<PathBuf> {
    if let Some(path) = cdm_state {
        return Some(path.to_path_buf());
    }
    if let Some(root) = portable_root {
        return Some(join_platform(platform, root, "state"));
    }
    match platform {
        Platform::Linux => {
            if let Some(xdg) = xdg_state {
                Some(join_platform(platform, xdg, "cdm"))
            } else {
                home.map(|home| join_platform(platform, home, ".local/state/cdm"))
            }
        }
        Platform::Macos => home.map(|home| join_platform(platform, home, "Library/Logs/cdm")),
        Platform::Windows => appdata.map(|appdata| join_platform(platform, appdata, "cdm")),
    }
}

/// Join with the separator of the target platform, so the shared path fixture
/// can compare rows for every platform on the same test host.
fn join_platform(platform: Platform, base: &Path, suffix: &str) -> PathBuf {
    if platform == current_platform() {
        return base.join(suffix);
    }
    let mut value = base.as_os_str().to_os_string();
    value.push(if platform == Platform::Windows {
        "\\"
    } else {
        "/"
    });
    value.push(suffix);
    PathBuf::from(value)
}

/// `Arc<Mutex<Sink>>` plus the stderr preference; shared by every event writer.
struct RotatingWriter {
    sink: Arc<Mutex<Sink>>,
    stderr_copy: bool,
}

impl RotatingWriter {
    fn file(path: &Path, max_bytes: u64, max_files: u32, stderr_copy: bool) -> io::Result<Self> {
        let sink = Sink::open(path, max_bytes, max_files)?;
        Ok(Self {
            sink: Arc::new(Mutex::new(sink)),
            stderr_copy,
        })
    }

    fn disabled(stderr_copy: bool) -> Self {
        Self {
            sink: Arc::new(Mutex::new(Sink::disabled())),
            stderr_copy,
        }
    }
}

impl<'a> MakeWriter<'a> for RotatingWriter {
    type Writer = SinkWriter;

    fn make_writer(&'a self) -> Self::Writer {
        SinkWriter {
            sink: Arc::clone(&self.sink),
            stderr_copy: self.stderr_copy,
            buffer: Vec::new(),
        }
    }
}

struct SinkWriter {
    sink: Arc<Mutex<Sink>>,
    stderr_copy: bool,
    buffer: Vec<u8>,
}

impl SinkWriter {
    fn commit(&mut self) -> io::Result<()> {
        if self.buffer.is_empty() {
            return Ok(());
        }
        let bytes = std::mem::take(&mut self.buffer);
        let wrote_file = self
            .sink
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .write_bytes(&bytes);
        if self.stderr_copy || !wrote_file {
            let _ = io::stderr().write_all(&bytes);
            let _ = io::stderr().flush();
        }
        Ok(())
    }
}

impl Write for SinkWriter {
    fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
        self.buffer.extend_from_slice(bytes);
        Ok(bytes.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        self.commit()
    }
}

impl Drop for SinkWriter {
    fn drop(&mut self) {
        let _ = self.commit();
    }
}

struct Sink {
    path: PathBuf,
    file: Option<File>,
    bytes: u64,
    max_bytes: u64,
    max_files: u32,
}

impl Sink {
    fn open(path: &Path, max_bytes: u64, max_files: u32) -> io::Result<Self> {
        ensure_parent(path)?;
        let file = open_append(path)?;
        let bytes = file.metadata().map(|meta| meta.len()).unwrap_or(0);
        Ok(Self {
            path: path.to_path_buf(),
            file: Some(file),
            bytes,
            max_bytes,
            max_files,
        })
    }

    fn disabled() -> Self {
        Self {
            path: PathBuf::new(),
            file: None,
            bytes: 0,
            max_bytes: 0,
            max_files: 0,
        }
    }

    /// Returns false when the file is unavailable or a rotation failed.
    fn write_bytes(&mut self, bytes: &[u8]) -> bool {
        if self.file.is_none() {
            return false;
        }
        let mut rotation_failed = false;
        if self.max_bytes > 0
            && self.bytes > 0
            && self.bytes.saturating_add(bytes.len() as u64) > self.max_bytes
            && !self.rotate()
        {
            rotation_failed = true;
        }
        if let Some(file) = self.file.as_mut() {
            if file.write_all(bytes).is_err() {
                return false;
            }
            let _ = file.flush();
            self.bytes = self.bytes.saturating_add(bytes.len() as u64);
        } else {
            return false;
        }
        if rotation_failed {
            let warning = Record::new(
                "WARN",
                "gui",
                "logging.rs:0".to_string(),
                format!("could not rotate log file {}", self.path.display()),
            );
            let line = render_text(&warning);
            if let Some(file) = self.file.as_mut() {
                let _ = file.write_all(line.as_bytes());
                let _ = file.flush();
                self.bytes = self.bytes.saturating_add(line.len() as u64);
            }
        }
        true
    }

    fn rotate(&mut self) -> bool {
        if self.path.as_os_str().is_empty() {
            return false;
        }
        if let Some(file) = self.file.take() {
            let _ = file.sync_data();
            drop(file);
        }

        let target = self.max_files;
        let base = self.path.clone();
        if target == 0 {
            let _ = fs::remove_file(&base);
        } else {
            let _ = fs::remove_file(backup_path(&base, target));
            for index in (1..target).rev() {
                let from = backup_path(&base, index);
                let to = backup_path(&base, index + 1);
                if !from.exists() {
                    continue;
                }
                let _ = fs::rename(&from, &to);
            }
            if base.exists() {
                let _ = fs::rename(&base, backup_path(&base, 1));
            }
        }

        match open_append(&base) {
            Ok(file) => {
                self.file = Some(file);
                self.bytes = self
                    .file
                    .as_ref()
                    .and_then(|file| file.metadata().ok())
                    .map(|meta| meta.len())
                    .unwrap_or(0);
                if target > 0 {
                    for index in target + 1..=target.saturating_add(64) {
                        if fs::remove_file(backup_path(&base, index)).is_err() {
                            break;
                        }
                    }
                }
                true
            }
            Err(_) => {
                self.file = None;
                false
            }
        }
    }
}

fn ensure_parent(path: &Path) -> io::Result<()> {
    if let Some(parent) = path.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
        }
    }
    Ok(())
}

fn open_append(path: &Path) -> io::Result<File> {
    let mut options = OpenOptions::new();
    options.create(true).append(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let file = options.open(path)?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(path, fs::Permissions::from_mode(0o600));
    }
    Ok(file)
}

fn backup_path(base: &Path, index: u32) -> PathBuf {
    let mut value = base.as_os_str().to_os_string();
    value.push(format!(".{index}"));
    PathBuf::from(value)
}

fn install_panic_hook(sink: Arc<Mutex<Sink>>) {
    static INSTALLED: Once = Once::new();
    INSTALLED.call_once(|| {
        let previous = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info: &PanicHookInfo<'_>| {
            let backtrace = if env::var_os("RUST_BACKTRACE").is_some() {
                "available"
            } else {
                "unavailable"
            };
            let source = info
                .location()
                .map(|location| format!("{}:{}", basename(location.file()), location.line()))
                .unwrap_or_else(|| "?:0".to_string());
            let record = Record::new(
                "ERROR",
                "gui",
                source,
                format!("panic: {} (backtrace: {backtrace})", panic_message(info)),
            );
            let line = render_text(&record);
            if let Ok(mut sink) = sink.try_lock() {
                let _ = sink.write_bytes(line.as_bytes());
            } else {
                let _ = io::stderr().write_all(line.as_bytes());
            }
            previous(info);
        }));
    });
}

fn panic_message(info: &PanicHookInfo<'_>) -> String {
    if let Some(message) = info.payload().downcast_ref::<&str>() {
        (*message).to_string()
    } else if let Some(message) = info.payload().downcast_ref::<String>() {
        message.clone()
    } else {
        info.to_string()
    }
}

/// Formatter used by `tracing_subscriber::fmt`.
struct CdmFormat {
    format: Format,
}

impl CdmFormat {
    fn new(format: Format) -> Self {
        Self { format }
    }
}

impl<S, N> FormatEvent<S, N> for CdmFormat
where
    S: Subscriber + for<'a> LookupSpan<'a>,
    N: for<'a> FormatFields<'a> + 'static,
{
    fn format_event(
        &self,
        ctx: &FmtContext<'_, S, N>,
        mut writer: Writer<'_>,
        event: &Event<'_>,
    ) -> fmt::Result {
        let metadata = event.metadata();
        let mut visitor = EventVisitor::default();
        event.record(&mut visitor);
        let mut record = Record::new(
            level_name(metadata.level()),
            category(metadata.target()),
            source(metadata.file(), metadata.line()),
            visitor.message.unwrap_or_default(),
        );
        record.context = context_from_scope(ctx);
        record.fields = visitor.fields;
        match self.format {
            Format::Text => writer.write_str(&render_text(&record)),
            Format::Json => writer.write_str(&render_json(&record)),
        }
    }
}

fn level_name(level: &Level) -> &'static str {
    match *level {
        Level::ERROR => "ERROR",
        Level::WARN => "WARN",
        Level::INFO => "INFO",
        Level::DEBUG | Level::TRACE => "DEBUG",
    }
}

fn category(target: &str) -> &'static str {
    match target {
        "cdm_gui::ipc" => "gui.ipc",
        "cdm_gui::model" => "gui.model",
        "cdm_gui::ui" => "gui.ui",
        "cdm_gui::daemon" => "gui.daemon",
        _ => "gui",
    }
}

fn source(file: Option<&str>, line: Option<u32>) -> String {
    format!("{}:{}", basename(file.unwrap_or("?")), line.unwrap_or(0))
}

fn basename(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

fn context_from_scope<S, N>(ctx: &FmtContext<'_, S, N>) -> Vec<(String, String)>
where
    S: Subscriber + for<'a> LookupSpan<'a>,
    N: for<'a> FormatFields<'a> + 'static,
{
    let Some(scope) = ctx.event_scope() else {
        return Vec::new();
    };
    let mut context = Vec::new();
    for span in scope.from_root() {
        if let Some(fields) = span.extensions().get::<ContextFields>() {
            for (key, value) in &fields.0 {
                if let Some(existing) = context.iter_mut().find(|(name, _)| name == key) {
                    *existing = (key.clone(), value.clone());
                } else {
                    context.push((key.clone(), value.clone()));
                }
            }
        }
    }
    context
}

#[derive(Default)]
struct EventVisitor {
    message: Option<String>,
    fields: Vec<(String, String)>,
}

impl Visit for EventVisitor {
    fn record_str(&mut self, field: &Field, value: &str) {
        if field.name() == "message" {
            self.message = Some(value.to_string());
        } else {
            self.fields
                .push((field.name().to_string(), value.to_string()));
        }
    }

    fn record_debug(&mut self, field: &Field, value: &dyn fmt::Debug) {
        let value = format!("{value:?}");
        if field.name() == "message" {
            self.message = Some(value);
        } else {
            self.fields.push((field.name().to_string(), value));
        }
    }
}

#[derive(Default)]
struct ContextVisitor {
    fields: Vec<(String, String)>,
}

impl Visit for ContextVisitor {
    fn record_str(&mut self, field: &Field, value: &str) {
        if CONTEXT_FIELDS.contains(&field.name()) {
            self.fields
                .push((field.name().to_string(), value.to_string()));
        }
    }

    fn record_debug(&mut self, field: &Field, value: &dyn fmt::Debug) {
        if CONTEXT_FIELDS.contains(&field.name()) {
            self.fields
                .push((field.name().to_string(), format!("{value:?}")));
        }
    }
}

#[derive(Default)]
struct ContextFields(Vec<(String, String)>);

/// Copies `download=`, `offer=`, and `cmd=` span fields into a per-span
/// extension that [`CdmFormat`] can read without touching field formatting.
struct ContextLayer;

impl<S> tracing_subscriber::Layer<S> for ContextLayer
where
    S: Subscriber + for<'a> LookupSpan<'a>,
{
    fn on_new_span(&self, attrs: &Attributes<'_>, id: &Id, ctx: LayerContext<'_, S>) {
        let mut visitor = ContextVisitor::default();
        attrs.record(&mut visitor);
        if let Some(span) = ctx.span(id) {
            span.extensions_mut().insert(ContextFields(visitor.fields));
        }
    }

    fn on_record(&self, id: &Id, values: &SpanRecord<'_>, ctx: LayerContext<'_, S>) {
        let mut visitor = ContextVisitor::default();
        values.record(&mut visitor);
        if let Some(span) = ctx.span(id)
            && let Some(fields) = span.extensions_mut().get_mut::<ContextFields>()
        {
            for (key, value) in visitor.fields {
                if let Some(existing) = fields.0.iter_mut().find(|(name, _)| *name == key) {
                    existing.1 = value;
                } else {
                    fields.0.push((key, value));
                }
            }
        }
    }
}

fn render_text(record: &Record) -> String {
    let (message, _) = prepare_message(&record.message);
    let mut out = String::new();
    out.push_str(&record.timestamp);
    out.push(' ');
    out.push_str(&format!("{:<5}", record.level));
    out.push(' ');
    out.push_str(&record.category);
    out.push_str(&format!(" pid={} tid={}", record.pid, record.tid));
    append_context_text(&mut out, &record.context);
    out.push(' ');
    out.push_str(&record.source);
    out.push(' ');
    append_text_value(&mut out, &message);
    append_fields_text(&mut out, &record.fields);
    out.push('\n');
    out
}

fn append_context_text(out: &mut String, context: &[(String, String)]) {
    if context.is_empty() {
        return;
    }
    out.push_str(" [");
    for (index, (key, value)) in context.iter().enumerate() {
        if index > 0 {
            out.push(' ');
        }
        out.push_str(key);
        out.push('=');
        append_text_value(out, value);
    }
    out.push(']');
}

fn append_fields_text(out: &mut String, fields: &[(String, String)]) {
    for (key, value) in fields {
        out.push(' ');
        out.push_str(key);
        out.push('=');
        append_text_value(out, value);
    }
}

fn append_text_value(out: &mut String, value: &str) {
    for character in value.chars() {
        if character < ' ' || character == '\u{7f}' {
            out.push(' ');
        } else {
            out.push(character);
        }
    }
}

fn render_json(record: &Record) -> String {
    let (message, truncated) = prepare_message(&record.message);
    let value = JsonRecord {
        ts: &record.timestamp,
        level: record.level,
        cat: &record.category,
        pid: record.pid,
        tid: record.tid,
        ctx: &record.context,
        src: &record.source,
        msg: &message,
        truncated,
        fields: &record.fields,
    };
    let mut line = serde_json::to_string(&value).unwrap_or_default();
    line.push('\n');
    line
}

fn prepare_message(message: &str) -> (String, bool) {
    let replaced = message.replace(['\r', '\n'], " ");
    if replaced.len() <= MESSAGE_MAX {
        return (replaced, false);
    }
    let mut end = MESSAGE_MAX;
    while end > 0 && !replaced.is_char_boundary(end) {
        end -= 1;
    }
    let mut output = replaced[..end].to_string();
    output.push_str(TRUNCATION_MARKER);
    (output, true)
}

struct JsonRecord<'a> {
    ts: &'a str,
    level: &'a str,
    cat: &'a str,
    pid: u64,
    tid: u64,
    ctx: &'a [(String, String)],
    src: &'a str,
    msg: &'a str,
    truncated: bool,
    fields: &'a [(String, String)],
}

impl Serialize for JsonRecord<'_> {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        let mut state = serializer.serialize_struct(
            "Record",
            if self.truncated {
                if self.fields.is_empty() { 9 } else { 10 }
            } else if self.fields.is_empty() {
                8
            } else {
                9
            },
        )?;
        state.serialize_field("ts", self.ts)?;
        state.serialize_field("level", self.level)?;
        state.serialize_field("cat", self.cat)?;
        state.serialize_field("pid", &self.pid)?;
        state.serialize_field("tid", &self.tid)?;
        state.serialize_field("ctx", &JsonContext(self.ctx))?;
        state.serialize_field("src", self.src)?;
        state.serialize_field("msg", self.msg)?;
        if self.truncated {
            state.serialize_field("truncated", &true)?;
        }
        if !self.fields.is_empty() {
            state.serialize_field("fields", &JsonContext(self.fields))?;
        }
        state.end()
    }
}

struct JsonContext<'a>(&'a [(String, String)]);

impl Serialize for JsonContext<'_> {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        let mut map = serializer.serialize_map(Some(self.0.len()))?;
        for (key, value) in self.0 {
            map.serialize_entry(key, value)?;
        }
        map.end()
    }
}

// Timestamp ---------------------------------------------------------------

fn timestamp_now() -> String {
    #[cfg(unix)]
    {
        timestamp_unix()
    }
    #[cfg(windows)]
    {
        timestamp_windows()
    }
    #[cfg(not(any(unix, windows)))]
    {
        "1970-01-01T00:00:00.000Z".to_string()
    }
}

#[cfg(unix)]
fn timestamp_unix() -> String {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    let seconds = now.as_secs() as libc::time_t;
    let millis = now.subsec_millis();
    let mut local: libc::tm = unsafe { std::mem::zeroed() };
    if unsafe { libc::localtime_r(&seconds, &mut local) }.is_null() {
        return timestamp_utc(seconds, millis);
    }
    let offset = local.tm_gmtoff as i32;
    format_timestamp(
        local.tm_year + 1900,
        local.tm_mon + 1,
        local.tm_mday,
        local.tm_hour,
        local.tm_min,
        local.tm_sec,
        millis,
        offset,
    )
}

#[cfg(unix)]
fn timestamp_utc(seconds: libc::time_t, millis: u32) -> String {
    let mut utc: libc::tm = unsafe { std::mem::zeroed() };
    if unsafe { libc::gmtime_r(&seconds, &mut utc) }.is_null() {
        return "1970-01-01T00:00:00.000Z".to_string();
    }
    format_timestamp(
        utc.tm_year + 1900,
        utc.tm_mon + 1,
        utc.tm_mday,
        utc.tm_hour,
        utc.tm_min,
        utc.tm_sec,
        millis,
        0,
    )
}

#[cfg(windows)]
fn timestamp_windows() -> String {
    use windows_sys::Win32::Foundation::SYSTEMTIME;
    use windows_sys::Win32::System::SystemInformation::GetLocalTime;
    use windows_sys::Win32::System::SystemServices::TIME_ZONE_ID_DAYLIGHT;
    use windows_sys::Win32::System::Time::{GetTimeZoneInformation, TIME_ZONE_INFORMATION};

    let mut now: SYSTEMTIME = unsafe { std::mem::zeroed() };
    unsafe {
        GetLocalTime(&mut now);
    }
    let mut zone: TIME_ZONE_INFORMATION = unsafe { std::mem::zeroed() };
    let zone_id = unsafe { GetTimeZoneInformation(&mut zone) };
    let bias_minutes = if zone_id == TIME_ZONE_ID_DAYLIGHT {
        zone.Bias + zone.DaylightBias
    } else {
        zone.Bias + zone.StandardBias
    };
    let offset = -bias_minutes * 60;
    format_timestamp(
        i32::from(now.wYear),
        i32::from(now.wMonth),
        i32::from(now.wDay),
        i32::from(now.wHour),
        i32::from(now.wMinute),
        i32::from(now.wSecond),
        u32::from(now.wMilliseconds),
        offset,
    )
}

#[allow(clippy::too_many_arguments)]
fn format_timestamp(
    year: i32,
    month: i32,
    day: i32,
    hour: i32,
    minute: i32,
    second: i32,
    millis: u32,
    offset_seconds: i32,
) -> String {
    if !(-12 * 3600..=14 * 3600).contains(&offset_seconds) {
        return format!(
            "{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{millis:03}Z"
        );
    }
    if offset_seconds == 0 {
        return format!(
            "{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{millis:03}Z"
        );
    }
    let sign = if offset_seconds < 0 { '-' } else { '+' };
    let absolute = offset_seconds.abs();
    format!(
        "{year:04}-{month:02}-{day:02}T{hour:02}:{minute:02}:{second:02}.{millis:03}{sign}{:02}:{:02}",
        absolute / 3600,
        (absolute % 3600) / 60
    )
}

// Thread id ---------------------------------------------------------------

#[cfg(target_os = "linux")]
fn platform_tid() -> u64 {
    unsafe { libc::gettid() as u64 }
}

#[cfg(target_os = "macos")]
fn platform_tid() -> u64 {
    let mut tid: u64 = 0;
    unsafe {
        libc::pthread_threadid_np(0, &mut tid);
    }
    tid
}

#[cfg(windows)]
fn platform_tid() -> u64 {
    use windows_sys::Win32::System::Threading::GetCurrentThreadId;
    u64::from(unsafe { GetCurrentThreadId() })
}

#[cfg(not(any(target_os = "linux", target_os = "macos", windows)))]
fn platform_tid() -> u64 {
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::time::{SystemTime, UNIX_EPOCH};

    static TEST_COUNTER: AtomicU64 = AtomicU64::new(0);

    const GOLDEN: &str = include_str!("../../tests/fixtures/log_golden.txt");
    const PATHS: &str = include_str!("../../tests/fixtures/log_paths.json");

    fn golden_record() -> Record {
        Record {
            timestamp: "2026-12-03T14:02:11.384+01:00".to_string(),
            level: "INFO",
            category: "engine".to_string(),
            pid: 1234,
            tid: 5678,
            context: vec![("download".to_string(), "42".to_string())],
            source: "engine_runner.c:394".to_string(),
            message: "Download complete: /home/u/Downloads/file.iso".to_string(),
            fields: Vec::new(),
        }
    }

    fn temp_dir() -> PathBuf {
        let counter = TEST_COUNTER.fetch_add(1, Ordering::Relaxed);
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let path = env::temp_dir().join(format!(
            "cdm-gui-log-{}-{nanos}-{counter}",
            std::process::id()
        ));
        fs::create_dir_all(&path).unwrap();
        path
    }

    #[test]
    fn golden_record_matches_the_c_fixture() {
        let mut expected = GOLDEN.lines();
        let expected_text = expected.next().unwrap();
        let expected_json = expected.next().unwrap();
        let record = golden_record();
        assert_eq!(render_text(&record), format!("{expected_text}\n"));
        assert_eq!(render_json(&record), format!("{expected_json}\n"));
    }

    #[test]
    fn categories_translate_to_rust_targets() {
        assert_eq!(
            translate_categories("gui.ipc=debug, gui=warn, engine=debug"),
            "cdm_gui::ipc=debug,cdm_gui=warn,engine=debug"
        );
    }

    #[test]
    fn timestamp_uses_colons_and_z_for_utc() {
        assert_eq!(
            format_timestamp(2026, 12, 3, 14, 2, 11, 384, 3600),
            "2026-12-03T14:02:11.384+01:00"
        );
        assert_eq!(
            format_timestamp(2026, 12, 3, 14, 2, 11, 384, -8 * 3600),
            "2026-12-03T14:02:11.384-08:00"
        );
        assert_eq!(
            format_timestamp(2026, 12, 3, 14, 2, 11, 384, 0),
            "2026-12-03T14:02:11.384Z"
        );
    }

    #[test]
    fn message_truncation_and_newlines_match_c() {
        let mut record = golden_record();
        record.message = format!("first\nsecond{}", "x".repeat(MESSAGE_MAX));
        let text = render_text(&record);
        assert_eq!(text.matches('\n').count(), 1);
        assert!(text.contains("first second"));
        assert!(text.contains(TRUNCATION_MARKER));

        let json = render_json(&record);
        let value: serde_json::Value = serde_json::from_str(json.trim()).unwrap();
        assert_eq!(value["truncated"], true);
        assert!(value["msg"].as_str().unwrap().contains(TRUNCATION_MARKER));
    }

    #[test]
    fn json_escapes_quotes_backslashes_and_controls() {
        let mut record = golden_record();
        record.context.clear();
        record.message = "quote \" slash \\ tab\tcontrol\u{1}".to_string();
        let json = render_json(&record);
        let value: serde_json::Value = serde_json::from_str(json.trim()).unwrap();
        assert_eq!(value["msg"], "quote \" slash \\ tab\tcontrol\u{1}");
    }

    #[test]
    fn rotation_creates_numbered_backups_and_cleans_the_old_limit() {
        let directory = temp_dir();
        let path = directory.join("gui.log");
        {
            let writer = RotatingWriter::file(&path, 1024, 3, false).unwrap();
            for index in 0..200 {
                let mut stream = writer.make_writer();
                writeln!(
                    stream,
                    "rotation line {index:03} padding padding padding padding"
                )
                .unwrap();
                stream.flush().unwrap();
            }
        }
        for index in 1..=3 {
            assert!(backup_path(&path, index).exists(), "missing .{index}");
        }
        assert!(!backup_path(&path, 4).exists());

        {
            let writer = RotatingWriter::file(&path, 1024, 2, false).unwrap();
            for index in 0..200 {
                let mut stream = writer.make_writer();
                writeln!(stream, "second rotation line {index:03} padding padding").unwrap();
                stream.flush().unwrap();
            }
        }
        assert!(backup_path(&path, 2).exists());
        assert!(!backup_path(&path, 3).exists());

        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(&path).unwrap().permissions().mode() & 0o777;
            assert_eq!(mode, 0o600);
        }
        let _ = fs::remove_dir_all(directory);
    }

    #[test]
    fn state_paths_match_the_shared_golden_table() {
        let cases: Vec<serde_json::Value> = serde_json::from_str(PATHS).unwrap();
        for case in cases {
            let platform = match case["os"].as_str().unwrap() {
                "linux" => Platform::Linux,
                "macos" => Platform::Macos,
                "windows" => Platform::Windows,
                other => panic!("unknown platform {other}"),
            };
            let home = case["home"].as_str().map(PathBuf::from);
            let xdg = case["xdg_state"].as_str().map(PathBuf::from);
            let cdm = case["cdm_state"].as_str().map(PathBuf::from);
            let appdata = case["appdata"].as_str().map(PathBuf::from);
            let portable = case["portable"].as_str().map(PathBuf::from);
            let expected = case["expected"].as_str().unwrap();
            let actual = resolve_state_dir(
                platform,
                home.as_deref(),
                xdg.as_deref(),
                cdm.as_deref(),
                appdata.as_deref(),
                portable.as_deref(),
            );
            assert_eq!(
                actual
                    .as_deref()
                    .map(|path| path.to_string_lossy().into_owned()),
                Some(expected.to_string()),
                "case {case:?}"
            );
        }
    }
}
