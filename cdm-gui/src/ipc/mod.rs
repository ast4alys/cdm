//! Client for the cdm daemon's local IPC protocol.
//!
//! The wire format is defined by `src/platform/ipc_protocol.h` and
//! `src/platform/ipc_socket.c`. It is deliberately a *local, same-ABI*
//! protocol: integers and floats use native byte order and native alignment,
//! and the C `MsgType` enum is four bytes wide on the supported Linux ABI.
//!
//! # Framing
//!
//! Requests and asynchronous events start with an eight-byte header:
//!
//! ```text
//! offset 0  u32 length   payload bytes, excluding the header
//! offset 4  u32 type     MsgType discriminant
//! offset 8  payload
//! ```
//!
//! Command replies are **unframed**; their exact layout depends on the
//! message type (see each `encode_*` / `decode_*` function). Strings are
//! length-prefixed without a trailing NUL: `u32 length` followed by exactly
//! `length` bytes.
//!
//! # Version negotiation
//!
//! [`IpcClient::connect`] performs the `MSG_HELLO` exchange and remembers the
//! daemon's protocol version. On Unix, a failed HELLO can indicate an old
//! daemon, so the client reconnects and assumes protocol v1, mirroring
//! `ipc_client_connect_compatible()` in the C client. Higher-level requests
//! select the newest message variant the daemon understands.
//!
//! # Concurrency
//!
//! A single connection is request/response oriented, so methods take
//! `&mut self`. If a request fails mid-reply the stream is out of sync; call
//! [`IpcClient::reconnect`] (or drop the client) before sending more commands.

// The client mirrors the daemon's full command surface; not every request is
// used by the desktop UI yet.
#![allow(dead_code)]

pub mod browser;
mod transport;

use serde_json::{Map, Value};
use std::fmt;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::{Arc, atomic::AtomicBool};
use std::time::Duration;

/// Protocol version advertised by this client's build of the daemon.
pub const PROTOCOL_VERSION: u16 = 25;

/// Maximum request payload accepted by the daemon (`IPC_MAX_FRAME_SIZE`).
pub const MAX_FRAME_SIZE: u32 = 32 * 1024;

/// Maximum URL length in bytes, including the C-side NUL (`IPC_MAX_URL_LEN`).
pub const MAX_URL_LEN: usize = 2048;

/// Maximum destination-path length in bytes, including NUL (`IPC_MAX_PATH_LEN`).
pub const MAX_PATH_LEN: usize = 1024;

/// Capacity of a download status string, including the C-side NUL.
pub const MAX_STATUS_LEN: usize = 16;

/// The daemon caps `MSG_LIST_ALL` at this many rows (`IPC_LIST_ALL_MAX`).
pub const LIST_ALL_MAX: u32 = 200;

/// The daemon caps one page at this many rows (`IPC_LIST_PAGE_MAX`).
pub const LIST_PAGE_MAX: u32 = 500;

/// `IPC_CATEGORY_MAX`: upper bound on category rows.
pub const MAX_CATEGORIES: u32 = 256;

/// Native size of `IpcProgressV2` on the supported Linux ABI.
///
/// The C struct is `{u32, u64, u64, u64, u64, f32, char[24], char[256]}` with
/// four bytes of padding after `download_id` and four trailing bytes.
pub const PROGRESS_V2_SIZE: usize = 328;

/// Native size of `IpcCategoryV1` on the supported Linux ABI.
pub const CATEGORY_V1_SIZE: usize = 1680;

/// Capacity of `IpcProgressV2.status`, including the C-side NUL.
pub const MAX_V2_STATUS_LEN: usize = 24;

/// Capacity of `IpcProgressV2.error`, including the C-side NUL.
pub const MAX_V2_ERROR_LEN: usize = 256;

/// The daemon parses add options into an 8192-byte stack buffer.
const MAX_OPTIONS_JSON: usize = 8192;

/// Default connect / read / write timeout used by [`IpcClient::connect`].
pub const DEFAULT_TIMEOUT: Duration = Duration::from_millis(5000);

/// Message discriminants from `MsgType` in `src/platform/ipc_protocol.h`.
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum MsgType {
    AddDownload = 1,
    Pause = 2,
    Resume = 3,
    Cancel = 4,
    List = 5,
    StatusEvent = 6,
    ProgressEvent = 7,
    Subscribe = 8,
    ListAll = 9,
    GetDetails = 10,
    ReloadConfig = 11,
    BrowserOffer = 12,
    BrowserGetOffer = 13,
    BrowserConfirm = 14,
    BrowserDismiss = 15,
    BrowserSubscribeProgress = 16,
    BrowserProgressEvent = 17,
    AddDownloadAuto = 32,
    StatusEventV2 = 33,
    SubscribeV2 = 34,
    ListPage = 35,
    ListPageWithSize = 36,
    GetDetailsV2 = 37,
    RefreshUrl = 40,
    Hello = 41,
    AddDownloadV2 = 42,
    BrowserConfirmV2 = 43,
    RemoveDownload = 44,
    QueueList = 45,
    QueueCreate = 46,
    QueueUpdate = 47,
    QueueDelete = 48,
    QueueReorder = 49,
    AddDownloadV3 = 50,
    CategoryListV1 = 51,
    CategoryCreateV1 = 52,
    CategoryUpdateV1 = 53,
    CategoryDeleteV1 = 54,
    ListPageWithCategoryV1 = 55,
    BrowserOfferV2 = 56,
    BrowserContextInfoV1 = 57,
    BrowserKindInfoV1 = 58,
    BrowserSiteCapabilityV1 = 59,
    BrowserConfirmSiteV1 = 60,
    ImportJsonV1 = 61,
    ExportPageV1 = 62,
    BrowserOfferFormatV1 = 63,
    BrowserFormatInfoV1 = 64,
    BrowserOfferPublicFormatV1 = 65,
    BrowserOfferYoutubeV1 = 66,
    BrowserOfferYoutubeV2 = 67,
    ConfigGetV1 = 68,
    ConfigSetV1 = 69,
    ConfigSchemaV1 = 70,
    ConfigChangedV1 = 71,
    UpdateStatusV1 = 72,
    UpdateCheckV1 = 73,
    UpdateDownloadV1 = 74,
    UpdateApplyV1 = 75,
    UpdateAvailableV1 = 76,
    BrowserOfferSubscribeV1 = 77,
    BrowserOfferEventV1 = 78,
    BrowserMediaInfoV1 = 79,
    BrowserOfferMediaV3 = 80,
    BrowserConfirmMediaV1 = 81,
    BrowserConfirmAutoV1 = 82,
    ReplaceAddressV1 = 83,
    RefreshWaitV1 = 84,
    AddDownloadV4 = 85,
    BrowserConfirmCategoryV1 = 86,
    AssignCategoryV1 = 87,
    ListPageWithCategoryV2 = 88,
    SetSpeedLimitV1 = 89,
    QueueListV2 = 90,
    QueueCreateV2 = 91,
    QueueUpdateV2 = 92,
    AddDownloadMirrorsV1 = 93,
    MirrorAddV1 = 94,
    MirrorRemoveV1 = 95,
    MirrorListV1 = 96,
    GetDetailsV3 = 97,
    ManifestProbeV1 = 98,
    AddManifestV1 = 99,
}

impl TryFrom<u32> for MsgType {
    type Error = IpcError;

    fn try_from(value: u32) -> Result<Self> {
        use MsgType::*;
        Ok(match value {
            1 => AddDownload,
            2 => Pause,
            3 => Resume,
            4 => Cancel,
            5 => List,
            6 => StatusEvent,
            7 => ProgressEvent,
            8 => Subscribe,
            9 => ListAll,
            10 => GetDetails,
            11 => ReloadConfig,
            12 => BrowserOffer,
            13 => BrowserGetOffer,
            14 => BrowserConfirm,
            15 => BrowserDismiss,
            16 => BrowserSubscribeProgress,
            17 => BrowserProgressEvent,
            32 => AddDownloadAuto,
            33 => StatusEventV2,
            34 => SubscribeV2,
            35 => ListPage,
            36 => ListPageWithSize,
            37 => GetDetailsV2,
            40 => RefreshUrl,
            41 => Hello,
            42 => AddDownloadV2,
            43 => BrowserConfirmV2,
            44 => RemoveDownload,
            45 => QueueList,
            46 => QueueCreate,
            47 => QueueUpdate,
            48 => QueueDelete,
            49 => QueueReorder,
            50 => AddDownloadV3,
            51 => CategoryListV1,
            52 => CategoryCreateV1,
            53 => CategoryUpdateV1,
            54 => CategoryDeleteV1,
            55 => ListPageWithCategoryV1,
            56 => BrowserOfferV2,
            57 => BrowserContextInfoV1,
            58 => BrowserKindInfoV1,
            59 => BrowserSiteCapabilityV1,
            60 => BrowserConfirmSiteV1,
            61 => ImportJsonV1,
            62 => ExportPageV1,
            63 => BrowserOfferFormatV1,
            64 => BrowserFormatInfoV1,
            65 => BrowserOfferPublicFormatV1,
            66 => BrowserOfferYoutubeV1,
            67 => BrowserOfferYoutubeV2,
            68 => ConfigGetV1,
            69 => ConfigSetV1,
            70 => ConfigSchemaV1,
            71 => ConfigChangedV1,
            72 => UpdateStatusV1,
            73 => UpdateCheckV1,
            74 => UpdateDownloadV1,
            75 => UpdateApplyV1,
            76 => UpdateAvailableV1,
            77 => BrowserOfferSubscribeV1,
            78 => BrowserOfferEventV1,
            79 => BrowserMediaInfoV1,
            80 => BrowserOfferMediaV3,
            81 => BrowserConfirmMediaV1,
            82 => BrowserConfirmAutoV1,
            83 => ReplaceAddressV1,
            84 => RefreshWaitV1,
            85 => AddDownloadV4,
            86 => BrowserConfirmCategoryV1,
            87 => AssignCategoryV1,
            88 => ListPageWithCategoryV2,
            89 => SetSpeedLimitV1,
            90 => QueueListV2,
            91 => QueueCreateV2,
            92 => QueueUpdateV2,
            93 => AddDownloadMirrorsV1,
            94 => MirrorAddV1,
            95 => MirrorRemoveV1,
            96 => MirrorListV1,
            97 => GetDetailsV3,
            98 => ManifestProbeV1,
            99 => AddManifestV1,
            other => return Err(IpcError::Protocol(format!("unknown message type {other}"))),
        })
    }
}

/// The eight-byte request/event header.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MsgHeader {
    /// Payload bytes, excluding this header.
    pub length: u32,
    pub msg_type: MsgType,
}

/// Result byte returned by most mutating commands.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum IpcResult {
    Ok = 0,
    NotFound = 1,
    Rejected = 2,
    Error = 3,
}

impl IpcResult {
    pub fn is_ok(self) -> bool {
        self == IpcResult::Ok
    }

    pub fn as_str(self) -> &'static str {
        match self {
            IpcResult::Ok => "OK",
            IpcResult::NotFound => "NOT_FOUND",
            IpcResult::Rejected => "REJECTED",
            IpcResult::Error => "ERROR",
        }
    }
}

impl TryFrom<u32> for IpcResult {
    type Error = IpcError;

    fn try_from(value: u32) -> Result<Self> {
        match value {
            0 => Ok(IpcResult::Ok),
            1 => Ok(IpcResult::NotFound),
            2 => Ok(IpcResult::Rejected),
            3 => Ok(IpcResult::Error),
            other => Err(IpcError::Protocol(format!(
                "unknown IpcResult value {other}"
            ))),
        }
    }
}

impl fmt::Display for IpcResult {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Errors produced while talking to the daemon.
#[derive(Debug)]
pub enum IpcError {
    /// Transport failure (connect, read, write, timeout, EOF).
    Io(io::Error),
    /// The peer sent bytes this client cannot interpret.
    Protocol(String),
    /// A command completed but the daemon reported a non-OK result.
    Daemon(IpcResult),
    /// The daemon is too old for the requested command.
    Unsupported {
        feature: &'static str,
        required: u16,
        daemon: u16,
    },
}

impl fmt::Display for IpcError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            IpcError::Io(err) => write!(f, "ipc i/o error: {err}"),
            IpcError::Protocol(msg) => write!(f, "ipc protocol error: {msg}"),
            IpcError::Daemon(result) => write!(f, "daemon returned {result}"),
            IpcError::Unsupported {
                feature,
                required,
                daemon,
            } => write!(
                f,
                "{feature} requires protocol v{required}, daemon speaks v{daemon}"
            ),
        }
    }
}

impl std::error::Error for IpcError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            IpcError::Io(err) => Some(err),
            _ => None,
        }
    }
}

impl From<io::Error> for IpcError {
    fn from(err: io::Error) -> Self {
        IpcError::Io(err)
    }
}

pub type Result<T> = std::result::Result<T, IpcError>;

/// Turn a daemon result byte into `Ok(())` or [`IpcError::Daemon`].
pub fn check_result(result: IpcResult) -> Result<()> {
    if result.is_ok() {
        Ok(())
    } else {
        Err(IpcError::Daemon(result))
    }
}

/// One row of `MSG_LIST_ALL` / `MSG_LIST_PAGE_WITH_SIZE`.
#[derive(Clone, Debug, PartialEq)]
pub struct DownloadRecord {
    pub id: u32,
    pub url: String,
    pub dest_path: String,
    /// Canonical uppercase state, e.g. `ACTIVE`, `PAUSED`, `DONE`.
    pub status: String,
    /// Fraction in `0.0..=1.0`.
    pub progress: f32,
    /// Populated only by size-carrying page responses (type 36/55/62).
    pub total_size: Option<u64>,
    /// Populated only by category-carrying page responses (type 55/62).
    pub category_id: u32,
    pub error: String,
}

/// Decoded `MSG_GET_DETAILS` / `MSG_GET_DETAILS_V2` response.
///
/// The password itself is never sent by the daemon; `has_password` only says
/// whether one is stored.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DownloadDetails {
    pub mirrors: Option<Vec<MirrorRecord>>,
    pub cookie: String,
    pub referrer: String,
    pub extra_headers: String,
    pub expected_sha256: String,
    pub speed_limit_bps: u64,
    pub auth_user: String,
    pub has_password: bool,
}

pub const MAX_MIRRORS: usize = 8;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MirrorRecord {
    pub url: String,
    pub status: String,
    pub last_error: String,
}

/// One row of `MSG_CATEGORY_LIST_V1` (native `IpcCategoryV1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CategoryRecord {
    pub id: u32,
    pub name: String,
    /// Comma-separated extension list.
    pub extensions: String,
    pub default_dir: String,
    pub created_at: i64,
}

/// Decoded `MSG_STATUS_EVENT` (v1) payload.
#[derive(Clone, Debug, PartialEq)]
pub struct StatusEvent {
    pub id: u32,
    pub progress: f32,
    /// Empty when the daemon sent a status-less update.
    pub status: Option<String>,
}

/// Decoded `MSG_STATUS_EVENT_V2` payload (native `IpcProgressV2`).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct EventProgressV2 {
    pub download_id: u32,
    pub bytes_received: u64,
    /// `0` means unknown.
    pub total_bytes: u64,
    pub speed_bps: u64,
    /// [`u64::MAX`] means unknown.
    pub eta_seconds: u64,
    pub progress: f32,
    pub status: String,
    pub error: String,
}

/// An asynchronous frame received on a subscribed socket.
#[derive(Clone, Debug, PartialEq)]
pub enum IpcEvent {
    Status(StatusEvent),
    ProgressV2(EventProgressV2),
    /// The daemon's configuration changed (protocol v18+).
    ConfigChanged(Value),
    /// A release became available (protocol v19+).
    UpdateAvailable(Value),
}

/// Outcome of reading one frame from a subscribed socket.
#[derive(Clone, Debug, PartialEq)]
pub enum EventRead {
    Event(IpcEvent),
    /// A well-framed event this build does not consume (for example, the v1
    /// fallback frame a v2 daemon sends behind `MSG_STATUS_EVENT_V2`).
    Ignored,
}

/// One page of downloads plus the full database count.
#[derive(Clone, Debug, PartialEq)]
pub struct Page {
    pub total: u32,
    pub rows: Vec<DownloadRecord>,
}

/// Optional request options for [`IpcClient::add_download`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct AddOptions {
    pub mirrors: Vec<String>,
    pub cookie: Option<String>,
    pub referrer: Option<String>,
    /// Newline-delimited extra request headers.
    pub extra_headers: Option<String>,
    pub expected_sha256: Option<String>,
    /// Transfer cap in bytes per second; `0` means unlimited.
    pub speed_limit_bps: u64,
    pub negotiated_auth: bool,
    pub auth_user: Option<String>,
    pub auth_password: Option<String>,
    /// Target queue; `0` selects the default queue. Requires protocol v5.
    pub queue_id: u32,
    /// Route through the category table (type 50 only). The daemon requires
    /// `auto_filename` to be set as well.
    pub auto_directory: bool,
    pub category_id: u32,
}

/// Reply to an add-download request.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AddOutcome {
    pub result: IpcResult,
    /// New download ID, or the existing ID for a rejected duplicate.
    pub id: u32,
}

impl AddOutcome {
    /// True when the daemon rejected the request because the URL is already
    /// active; `id` then points at the existing download.
    pub fn is_duplicate(self) -> bool {
        self.result == IpcResult::Rejected && self.id != 0
    }
}

// ---------------------------------------------------------------------------
// Serialization primitives
// ---------------------------------------------------------------------------

fn push_u8(out: &mut Vec<u8>, value: u8) {
    out.push(value);
}

fn push_u32(out: &mut Vec<u8>, value: u32) {
    out.extend_from_slice(&value.to_ne_bytes());
}

fn push_u64(out: &mut Vec<u8>, value: u64) {
    out.extend_from_slice(&value.to_ne_bytes());
}

fn push_f32(out: &mut Vec<u8>, value: f32) {
    out.extend_from_slice(&value.to_ne_bytes());
}

/// Append a length-prefixed string (no trailing NUL).
fn push_string(out: &mut Vec<u8>, value: &str) {
    let bytes = value.as_bytes();
    push_u32(out, bytes.len() as u32);
    out.extend_from_slice(bytes);
}

fn encode_header(msg_type: MsgType, payload_len: u32) -> [u8; 8] {
    let mut header = [0u8; 8];
    header[..4].copy_from_slice(&payload_len.to_ne_bytes());
    header[4..].copy_from_slice(&(msg_type as u32).to_ne_bytes());
    header
}

/// Decode an eight-byte header, rejecting unknown types and oversized frames.
pub fn decode_header(bytes: &[u8]) -> Result<MsgHeader> {
    if bytes.len() < 8 {
        return Err(IpcError::Protocol(format!(
            "header needs 8 bytes, got {}",
            bytes.len()
        )));
    }
    let length = u32::from_ne_bytes(bytes[..4].try_into().unwrap());
    let msg_type = MsgType::try_from(u32::from_ne_bytes(bytes[4..8].try_into().unwrap()))?;
    if length > MAX_FRAME_SIZE {
        return Err(IpcError::Protocol(format!(
            "frame length {length} exceeds {MAX_FRAME_SIZE}"
        )));
    }
    Ok(MsgHeader { length, msg_type })
}

/// Prefix `payload` with a header, enforcing the daemon's frame limit.
fn frame(msg_type: MsgType, payload: Vec<u8>) -> Result<Vec<u8>> {
    let length = u32::try_from(payload.len())
        .map_err(|_| IpcError::Protocol("payload too large for u32".into()))?;
    if length > MAX_FRAME_SIZE {
        return Err(IpcError::Protocol(format!(
            "frame length {length} exceeds {MAX_FRAME_SIZE}"
        )));
    }
    let mut out = Vec::with_capacity(8 + payload.len());
    out.extend_from_slice(&encode_header(msg_type, length));
    out.extend_from_slice(&payload);
    Ok(out)
}

// ---------------------------------------------------------------------------
// Request encoders
// ---------------------------------------------------------------------------

/// `MSG_HELLO`: empty request, unframed `u16` version reply.
pub fn encode_hello() -> Vec<u8> {
    frame(MsgType::Hello, Vec::new()).expect("hello frame is always valid")
}

/// `MSG_LIST_ALL`: empty request, unframed count plus rows.
pub fn encode_list_all() -> Vec<u8> {
    frame(MsgType::ListAll, Vec::new()).expect("list-all frame is always valid")
}

/// `MSG_GET_DETAILS` (type 10): `u32 download_id`.
pub fn encode_get_details(id: u32) -> Vec<u8> {
    let mut payload = Vec::with_capacity(4);
    push_u32(&mut payload, id);
    frame(MsgType::GetDetails, payload).expect("details frame is always valid")
}

/// `MSG_GET_DETAILS_V2` (type 37): `u32 download_id`.
pub fn encode_get_details_v2(id: u32) -> Vec<u8> {
    let mut payload = Vec::with_capacity(4);
    push_u32(&mut payload, id);
    frame(MsgType::GetDetailsV2, payload).expect("details frame is always valid")
}

/// `MSG_LIST_PAGE_WITH_SIZE` (type 36): `u32 offset`, `u32 limit`.
pub fn encode_list_page_with_size(offset: u32, limit: u32) -> Vec<u8> {
    let mut payload = Vec::with_capacity(8);
    push_u32(&mut payload, offset);
    push_u32(&mut payload, limit);
    frame(MsgType::ListPageWithSize, payload).expect("page frame is always valid")
}

/// `MSG_LIST_PAGE_WITH_CATEGORY_V1` (type 55): `u32 offset`, `u32 limit`.
pub fn encode_list_page_with_category(offset: u32, limit: u32) -> Vec<u8> {
    let mut payload = Vec::with_capacity(8);
    push_u32(&mut payload, offset);
    push_u32(&mut payload, limit);
    frame(MsgType::ListPageWithCategoryV1, payload).expect("page frame is always valid")
}

/// `MSG_SUBSCRIBE`: empty request, no reply; subscribes to v1 status events.
pub fn encode_subscribe() -> Vec<u8> {
    frame(MsgType::Subscribe, Vec::new()).expect("subscribe frame is always valid")
}

/// `MSG_SUBSCRIBE_V2`: empty request, no reply; subscribes to v2 events.
pub fn encode_subscribe_v2() -> Vec<u8> {
    frame(MsgType::SubscribeV2, Vec::new()).expect("subscribe frame is always valid")
}

/// `MSG_RELOAD_CONFIG`: reload saved configuration without a payload.
pub fn encode_reload_config() -> Vec<u8> {
    frame(MsgType::ReloadConfig, Vec::new()).expect("reload-config frame is always valid")
}

/// `MSG_CONFIG_GET_V1`: empty request, length-prefixed JSON reply.
pub fn encode_config_get() -> Vec<u8> {
    frame(MsgType::ConfigGetV1, Vec::new()).expect("config-get frame is always valid")
}

/// `MSG_CONFIG_SET_V1`: JSON body, length-prefixed JSON reply.
pub fn encode_config_set(body: &[u8]) -> Result<Vec<u8>> {
    frame(MsgType::ConfigSetV1, body.to_vec())
}

/// `MSG_UPDATE_STATUS_V1`: empty request, length-prefixed JSON reply.
pub fn encode_update_status() -> Vec<u8> {
    frame(MsgType::UpdateStatusV1, Vec::new()).expect("update status frame is always valid")
}

/// `MSG_UPDATE_CHECK_V1`: optional `{"force":true}` body.
pub fn encode_update_check(force: bool) -> Vec<u8> {
    let payload = if force {
        br#"{"force":true}"#.to_vec()
    } else {
        Vec::new()
    };
    frame(MsgType::UpdateCheckV1, payload).expect("update check frame is always valid")
}

/// `MSG_UPDATE_DOWNLOAD_V1` (reserved for the verified-download phase).
pub fn encode_update_download() -> Vec<u8> {
    frame(MsgType::UpdateDownloadV1, Vec::new()).expect("update download frame is always valid")
}

/// `MSG_UPDATE_APPLY_V1` (reserved for the verified-apply phase).
pub fn encode_update_apply() -> Vec<u8> {
    frame(MsgType::UpdateApplyV1, Vec::new()).expect("update apply frame is always valid")
}

/// `MSG_CATEGORY_LIST_V1` (type 51): empty request, count plus raw rows.
pub fn encode_category_list_v1() -> Vec<u8> {
    frame(MsgType::CategoryListV1, Vec::new()).expect("category frame is always valid")
}

/// `MSG_QUEUE_LIST` (type 45): empty request, count plus raw `Queue` rows.
pub fn encode_queue_list() -> Vec<u8> {
    frame(MsgType::QueueList, Vec::new()).expect("queue frame is always valid")
}

/// `MSG_PAUSE`: `u32 download_id`.
pub fn encode_pause(id: u32) -> Vec<u8> {
    encode_id_command(MsgType::Pause, id)
}

/// `MSG_RESUME`: `u32 download_id`.
pub fn encode_resume(id: u32) -> Vec<u8> {
    encode_id_command(MsgType::Resume, id)
}

/// `MSG_CANCEL`: `u32 download_id`.
pub fn encode_cancel(id: u32) -> Vec<u8> {
    encode_id_command(MsgType::Cancel, id)
}

/// `MSG_REFRESH_URL`: `u32 download_id` (protocol v9+).
pub fn encode_refresh_url(id: u32) -> Vec<u8> {
    encode_id_command(MsgType::RefreshUrl, id)
}

fn encode_id_command(msg_type: MsgType, id: u32) -> Vec<u8> {
    let mut payload = Vec::with_capacity(4);
    push_u32(&mut payload, id);
    frame(msg_type, payload).expect("id frame is always valid")
}

/// `MSG_REMOVE_DOWNLOAD`: `u32 download_id`, `u8 delete_file`.
pub fn encode_remove_download(id: u32, delete_file: bool) -> Vec<u8> {
    let mut payload = Vec::with_capacity(5);
    push_u32(&mut payload, id);
    push_u8(&mut payload, u8::from(delete_file));
    frame(MsgType::RemoveDownload, payload).expect("remove frame is always valid")
}

/// Encode an add-download request using the newest variant `version` supports.
///
/// * v6+ → `MSG_ADD_DOWNLOAD_V3` (type 50, `auto_directory`)
/// * v3+ → `MSG_ADD_DOWNLOAD_V2` (type 42, `auto_filename`)
/// * older → `MSG_ADD_DOWNLOAD_AUTO` (32) or `MSG_ADD_DOWNLOAD` (1)
///
/// A non-default `queue_id` requires v5 and is rejected locally on older
/// daemons rather than silently enqueuing into the default queue.
pub fn encode_add_download(
    version: u16,
    url: &str,
    dest_path: &str,
    options: &AddOptions,
    auto_filename: bool,
) -> Result<Vec<u8>> {
    if url.len() >= MAX_URL_LEN {
        return Err(IpcError::Protocol(format!(
            "url is {} bytes, limit is {}",
            url.len(),
            MAX_URL_LEN - 1
        )));
    }
    if dest_path.len() >= MAX_PATH_LEN {
        return Err(IpcError::Protocol(format!(
            "destination is {} bytes, limit is {}",
            dest_path.len(),
            MAX_PATH_LEN - 1
        )));
    }
    if version < 24
        && options
            .expected_sha256
            .as_ref()
            .is_some_and(|hex| !hex.is_empty() && hex.len() != 64)
    {
        return Err(IpcError::Unsupported {
            feature: "additional checksums",
            required: 24,
            daemon: version,
        });
    }
    if options.queue_id > 0 && version < 5 {
        return Err(IpcError::Unsupported {
            feature: "queue_id",
            required: 5,
            daemon: version,
        });
    }

    if options.category_id != 0 && version < 23 {
        return Err(IpcError::Unsupported {
            feature: "category assignment",
            required: 23,
            daemon: version,
        });
    }
    let with_mirrors = !options.mirrors.is_empty();
    if with_mirrors {
        require_mirror_protocol(version)?;
        if options.mirrors.len() > MAX_MIRRORS
            || options
                .mirrors
                .iter()
                .any(|url| url.is_empty() || url.len() >= MAX_URL_LEN || url.contains('\0'))
        {
            return Err(IpcError::Protocol("Invalid mirror URLs".into()));
        }
    }
    let msg_type = if with_mirrors {
        MsgType::AddDownloadMirrorsV1
    } else if options.category_id != 0 {
        MsgType::AddDownloadV4
    } else if version >= 6 {
        MsgType::AddDownloadV3
    } else if version >= 3 {
        MsgType::AddDownloadV2
    } else if auto_filename {
        MsgType::AddDownloadAuto
    } else {
        MsgType::AddDownload
    };

    let options_json = add_options_json(version, options, auto_filename);
    let options_limit = if with_mirrors {
        MAX_FRAME_SIZE as usize
    } else {
        MAX_OPTIONS_JSON
    };
    if options_json.len() >= options_limit {
        return Err(IpcError::Protocol(format!(
            "options JSON is {} bytes, limit is {}",
            options_json.len(),
            options_limit - 1
        )));
    }

    let mut payload = Vec::with_capacity(12 + url.len() + dest_path.len() + options_json.len());
    push_string(&mut payload, url);
    push_string(&mut payload, dest_path);
    push_string(&mut payload, &options_json);
    frame(msg_type, payload)
}

fn add_options_json(version: u16, options: &AddOptions, auto_filename: bool) -> String {
    Value::Object(add_option_fields(version, options, auto_filename)).to_string()
}

fn add_option_fields(
    version: u16,
    options: &AddOptions,
    auto_filename: bool,
) -> Map<String, Value> {
    let mut map = Map::new();

    if !options.mirrors.is_empty() {
        map.insert("mirrors".into(), Value::from(options.mirrors.clone()));
    }

    // Types 42/50 always carry `auto_filename`; type 50 adds `auto_directory`.
    // Type 1/32 convey auto naming through the message type instead.
    if version >= 3 {
        map.insert("auto_filename".into(), Value::Bool(auto_filename));
        if version >= 6 {
            map.insert("auto_directory".into(), Value::Bool(options.auto_directory));
        }
        if version >= 23 && options.category_id != 0 {
            map.insert("category_id".into(), Value::from(options.category_id));
        }
        if options.queue_id > 0 {
            map.insert("queue_id".into(), Value::from(options.queue_id));
        }
    }

    insert_optional(&mut map, "cookie", &options.cookie);
    insert_optional(&mut map, "referrer", &options.referrer);
    insert_optional(&mut map, "extra_headers", &options.extra_headers);
    insert_optional(&mut map, "expected_sha256", &options.expected_sha256);
    let mut negotiated = Map::new();
    let credentials = if options.negotiated_auth {
        &mut negotiated
    } else {
        &mut map
    };
    insert_optional(credentials, "auth_user", &options.auth_user);
    insert_optional(credentials, "auth_password", &options.auth_password);
    if options.negotiated_auth {
        map.insert("negotiated_auth".into(), Value::Object(negotiated));
    }
    if options.speed_limit_bps > 0 {
        map.insert(
            "speed_limit_bps".into(),
            Value::from(options.speed_limit_bps),
        );
    }

    map
}

fn insert_optional(map: &mut Map<String, Value>, key: &str, value: &Option<String>) {
    if let Some(text) = value
        && !text.is_empty()
    {
        map.insert(key.to_owned(), Value::String(text.clone()));
    }
}

// ---------------------------------------------------------------------------
// Response decoding
// ---------------------------------------------------------------------------

/// Minimal byte source so the same decoders work on a socket and on slices.
trait ByteSource {
    fn read_exact_bytes(&mut self, buf: &mut [u8]) -> Result<()>;
}

impl ByteSource for transport::Stream {
    fn read_exact_bytes(&mut self, buf: &mut [u8]) -> Result<()> {
        self.read_exact(buf).map_err(IpcError::Io)
    }
}

/// In-memory source used by unit tests and slice-based decoders.
struct WireReader<'a> {
    data: &'a [u8],
    pos: usize,
}

impl<'a> WireReader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self { data, pos: 0 }
    }

    fn remaining(&self) -> usize {
        self.data.len() - self.pos
    }

    fn finish(&self) -> Result<()> {
        if self.remaining() == 0 {
            Ok(())
        } else {
            Err(IpcError::Protocol(format!(
                "{} trailing bytes after response",
                self.remaining()
            )))
        }
    }
}

impl ByteSource for WireReader<'_> {
    fn read_exact_bytes(&mut self, buf: &mut [u8]) -> Result<()> {
        let end = self.pos + buf.len();
        if end > self.data.len() {
            return Err(IpcError::Protocol(format!(
                "truncated frame: wanted {} bytes, {} available",
                buf.len(),
                self.remaining()
            )));
        }
        buf.copy_from_slice(&self.data[self.pos..end]);
        self.pos = end;
        Ok(())
    }
}

fn read_u8<S: ByteSource + ?Sized>(src: &mut S) -> Result<u8> {
    let mut buf = [0u8; 1];
    src.read_exact_bytes(&mut buf)?;
    Ok(buf[0])
}

fn read_u16<S: ByteSource + ?Sized>(src: &mut S) -> Result<u16> {
    let mut buf = [0u8; 2];
    src.read_exact_bytes(&mut buf)?;
    Ok(u16::from_ne_bytes(buf))
}

fn require_mirror_protocol(version: u16) -> Result<()> {
    if version < 25 {
        return Err(IpcError::Unsupported {
            feature: "mirrors",
            required: 25,
            daemon: version,
        });
    }
    Ok(())
}

fn encode_mirror_change(id: u32, url: &str, add: bool) -> Result<Vec<u8>> {
    if url.is_empty() || url.len() >= MAX_URL_LEN || url.contains('\0') {
        return Err(IpcError::Protocol("Invalid mirror URL".into()));
    }
    let mut payload = id.to_ne_bytes().to_vec();
    payload.extend_from_slice(url.as_bytes());
    frame(
        if add {
            MsgType::MirrorAddV1
        } else {
            MsgType::MirrorRemoveV1
        },
        payload,
    )
}

fn read_mirrors<S: ByteSource + ?Sized>(src: &mut S) -> Result<Vec<MirrorRecord>> {
    let count = read_u32(src)? as usize;
    if count > MAX_MIRRORS {
        return Err(IpcError::Protocol("Could not read the mirror list".into()));
    }
    (0..count)
        .map(|_| {
            Ok(MirrorRecord {
                url: read_string(src, MAX_URL_LEN)?,
                status: read_string(src, 16)?,
                last_error: read_string(src, 256)?,
            })
        })
        .collect()
}

fn read_u32<S: ByteSource + ?Sized>(src: &mut S) -> Result<u32> {
    let mut buf = [0u8; 4];
    src.read_exact_bytes(&mut buf)?;
    Ok(u32::from_ne_bytes(buf))
}

fn read_u64<S: ByteSource + ?Sized>(src: &mut S) -> Result<u64> {
    let mut buf = [0u8; 8];
    src.read_exact_bytes(&mut buf)?;
    Ok(u64::from_ne_bytes(buf))
}

fn read_f32<S: ByteSource + ?Sized>(src: &mut S) -> Result<f32> {
    let mut buf = [0u8; 4];
    src.read_exact_bytes(&mut buf)?;
    Ok(f32::from_ne_bytes(buf))
}

/// Read a length-prefixed UTF-8 string. `max_len` is the field capacity
/// including the C-side NUL, so `len >= max_len` is rejected.
fn read_string<S: ByteSource + ?Sized>(src: &mut S, max_len: usize) -> Result<String> {
    let len = read_u32(src)? as usize;
    if len >= max_len {
        return Err(IpcError::Protocol(format!(
            "string is {len} bytes, field limit is {}",
            max_len - 1
        )));
    }
    let mut bytes = vec![0u8; len];
    src.read_exact_bytes(&mut bytes)?;
    String::from_utf8(bytes)
        .map_err(|err| IpcError::Protocol(format!("invalid UTF-8 in string: {err}")))
}

fn read_download_row<S: ByteSource + ?Sized>(
    src: &mut S,
    with_size: bool,
    with_category: bool,
) -> Result<DownloadRecord> {
    let id = read_u32(src)?;
    let url = read_string(src, MAX_URL_LEN)?;
    let dest_path = read_string(src, MAX_PATH_LEN)?;
    let status = read_string(src, MAX_STATUS_LEN)?;
    let progress = read_f32(src)?;
    let total_size = if with_size {
        Some(read_u64(src)?)
    } else {
        None
    };
    let category_id = if with_category { read_u32(src)? } else { 0 };
    Ok(DownloadRecord {
        id,
        url,
        dest_path,
        status,
        progress,
        total_size,
        category_id,
        error: String::new(),
    })
}

fn read_download_rows<S: ByteSource + ?Sized>(
    src: &mut S,
    count: u32,
    with_size: bool,
    with_category: bool,
    max_rows: u32,
) -> Result<Vec<DownloadRecord>> {
    if count > max_rows {
        return Err(IpcError::Protocol(format!(
            "response has {count} rows, limit is {max_rows}"
        )));
    }
    let mut rows = Vec::with_capacity(count as usize);
    for _ in 0..count {
        rows.push(read_download_row(src, with_size, with_category)?);
    }
    Ok(rows)
}

/// Decode an unframed `IpcAddResponse` (`u32 result`, `u32 id`).
pub fn decode_add_response(bytes: &[u8]) -> Result<AddOutcome> {
    if bytes.len() != 8 {
        return Err(IpcError::Protocol(format!(
            "add response needs 8 bytes, got {}",
            bytes.len()
        )));
    }
    let result = IpcResult::try_from(u32::from_ne_bytes(bytes[..4].try_into().unwrap()))?;
    let id = u32::from_ne_bytes(bytes[4..8].try_into().unwrap());
    Ok(AddOutcome { result, id })
}

/// Decode a complete `MSG_LIST_ALL` reply (`u32 count`, then rows).
pub fn decode_list_all_response(bytes: &[u8]) -> Result<Vec<DownloadRecord>> {
    let mut reader = WireReader::new(bytes);
    let count = read_u32(&mut reader)?;
    let rows = read_download_rows(&mut reader, count, false, false, LIST_ALL_MAX)?;
    reader.finish()?;
    Ok(rows)
}

/// Decode a complete `MSG_LIST_PAGE_WITH_SIZE` reply
/// (`u32 total`, `u32 returned`, then rows with a trailing `u64 total_size`).
pub fn decode_page_response(bytes: &[u8]) -> Result<Page> {
    let mut reader = WireReader::new(bytes);
    let total = read_u32(&mut reader)?;
    let returned = read_u32(&mut reader)?;
    let rows = read_download_rows(&mut reader, returned, true, false, LIST_PAGE_MAX)?;
    reader.finish()?;
    Ok(Page { total, rows })
}

/// Decode a complete `MSG_LIST_PAGE_WITH_CATEGORY_V1` reply: sizes and
/// `category_id` follow each row.
pub fn decode_page_with_category_response(bytes: &[u8]) -> Result<Page> {
    let mut reader = WireReader::new(bytes);
    let total = read_u32(&mut reader)?;
    let returned = read_u32(&mut reader)?;
    let rows = read_download_rows(&mut reader, returned, true, true, LIST_PAGE_MAX)?;
    reader.finish()?;
    Ok(Page { total, rows })
}

/// Read a fixed-size C string field, stopping at the first NUL.
fn c_string(bytes: &[u8]) -> String {
    let end = bytes
        .iter()
        .position(|byte| *byte == 0)
        .unwrap_or(bytes.len());
    String::from_utf8_lossy(&bytes[..end]).into_owned()
}

/// Decode an `IpcProgressV2` payload at the native struct offsets.
pub fn decode_progress_v2(payload: &[u8]) -> Result<EventProgressV2> {
    if payload.len() < PROGRESS_V2_SIZE - 4 {
        return Err(IpcError::Protocol(format!(
            "progress v2 payload needs at least {} bytes, got {}",
            PROGRESS_V2_SIZE - 4,
            payload.len()
        )));
    }
    let download_id = u32::from_ne_bytes(payload[0..4].try_into().unwrap());
    let bytes_received = u64::from_ne_bytes(payload[8..16].try_into().unwrap());
    let total_bytes = u64::from_ne_bytes(payload[16..24].try_into().unwrap());
    let speed_bps = u64::from_ne_bytes(payload[24..32].try_into().unwrap());
    let eta_seconds = u64::from_ne_bytes(payload[32..40].try_into().unwrap());
    let progress = f32::from_ne_bytes(payload[40..44].try_into().unwrap());
    let status = c_string(&payload[44..44 + MAX_V2_STATUS_LEN]);
    let error = c_string(&payload[68..68 + MAX_V2_ERROR_LEN]);
    Ok(EventProgressV2 {
        download_id,
        bytes_received,
        total_bytes,
        speed_bps,
        eta_seconds,
        progress,
        status,
        error,
    })
}

/// Decode one event frame payload. Returns `Ok(None)` for frames this client
/// does not consume so the listener can keep reading.
pub fn decode_event(header: MsgHeader, payload: &[u8]) -> Result<Option<IpcEvent>> {
    if payload.len() != header.length as usize {
        return Err(IpcError::Protocol(format!(
            "event payload is {} bytes, header says {}",
            payload.len(),
            header.length
        )));
    }
    match header.msg_type {
        MsgType::StatusEvent => {
            if payload.len() < 12 {
                return Err(IpcError::Protocol(format!(
                    "status event needs 12 bytes, got {}",
                    payload.len()
                )));
            }
            let id = u32::from_ne_bytes(payload[0..4].try_into().unwrap());
            let progress = f32::from_ne_bytes(payload[4..8].try_into().unwrap());
            let status_len = u32::from_ne_bytes(payload[8..12].try_into().unwrap()) as usize;
            if status_len > payload.len() - 12 {
                return Err(IpcError::Protocol(format!(
                    "status event status length {status_len} exceeds payload"
                )));
            }
            let status = String::from_utf8_lossy(&payload[12..12 + status_len]).into_owned();
            let status = (!status.is_empty()).then_some(status);
            Ok(Some(IpcEvent::Status(StatusEvent {
                id,
                progress,
                status,
            })))
        }
        MsgType::StatusEventV2 => {
            if payload.len() != PROGRESS_V2_SIZE {
                // The daemon only emits fixed-size v2 payloads; ignore a
                // shapeshifting frame instead of desynchronizing the stream.
                return Ok(None);
            }
            Ok(Some(IpcEvent::ProgressV2(decode_progress_v2(payload)?)))
        }
        MsgType::ConfigChangedV1 => {
            let value = serde_json::from_slice(payload).map_err(|error| {
                IpcError::Protocol(format!("invalid config-changed JSON: {error}"))
            })?;
            Ok(Some(IpcEvent::ConfigChanged(value)))
        }
        MsgType::UpdateAvailableV1 => {
            let value = serde_json::from_slice(payload).map_err(|error| {
                IpcError::Protocol(format!("invalid update-available JSON: {error}"))
            })?;
            Ok(Some(IpcEvent::UpdateAvailable(value)))
        }
        _ => Ok(None),
    }
}

/// Decode the category payload without the leading count.
pub fn decode_category_records(count: u32, bytes: &[u8]) -> Result<Vec<CategoryRecord>> {
    if count > MAX_CATEGORIES {
        return Err(IpcError::Protocol(format!(
            "response has {count} categories, limit is {MAX_CATEGORIES}"
        )));
    }
    let expected = count as usize * CATEGORY_V1_SIZE;
    if bytes.len() != expected {
        return Err(IpcError::Protocol(format!(
            "category payload is {} bytes, expected {expected}",
            bytes.len()
        )));
    }
    let mut categories = Vec::with_capacity(count as usize);
    let (chunks, remainder) = bytes.as_chunks::<CATEGORY_V1_SIZE>();
    debug_assert!(remainder.is_empty());
    for chunk in chunks {
        categories.push(CategoryRecord {
            id: u32::from_ne_bytes(chunk[0..4].try_into().unwrap()),
            name: c_string(&chunk[4..132]),
            extensions: c_string(&chunk[132..644]),
            default_dir: c_string(&chunk[644..1668]),
            created_at: i64::from_ne_bytes(chunk[1672..1680].try_into().unwrap()),
        });
    }
    Ok(categories)
}

// ---------------------------------------------------------------------------
// Socket location and client
// ---------------------------------------------------------------------------

/// Resolve the local daemon endpoint using the platform's naming policy.
pub fn socket_path() -> Result<PathBuf> {
    transport::socket_path().map_err(IpcError::Io)
}

/// A connected, version-negotiated daemon connection.
pub struct IpcClient {
    stream: transport::Stream,
    version: u16,
    path: PathBuf,
    timeout: Duration,
    stop: Option<Arc<AtomicBool>>,
}

impl IpcClient {
    /// Connect with [`DEFAULT_TIMEOUT`] and negotiate the protocol version.
    pub fn connect() -> Result<Self> {
        Self::connect_with_timeout(DEFAULT_TIMEOUT)
    }

    /// Connect with an explicit read/write timeout.
    pub fn connect_with_timeout(timeout: Duration) -> Result<Self> {
        Self::connect_with_stop(timeout, None)
    }

    fn connect_with_stop(timeout: Duration, stop: Option<Arc<AtomicBool>>) -> Result<Self> {
        Self::connect_at(socket_path()?, timeout, stop)
    }

    fn connect_at(path: PathBuf, timeout: Duration, stop: Option<Arc<AtomicBool>>) -> Result<Self> {
        let (stream, version) = open_and_negotiate(&path, timeout, stop.clone())?;
        Ok(Self {
            stream,
            version,
            path,
            timeout,
            stop,
        })
    }

    /// Bound negotiation and subscription I/O, then wait for events until stopped.
    pub fn connect_listener_until(stop: Arc<AtomicBool>) -> Result<Self> {
        Self::connect_with_stop(DEFAULT_TIMEOUT, Some(stop))
    }

    /// Protocol version reported by the daemon (`1` for pre-HELLO daemons).
    pub fn version(&self) -> u16 {
        self.version
    }

    /// Path this client is connected to.
    pub fn path(&self) -> &PathBuf {
        &self.path
    }

    /// Drop the current stream and perform a fresh HELLO negotiation.
    pub fn reconnect(&mut self) -> Result<()> {
        self.stream.invalidate();
        let (stream, version) = open_and_negotiate(&self.path, self.timeout, self.stop.clone())?;
        self.stream = stream;
        self.version = version;
        Ok(())
    }

    /// `MSG_LIST_ALL`: all rows the daemon will return (capped at 200).
    pub fn list_all(&mut self) -> Result<Vec<DownloadRecord>> {
        self.send(&encode_list_all())?;
        let count = read_u32(&mut self.stream)?;
        read_download_rows(&mut self.stream, count, false, false, LIST_ALL_MAX)
    }

    /// Fetch one page. Uses `MSG_LIST_PAGE_WITH_SIZE` on v2+ daemons and
    /// falls back to slicing [`Self::list_all`] on v1 daemons.
    pub fn list_page(&mut self, offset: u32, limit: u32) -> Result<Page> {
        if self.version >= 2 {
            self.send(&encode_list_page_with_size(offset, limit))?;
            let total = read_u32(&mut self.stream)?;
            let returned = read_u32(&mut self.stream)?;
            let rows = read_download_rows(&mut self.stream, returned, true, false, LIST_PAGE_MAX)?;
            return Ok(Page { total, rows });
        }

        let all = self.list_all()?;
        let total = all.len() as u32;
        let start = (offset as usize).min(all.len());
        let take = (limit.min(LIST_PAGE_MAX) as usize).min(all.len() - start);
        Ok(Page {
            total,
            rows: all[start..start + take].to_vec(),
        })
    }

    /// Fetch one page including sizes and category IDs. Uses
    /// `MSG_LIST_PAGE_WITH_CATEGORY_V1` on v7+ daemons and falls back to
    /// [`Self::list_page`] (category `0`) on older ones.
    pub fn list_page_with_category(&mut self, offset: u32, limit: u32) -> Result<Page> {
        if self.version < 7 {
            return self.list_page(offset, limit);
        }
        let with_error = self.version >= 23;
        let request = if with_error {
            let mut payload = offset.to_ne_bytes().to_vec();
            payload.extend(limit.to_ne_bytes());
            frame(MsgType::ListPageWithCategoryV2, payload)?
        } else {
            encode_list_page_with_category(offset, limit)
        };
        self.send(&request)?;
        let total = read_u32(&mut self.stream)?;
        let returned = read_u32(&mut self.stream)?;
        if returned > LIST_PAGE_MAX {
            return Err(IpcError::Protocol(format!(
                "response has {returned} rows, limit is {LIST_PAGE_MAX}"
            )));
        }
        let mut rows = Vec::with_capacity(returned as usize);
        for _ in 0..returned {
            let mut row = read_download_row(&mut self.stream, true, true)?;
            if with_error {
                row.error = read_string(&mut self.stream, MAX_V2_ERROR_LEN)?;
            }
            rows.push(row);
        }
        Ok(Page { total, rows })
    }

    pub fn history(&mut self) -> Result<Page> {
        let mut history = self.list_page_with_category(0, LIST_PAGE_MAX)?;
        while history.rows.len() < history.total as usize {
            let page = self.list_page_with_category(history.rows.len() as u32, LIST_PAGE_MAX)?;
            if page.total != history.total
                || page.rows.is_empty()
                || history
                    .rows
                    .last()
                    .zip(page.rows.first())
                    .is_some_and(|(last, first)| last.id <= first.id)
            {
                return Err(IpcError::Protocol("History changed while paging".into()));
            }
            history.rows.extend(page.rows);
        }
        Ok(history)
    }

    fn require_queue_protocol(&self) -> Result<()> {
        if self.version < 5 {
            return Err(IpcError::Unsupported {
                feature: "queues",
                required: 5,
                daemon: self.version,
            });
        }
        Ok(())
    }

    pub fn save_queue(&mut self, q: &crate::model::Queue) -> Result<()> {
        self.require_queue_protocol()?;
        let v2 = self.version >= 25;
        if !v2
            && (q.weekdays != 0
                || q.keep_awake
                || !q.date.is_empty()
                || q.hourly_bytes != 0
                || q.daily_bytes != 0)
        {
            return Err(IpcError::Protocol(
                "Queue rules require daemon protocol 25".into(),
            ));
        }
        let mut row = vec![0; if v2 { 720 } else { 688 }];
        if v2 {
            row[688] = q.weekdays;
            row[689] = u8::from(q.keep_awake);
            if q.date.len() > 10 || q.date.contains('\0') {
                return Err(IpcError::Protocol("Invalid queue date".into()));
            }
            row[690..690 + q.date.len()].copy_from_slice(q.date.as_bytes());
            row[704..712].copy_from_slice(&q.hourly_bytes.to_ne_bytes());
            row[712..720].copy_from_slice(&q.daily_bytes.to_ne_bytes());
        }
        row[..4].copy_from_slice(&q.id.to_ne_bytes());
        row[132..136].copy_from_slice(&q.priority.to_ne_bytes());
        row[136..140].copy_from_slice(&q.max_concurrent.to_ne_bytes());
        for (range, value) in [
            (4..132, &q.name),
            (140..146, &q.schedule_start),
            (146..152, &q.schedule_stop),
            (152..168, &q.post_action),
            (168..680, &q.post_action_arg),
        ] {
            if value.len() >= range.len() || value.contains('\0') {
                return Err(IpcError::Protocol(
                    "Queue field is too long or contains NUL".into(),
                ));
            }
            row[range.start..range.start + value.len()].copy_from_slice(value.as_bytes());
        }
        let kind = if q.id == 0 {
            if v2 {
                MsgType::QueueCreateV2
            } else {
                MsgType::QueueCreate
            }
        } else if v2 {
            MsgType::QueueUpdateV2
        } else {
            MsgType::QueueUpdate
        };
        let result = self.command(&frame(kind, row)?)?;
        if q.id == 0 {
            read_u32(&mut self.stream)?;
        }
        check_result(result)
    }
    pub fn delete_queue(&mut self, id: u32) -> Result<()> {
        self.require_queue_protocol()?;
        check_result(self.command(&encode_id_command(MsgType::QueueDelete, id))?)
    }

    pub fn queues(&mut self) -> Result<Vec<crate::model::Queue>> {
        self.require_queue_protocol()?;
        let v2 = self.version >= 25;
        self.send(&if v2 {
            frame(MsgType::QueueListV2, Vec::new())?
        } else {
            encode_queue_list()
        })?;
        let count = read_u32(&mut self.stream)?;
        if count == u32::MAX {
            return Err(IpcError::Protocol(format!(
                "Unexpected queue count {count}"
            )));
        }
        let mut queues = Vec::new();
        for _ in 0..count {
            let mut row = [0; 720];
            self.stream
                .read_exact(&mut row[..if v2 { 720 } else { 688 }])?;
            queues.push(crate::model::Queue {
                id: u32::from_ne_bytes(row[..4].try_into().unwrap()),
                name: c_string(&row[4..132]),
                priority: i32::from_ne_bytes(row[132..136].try_into().unwrap()),
                max_concurrent: i32::from_ne_bytes(row[136..140].try_into().unwrap()),
                schedule_start: c_string(&row[140..146]),
                schedule_stop: c_string(&row[146..152]),
                post_action: c_string(&row[152..168]),
                post_action_arg: c_string(&row[168..680]),
                created_at: i64::from_ne_bytes(row[680..688].try_into().unwrap()),
                weekdays: row[688],
                keep_awake: row[689] != 0,
                date: c_string(&row[690..701]),
                hourly_bytes: i64::from_ne_bytes(row[704..712].try_into().unwrap()),
                daily_bytes: i64::from_ne_bytes(row[712..720].try_into().unwrap()),
            });
        }
        Ok(queues)
    }

    pub fn save_category(&mut self, category: &crate::model::CategoryDraft) -> Result<()> {
        category
            .validate()
            .map_err(|error| IpcError::Protocol(error.message().into()))?;
        if self.version < 7 {
            return Err(IpcError::Protocol(
                "Custom categories require daemon protocol 7".into(),
            ));
        }
        let mut row = vec![0; CATEGORY_V1_SIZE];
        row[..4].copy_from_slice(&category.id.to_ne_bytes());
        for (range, value) in [
            (4..132, &category.name),
            (132..644, &category.extensions),
            (644..1668, &category.default_dir),
        ] {
            if value.len() >= range.len() || value.contains('\0') {
                return Err(IpcError::Protocol(
                    "Invalid category field length or NUL".into(),
                ));
            }
            row[range.start..range.start + value.len()].copy_from_slice(value.as_bytes());
        }
        let create = category.id == 0;
        let kind = if create {
            MsgType::CategoryCreateV1
        } else {
            MsgType::CategoryUpdateV1
        };
        let result = self.command(&frame(kind, row)?)?;
        if create {
            read_u32(&mut self.stream)?;
        }
        check_result(result)
    }

    pub fn delete_category(&mut self, id: u32) -> Result<()> {
        if self.version < 7 || id <= 1 {
            return Err(IpcError::Protocol("Cannot delete category".into()));
        }
        check_result(self.command(&encode_id_command(MsgType::CategoryDeleteV1, id))?)
    }

    pub fn categories(&mut self) -> Result<Vec<CategoryRecord>> {
        if self.version < 7 {
            return Err(IpcError::Unsupported {
                feature: "category_list",
                required: 7,
                daemon: self.version,
            });
        }
        self.send(&encode_category_list_v1())?;
        let count = read_u32(&mut self.stream)?;
        if count > MAX_CATEGORIES {
            return Err(IpcError::Protocol(format!(
                "response has {count} categories, limit is {MAX_CATEGORIES}"
            )));
        }
        let mut bytes = vec![0u8; count as usize * CATEGORY_V1_SIZE];
        self.stream.read_exact(&mut bytes)?;
        decode_category_records(count, &bytes)
    }

    /// Send `MSG_SUBSCRIBE_V2` (v2+) or `MSG_SUBSCRIBE` (v1). The daemon does
    /// not reply; subsequent event frames arrive on the same socket.
    pub fn subscribe(&mut self) -> Result<()> {
        let frame = if self.version >= 2 {
            encode_subscribe_v2()
        } else {
            encode_subscribe()
        };
        self.send(&frame)
    }

    /// Read the next event frame from a subscribed socket. This blocks until
    /// an event arrives or the daemon closes the connection.
    pub fn next_event(&mut self) -> Result<EventRead> {
        let (header, payload) = self.read_event_frame()?;
        match decode_event(header, &payload)? {
            Some(event) => Ok(EventRead::Event(event)),
            None => Ok(EventRead::Ignored),
        }
    }

    /// Queue a download. The reply's `result` distinguishes success, a
    /// duplicate (`Rejected` with the existing ID), and a hard failure.
    pub fn add_download(
        &mut self,
        url: &str,
        dest_path: &str,
        options: &AddOptions,
        auto_filename: bool,
    ) -> Result<AddOutcome> {
        let request = encode_add_download(self.version, url, dest_path, options, auto_filename)?;
        self.send(&request)?;

        if self.version >= 3 {
            let result = IpcResult::try_from(read_u32(&mut self.stream)?)?;
            let id = read_u32(&mut self.stream)?;
            Ok(AddOutcome { result, id })
        } else {
            let id = read_u32(&mut self.stream)?;
            let result = if id != 0 {
                IpcResult::Ok
            } else {
                IpcResult::Error
            };
            Ok(AddOutcome { result, id })
        }
    }

    pub fn assign_category(&mut self, category: u32, ids: &[u32]) -> Result<IpcResult> {
        if self.version < 23 {
            return Err(IpcError::Unsupported {
                feature: "category assignment",
                required: 23,
                daemon: self.version,
            });
        }
        let payload = std::iter::once(&category)
            .chain(ids)
            .flat_map(|id| id.to_ne_bytes())
            .collect();
        self.command(&frame(MsgType::AssignCategoryV1, payload)?)
    }

    /// Ask the daemon to reload the saved configuration.
    pub fn reload_config(&mut self) -> Result<IpcResult> {
        self.command(&encode_reload_config())
    }

    /// `MSG_CONFIG_GET_V1` (protocol v18+): the daemon's live settings.
    /// Replies are redacted: the proxy password is never sent back.
    pub fn config_get(&mut self) -> Result<Value> {
        if self.version < 18 {
            return Err(IpcError::Unsupported {
                feature: "config_get",
                required: 18,
                daemon: self.version,
            });
        }
        self.send(&encode_config_get())?;
        self.read_json_reply()
    }

    /// `MSG_CONFIG_SET_V1` (protocol v18+): validate, persist, and apply.
    /// The request must include `base_version` for optimistic concurrency.
    pub fn config_set(&mut self, request: &Value) -> Result<Value> {
        if self.version < 18 {
            return Err(IpcError::Unsupported {
                feature: "config_set",
                required: 18,
                daemon: self.version,
            });
        }
        let body = serde_json::to_vec(request)
            .map_err(|error| IpcError::Protocol(format!("config request: {error}")))?;
        self.send(&encode_config_set(&body)?)?;
        self.read_json_reply()
    }

    /// `MSG_UPDATE_STATUS_V1` (protocol v19+): the daemon's current update
    /// status, including the install source and last known release.
    pub fn update_status(&mut self) -> Result<Value> {
        if self.version < 19 {
            return Err(IpcError::Unsupported {
                feature: "update_status",
                required: 19,
                daemon: self.version,
            });
        }
        self.send(&encode_update_status())?;
        self.read_json_reply()
    }

    /// `MSG_UPDATE_CHECK_V1` (protocol v19+): ask the daemon to run a check.
    /// The daemon performs the network request on a worker thread; the reply
    /// is the same status object as [`Self::update_status`].
    pub fn update_check(&mut self, force: bool) -> Result<Value> {
        if self.version < 19 {
            return Err(IpcError::Unsupported {
                feature: "update_check",
                required: 19,
                daemon: self.version,
            });
        }
        self.send(&encode_update_check(force))?;
        self.read_json_reply()
    }

    /// `MSG_UPDATE_DOWNLOAD_V1`: start a verified download.
    pub fn update_download(&mut self) -> Result<Value> {
        if self.version < 19 {
            return Err(IpcError::Unsupported {
                feature: "update_download",
                required: 19,
                daemon: self.version,
            });
        }
        self.send(&encode_update_download())?;
        self.read_json_reply()
    }

    /// `MSG_UPDATE_APPLY_V1`: start a verified installation.
    pub fn update_apply(&mut self) -> Result<Value> {
        if self.version < 19 {
            return Err(IpcError::Unsupported {
                feature: "update_apply",
                required: 19,
                daemon: self.version,
            });
        }
        self.send(&encode_update_apply())?;
        self.read_json_reply()
    }

    /// `MSG_PAUSE`.
    pub fn pause(&mut self, id: u32) -> Result<IpcResult> {
        self.command(&encode_pause(id))
    }

    /// `MSG_RESUME`.
    pub fn resume(&mut self, id: u32) -> Result<IpcResult> {
        self.command(&encode_resume(id))
    }

    /// `MSG_CANCEL`.
    pub fn cancel(&mut self, id: u32) -> Result<IpcResult> {
        self.command(&encode_cancel(id))
    }

    /// `MSG_REMOVE_DOWNLOAD` (protocol v4+).
    pub fn remove_download(&mut self, id: u32, delete_file: bool) -> Result<IpcResult> {
        let required = if delete_file { 24 } else { 4 };
        if self.version < required {
            return Err(IpcError::Unsupported {
                feature: "remove_download",
                required,
                daemon: self.version,
            });
        }
        self.command(&encode_remove_download(id, delete_file))
    }

    /// `MSG_REFRESH_URL` (protocol v9+): re-probe the source URL and persist
    /// its final URL, size, ETag, and Last-Modified. Changed validators force
    /// the partial file to be re-downloaded.
    pub fn refresh_url(&mut self, id: u32) -> Result<IpcResult> {
        if self.version < 9 {
            return Err(IpcError::Unsupported {
                feature: "refresh_url",
                required: 9,
                daemon: self.version,
            });
        }
        self.command(&encode_refresh_url(id))
    }

    /// cdm has no separate "redownload" message. Refreshing the URL is the
    /// daemon-supported equivalent: it re-probes the resource and lets the
    /// daemon discard and re-fetch partial data when the validators changed.
    pub fn redownload(&mut self, id: u32) -> Result<IpcResult> {
        self.refresh_url(id)
    }

    pub fn list_mirrors(&mut self, id: u32) -> Result<Vec<MirrorRecord>> {
        require_mirror_protocol(self.version)?;
        self.send(&frame(MsgType::MirrorListV1, id.to_ne_bytes().to_vec())?)?;
        read_mirrors(&mut self.stream)
    }

    pub fn change_mirror(&mut self, id: u32, url: &str, add: bool) -> Result<IpcResult> {
        require_mirror_protocol(self.version)?;
        self.send(&encode_mirror_change(id, url, add)?)?;
        IpcResult::try_from(u32::from(read_u8(&mut self.stream)?))
    }

    pub fn get_details_with_mirrors(&mut self, id: u32) -> Result<Option<DownloadDetails>> {
        require_mirror_protocol(self.version)?;
        self.send(&frame(MsgType::GetDetailsV3, id.to_ne_bytes().to_vec())?)?;
        self.read_details(true, true)
    }

    /// `MSG_GET_DETAILS_V2` on v2+ daemons, legacy `MSG_GET_DETAILS` on v1.
    /// Returns `None` when the daemon no longer has the row.
    pub fn get_details(&mut self, id: u32) -> Result<Option<DownloadDetails>> {
        let include_auth = self.version >= 2;
        let request = if include_auth {
            encode_get_details_v2(id)
        } else {
            encode_get_details(id)
        };
        self.send(&request)?;
        self.read_details(include_auth, false)
    }

    fn read_details(
        &mut self,
        include_auth: bool,
        include_mirrors: bool,
    ) -> Result<Option<DownloadDetails>> {
        if read_u8(&mut self.stream)? == 0 {
            return Ok(None);
        }
        let mut details = DownloadDetails {
            cookie: read_string(&mut self.stream, 1024)?,
            referrer: read_string(&mut self.stream, 2048)?,
            extra_headers: read_string(&mut self.stream, 4096)?,
            expected_sha256: read_string(&mut self.stream, 129)?,
            speed_limit_bps: read_u64(&mut self.stream)?,
            ..DownloadDetails::default()
        };
        if include_auth {
            details.auth_user = read_string(&mut self.stream, 128)?;
            details.has_password = read_u8(&mut self.stream)? != 0;
        }
        if include_mirrors {
            details.mirrors = Some(read_mirrors(&mut self.stream)?);
        }
        Ok(Some(details))
    }

    fn send(&mut self, frame: &[u8]) -> Result<()> {
        self.stream.begin_frame();
        self.stream.write_all(frame).map_err(IpcError::Io)
    }

    fn read_event_frame(&mut self) -> Result<(MsgHeader, Vec<u8>)> {
        let result = (|| {
            let mut bytes = [0u8; 8];
            if let Some(stop) = &self.stop {
                let (first, remaining) = bytes.split_first_chunk_mut::<1>().unwrap();
                self.stream.read_idle(first, stop)?;
                self.stream.read_exact(remaining)?;
            } else {
                self.stream.read_exact(&mut bytes)?;
            }
            let header = decode_header(&bytes)?;
            let mut payload = vec![0; header.length as usize];
            self.stream.read_exact(&mut payload)?;
            Ok((header, payload))
        })();
        if result.is_err() {
            self.stream.invalidate();
        }
        result
    }

    /// Send an id-only command and read its one-byte `IpcResult`.
    pub fn set_speed_limit(&mut self, id: u32, cap: u64) -> Result<IpcResult> {
        let mut payload = id.to_ne_bytes().to_vec();
        payload.extend_from_slice(&cap.to_ne_bytes());
        self.command(&frame(MsgType::SetSpeedLimitV1, payload)?)
    }

    fn command(&mut self, frame: &[u8]) -> Result<IpcResult> {
        self.send(frame)?;
        IpcResult::try_from(u32::from(read_u8(&mut self.stream)?))
    }

    /// Read a `u32`-length-prefixed JSON reply (config messages).
    fn read_json_reply(&mut self) -> Result<Value> {
        let length = read_u32(&mut self.stream)?;
        if length > MAX_FRAME_SIZE {
            return Err(IpcError::Protocol(format!(
                "JSON reply is {length} bytes, limit is {MAX_FRAME_SIZE}"
            )));
        }
        let mut bytes = vec![0u8; length as usize];
        self.stream.read_exact(&mut bytes)?;
        serde_json::from_slice(&bytes)
            .map_err(|error| IpcError::Protocol(format!("invalid config JSON: {error}")))
    }
}

/// Connect and exchange `MSG_HELLO`. Unix supports pre-HELLO daemons.
fn open_and_negotiate(
    path: &Path,
    timeout: Duration,
    stop: Option<Arc<AtomicBool>>,
) -> Result<(transport::Stream, u16)> {
    let open = || match &stop {
        Some(stop) => transport::connect_until(path, timeout, stop.clone()),
        None => transport::connect(path, timeout),
    };
    let mut stream = open()?;
    match stream
        .write_all(&encode_hello())
        .map_err(IpcError::Io)
        .and_then(|()| read_u16(&mut stream))
    {
        Ok(0) => Err(IpcError::Protocol(
            "invalid daemon protocol version 0".into(),
        )),
        Ok(version) if !transport::LEGACY_HELLO_FALLBACK && version != PROTOCOL_VERSION => {
            Err(IpcError::Protocol(format!(
                "daemon protocol is v{version}, expected v{PROTOCOL_VERSION}"
            )))
        }
        Ok(version) => Ok((stream, version)),
        Err(IpcError::Io(error))
            if transport::LEGACY_HELLO_FALLBACK
                && matches!(
                    error.kind(),
                    io::ErrorKind::UnexpectedEof
                        | io::ErrorKind::BrokenPipe
                        | io::ErrorKind::ConnectionReset
                ) =>
        {
            drop(stream);
            Ok((open()?, 1))
        }
        Err(error) => Err(error),
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

// IPC unit tests use Unix socket pairs. Gate them with the transport target so
// a future Windows `cargo check --tests` does not need a fake endpoint; the
// codecs themselves stay portable.
#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use serde_json::Value;
    use std::io::{Read, Write};
    use std::os::unix::net::UnixStream;
    use std::thread;

    fn push_row(
        out: &mut Vec<u8>,
        id: u32,
        url: &str,
        dest: &str,
        status: &str,
        progress: f32,
        total_size: Option<u64>,
    ) {
        push_u32(out, id);
        push_string(out, url);
        push_string(out, dest);
        push_string(out, status);
        push_f32(out, progress);
        if let Some(size) = total_size {
            push_u64(out, size);
        }
    }

    #[test]
    fn header_encodes_native_layout() {
        let frame = encode_hello();
        assert_eq!(frame.len(), 8);
        assert_eq!(&frame[..4], &0u32.to_ne_bytes());
        assert_eq!(&frame[4..8], &(MsgType::Hello as u32).to_ne_bytes());

        let header = decode_header(&frame).unwrap();
        assert_eq!(
            header,
            MsgHeader {
                length: 0,
                msg_type: MsgType::Hello
            }
        );
    }

    #[test]
    fn decode_header_rejects_short_unknown_and_oversized() {
        assert!(decode_header(&[0u8; 7]).is_err());

        let mut unknown = [0u8; 8];
        unknown[4..].copy_from_slice(&u32::MAX.to_ne_bytes());
        assert!(matches!(
            decode_header(&unknown),
            Err(IpcError::Protocol(_))
        ));

        let mut oversized = [0u8; 8];
        oversized[..4].copy_from_slice(&(MAX_FRAME_SIZE + 1).to_ne_bytes());
        oversized[4..].copy_from_slice(&(MsgType::Hello as u32).to_ne_bytes());
        assert!(matches!(
            decode_header(&oversized),
            Err(IpcError::Protocol(_))
        ));
    }

    #[test]
    fn id_commands_have_expected_layout() {
        for (frame, msg_type) in [
            (encode_pause(0x0102_0304), MsgType::Pause),
            (encode_resume(0x0102_0304), MsgType::Resume),
            (encode_cancel(0x0102_0304), MsgType::Cancel),
            (encode_refresh_url(0x0102_0304), MsgType::RefreshUrl),
        ] {
            assert_eq!(frame.len(), 12);
            assert_eq!(&frame[..4], &4u32.to_ne_bytes());
            assert_eq!(&frame[4..8], &(msg_type as u32).to_ne_bytes());
            assert_eq!(&frame[8..], &0x0102_0304u32.to_ne_bytes());
        }
    }

    #[test]
    fn remove_download_has_flag_byte() {
        let frame = encode_remove_download(9, true);
        assert_eq!(frame.len(), 13);
        assert_eq!(&frame[..4], &5u32.to_ne_bytes());
        assert_eq!(
            &frame[4..8],
            &(MsgType::RemoveDownload as u32).to_ne_bytes()
        );
        assert_eq!(&frame[8..12], &9u32.to_ne_bytes());
        assert_eq!(frame[12], 1);

        let frame = encode_remove_download(9, false);
        assert_eq!(frame[12], 0);
    }

    #[test]
    fn list_requests_have_expected_layout() {
        let all = encode_list_all();
        assert_eq!(all.len(), 8);
        assert_eq!(&all[4..8], &(MsgType::ListAll as u32).to_ne_bytes());

        let page = encode_list_page_with_size(40, 25);
        assert_eq!(page.len(), 16);
        assert_eq!(&page[..4], &8u32.to_ne_bytes());
        assert_eq!(
            &page[4..8],
            &(MsgType::ListPageWithSize as u32).to_ne_bytes()
        );
        assert_eq!(&page[8..12], &40u32.to_ne_bytes());
        assert_eq!(&page[12..], &25u32.to_ne_bytes());
    }

    #[test]
    fn add_download_v3_serializes_options_json() {
        let options = AddOptions {
            mirrors: vec![],
            cookie: Some("session=abc".into()),
            referrer: Some("https://example.com/".into()),
            extra_headers: Some("X-Test: 1\nX-Other: 2".into()),
            expected_sha256: Some("deadbeef".into()),
            speed_limit_bps: 4096,
            negotiated_auth: false,
            auth_user: Some("user".into()),
            auth_password: Some("secret".into()),
            queue_id: 2,
            auto_directory: true,
            category_id: 0,
        };
        let frame = encode_add_download(
            PROTOCOL_VERSION,
            "https://example.com/file.bin",
            "/tmp/file.bin",
            &options,
            true,
        )
        .unwrap();

        let header = decode_header(&frame[..8]).unwrap();
        assert_eq!(header.msg_type, MsgType::AddDownloadV3);
        assert_eq!(header.length as usize, frame.len() - 8);

        let mut reader = WireReader::new(&frame[8..]);
        assert_eq!(
            read_string(&mut reader, MAX_URL_LEN).unwrap(),
            "https://example.com/file.bin"
        );
        assert_eq!(
            read_string(&mut reader, MAX_PATH_LEN).unwrap(),
            "/tmp/file.bin"
        );
        let json_text = read_string(&mut reader, MAX_OPTIONS_JSON).unwrap();
        reader.finish().unwrap();

        let json: Value = serde_json::from_str(&json_text).unwrap();
        assert_eq!(json["auto_filename"], Value::Bool(true));
        assert_eq!(json["auto_directory"], Value::Bool(true));
        assert_eq!(json["queue_id"].as_u64(), Some(2));
        assert_eq!(json["cookie"], "session=abc");
        assert_eq!(json["referrer"], "https://example.com/");
        assert_eq!(json["extra_headers"], "X-Test: 1\nX-Other: 2");
        assert_eq!(json["expected_sha256"], "deadbeef");
        assert_eq!(json["speed_limit_bps"].as_u64(), Some(4096));
        assert_eq!(json["auth_user"], "user");
        assert_eq!(json["auth_password"], "secret");

        let negotiated = AddOptions {
            negotiated_auth: true,
            ..options
        };
        let json: Value =
            serde_json::from_str(&add_options_json(PROTOCOL_VERSION, &negotiated, true)).unwrap();
        assert!(json.get("auth_user").is_none() && json.get("auth_password").is_none());
        assert_eq!(json["negotiated_auth"]["auth_user"], "user");
        assert_eq!(json["negotiated_auth"]["auth_password"], "secret");
    }

    #[test]
    fn category_override_uses_the_versioned_add_payload() {
        let options = AddOptions {
            category_id: 7,
            ..AddOptions::default()
        };
        assert!(matches!(
            encode_add_download(22, "https://example.com/a", "/tmp/a", &options, true),
            Err(IpcError::Unsupported { required: 23, .. })
        ));
        let frame =
            encode_add_download(23, "https://example.com/a", "/tmp/a", &options, true).unwrap();
        assert_eq!(
            decode_header(&frame[..8]).unwrap().msg_type,
            MsgType::AddDownloadV4
        );
        let mut reader = WireReader::new(&frame[8..]);
        read_string(&mut reader, MAX_URL_LEN).unwrap();
        read_string(&mut reader, MAX_PATH_LEN).unwrap();
        let json: Value =
            serde_json::from_str(&read_string(&mut reader, MAX_OPTIONS_JSON).unwrap()).unwrap();
        assert_eq!(json["category_id"], 7);
    }

    #[test]
    fn add_download_selects_message_by_version() {
        let options = AddOptions::default();

        // v1/v2: auto naming is carried by the message type.
        let legacy = encode_add_download(1, "https://a", "/tmp/a", &options, false).unwrap();
        assert_eq!(
            decode_header(&legacy[..8]).unwrap().msg_type,
            MsgType::AddDownload
        );
        let auto = encode_add_download(2, "https://a", "/tmp/a", &options, true).unwrap();
        assert_eq!(
            decode_header(&auto[..8]).unwrap().msg_type,
            MsgType::AddDownloadAuto
        );

        // v3-v5: type 42 with auto_filename, no auto_directory.
        let v2 = encode_add_download(3, "https://a", "/tmp/a", &options, true).unwrap();
        assert_eq!(
            decode_header(&v2[..8]).unwrap().msg_type,
            MsgType::AddDownloadV2
        );
        let mut reader = WireReader::new(&v2[8..]);
        read_string(&mut reader, MAX_URL_LEN).unwrap();
        read_string(&mut reader, MAX_PATH_LEN).unwrap();
        let json: Value =
            serde_json::from_str(&read_string(&mut reader, MAX_OPTIONS_JSON).unwrap()).unwrap();
        assert_eq!(json["auto_filename"], Value::Bool(true));
        assert!(json.get("auto_directory").is_none());

        // v6+: type 50 with auto_directory.
        let v3 = encode_add_download(6, "https://a", "/tmp/a", &options, false).unwrap();
        assert_eq!(
            decode_header(&v3[..8]).unwrap().msg_type,
            MsgType::AddDownloadV3
        );
        let mut reader = WireReader::new(&v3[8..]);
        read_string(&mut reader, MAX_URL_LEN).unwrap();
        read_string(&mut reader, MAX_PATH_LEN).unwrap();
        let json: Value =
            serde_json::from_str(&read_string(&mut reader, MAX_OPTIONS_JSON).unwrap()).unwrap();
        assert_eq!(json["auto_filename"], Value::Bool(false));
        assert_eq!(json["auto_directory"], Value::Bool(false));
    }

    #[test]
    fn add_download_validates_bounds_and_versions() {
        let options = AddOptions::default();

        let long_url = "a".repeat(MAX_URL_LEN);
        assert!(matches!(
            encode_add_download(17, &long_url, "/tmp/a", &options, false),
            Err(IpcError::Protocol(_))
        ));

        let long_dest = "a".repeat(MAX_PATH_LEN);
        assert!(matches!(
            encode_add_download(17, "https://a", &long_dest, &options, false),
            Err(IpcError::Protocol(_))
        ));

        let queued = AddOptions {
            queue_id: 2,
            ..Default::default()
        };
        assert!(matches!(
            encode_add_download(4, "https://a", "/tmp/a", &queued, false),
            Err(IpcError::Unsupported {
                feature: "queue_id",
                required: 5,
                daemon: 4
            })
        ));
        assert!(encode_add_download(5, "https://a", "/tmp/a", &queued, false).is_ok());
    }

    #[test]
    fn add_download_rejects_oversized_frame() {
        let payload = vec![0u8; MAX_FRAME_SIZE as usize + 1];
        assert!(matches!(
            frame(MsgType::Hello, payload),
            Err(IpcError::Protocol(_))
        ));
    }

    #[test]
    fn add_response_decodes_result_and_id() {
        let mut bytes = Vec::new();
        push_u32(&mut bytes, IpcResult::Ok as u32);
        push_u32(&mut bytes, 7);
        let outcome = decode_add_response(&bytes).unwrap();
        assert_eq!(
            outcome,
            AddOutcome {
                result: IpcResult::Ok,
                id: 7
            }
        );
        assert!(!outcome.is_duplicate());

        let mut duplicate = Vec::new();
        push_u32(&mut duplicate, IpcResult::Rejected as u32);
        push_u32(&mut duplicate, 12);
        let outcome = decode_add_response(&duplicate).unwrap();
        assert!(outcome.is_duplicate());

        assert!(decode_add_response(&[0u8; 4]).is_err());

        let mut unknown = Vec::new();
        push_u32(&mut unknown, 9);
        push_u32(&mut unknown, 1);
        assert!(matches!(
            decode_add_response(&unknown),
            Err(IpcError::Protocol(_))
        ));
    }

    #[test]
    fn list_all_response_decodes_rows() {
        let mut response = Vec::new();
        push_u32(&mut response, 2);
        push_row(
            &mut response,
            1,
            "https://example.com/ü.bin",
            "/tmp/ü.bin",
            "ACTIVE",
            0.5,
            None,
        );
        push_row(
            &mut response,
            2,
            "https://example.com/b.bin",
            "/tmp/b.bin",
            "DONE",
            1.0,
            None,
        );

        let rows = decode_list_all_response(&response).unwrap();
        assert_eq!(rows.len(), 2);
        assert_eq!(rows[0].id, 1);
        assert_eq!(rows[0].url, "https://example.com/ü.bin");
        assert_eq!(rows[0].dest_path, "/tmp/ü.bin");
        assert_eq!(rows[0].status, "ACTIVE");
        assert_eq!(rows[0].progress, 0.5);
        assert_eq!(rows[0].total_size, None);
        assert_eq!(rows[1].status, "DONE");
    }

    #[test]
    fn list_all_response_rejects_excess_and_truncation() {
        let mut too_many = Vec::new();
        push_u32(&mut too_many, LIST_ALL_MAX + 1);
        assert!(matches!(
            decode_list_all_response(&too_many),
            Err(IpcError::Protocol(_))
        ));

        let mut truncated = Vec::new();
        push_u32(&mut truncated, 1);
        push_u32(&mut truncated, 5);
        assert!(decode_list_all_response(&truncated).is_err());

        let mut trailing = Vec::new();
        push_u32(&mut trailing, 0);
        trailing.push(0xff);
        assert!(matches!(
            decode_list_all_response(&trailing),
            Err(IpcError::Protocol(_))
        ));
    }

    #[test]
    fn page_response_decodes_sizes() {
        let mut response = Vec::new();
        push_u32(&mut response, 42);
        push_u32(&mut response, 2);
        push_row(
            &mut response,
            3,
            "https://example.com/c.bin",
            "/tmp/c.bin",
            "PAUSED",
            0.25,
            Some(1234),
        );
        push_row(
            &mut response,
            4,
            "https://example.com/d.bin",
            "/tmp/d.bin",
            "DONE",
            1.0,
            Some(0),
        );

        let page = decode_page_response(&response).unwrap();
        assert_eq!(page.total, 42);
        assert_eq!(page.rows.len(), 2);
        assert_eq!(page.rows[0].total_size, Some(1234));
        assert_eq!(page.rows[1].total_size, Some(0));
    }

    #[test]
    fn string_decoder_rejects_overlong_and_invalid_utf8() {
        let mut overlong = Vec::new();
        push_u32(&mut overlong, MAX_URL_LEN as u32);
        overlong.extend(std::iter::repeat_n(b'a', MAX_URL_LEN));
        let mut reader = WireReader::new(&overlong);
        assert!(matches!(
            read_string(&mut reader, MAX_URL_LEN),
            Err(IpcError::Protocol(_))
        ));

        let mut invalid = Vec::new();
        push_u32(&mut invalid, 1);
        invalid.push(0xff);
        let mut reader = WireReader::new(&invalid);
        assert!(matches!(
            read_string(&mut reader, MAX_URL_LEN),
            Err(IpcError::Protocol(_))
        ));
    }

    #[test]
    fn empty_string_is_valid() {
        let mut bytes = Vec::new();
        push_u32(&mut bytes, 0);
        let mut reader = WireReader::new(&bytes);
        assert_eq!(read_string(&mut reader, MAX_URL_LEN).unwrap(), "");
    }

    #[test]
    fn list_all_round_trips_over_socketpair() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();

        let server_thread = thread::spawn(move || {
            let mut header = [0u8; 8];
            server.read_exact(&mut header).unwrap();
            assert_eq!(
                decode_header(&header).unwrap(),
                MsgHeader {
                    length: 0,
                    msg_type: MsgType::ListAll
                }
            );

            let mut response = Vec::new();
            push_u32(&mut response, 1);
            push_row(
                &mut response,
                8,
                "https://example.com/e.bin",
                "/tmp/e.bin",
                "QUEUED",
                0.0,
                None,
            );
            server.write_all(&response).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 1,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let rows = ipc.list_all().unwrap();
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].id, 8);
        assert_eq!(rows[0].status, "QUEUED");
        server_thread.join().unwrap();
    }

    #[test]
    fn history_reads_every_page() {
        let (client, mut server) = UnixStream::pair().unwrap();
        let handler = thread::spawn(move || {
            for (offset, count) in [(0, 500), (500, 1)] {
                let mut request = [0; 16];
                server.read_exact(&mut request).unwrap();
                assert_eq!(
                    request.to_vec(),
                    encode_list_page_with_category(offset, 500)
                );
                let mut reply = Vec::new();
                push_u32(&mut reply, 501);
                push_u32(&mut reply, count);
                for index in offset..offset + count {
                    push_u32(&mut reply, 501 - index);
                    for value in ["https://example.com/file", "/tmp/file", "DONE"] {
                        push_string(&mut reply, value);
                    }
                    push_f32(&mut reply, 1.0);
                    push_u64(&mut reply, 42);
                    push_u32(&mut reply, 1);
                }
                server.write_all(&reply).unwrap();
            }
        });
        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 7,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let page = ipc.history().unwrap();
        assert_eq!(page.rows.len(), 501);
        assert_eq!(page.rows[500].id, 1);
        handler.join().unwrap();
    }

    #[test]
    fn custom_category_commands_round_trip() {
        let (client, mut server) = UnixStream::pair().unwrap();
        let handler = thread::spawn(move || {
            for (kind, name) in [
                (MsgType::CategoryCreateV1, "Books"),
                (MsgType::CategoryUpdateV1, "Reading"),
                (MsgType::CategoryDeleteV1, ""),
            ] {
                let mut header = [0; 8];
                server.read_exact(&mut header).unwrap();
                let header = decode_header(&header).unwrap();
                assert_eq!(header.msg_type, kind);
                let mut body = vec![0; header.length as usize];
                server.read_exact(&mut body).unwrap();
                if kind == MsgType::CategoryDeleteV1 {
                    assert_eq!(body, 17u32.to_ne_bytes());
                } else {
                    let rows = decode_category_records(1, &body).unwrap();
                    assert_eq!(rows[0].name, name);
                    assert_eq!(rows[0].extensions, "epub,pdf");
                    assert_eq!(rows[0].default_dir, "Books");
                }
                server.write_all(&[0]).unwrap();
                if kind == MsgType::CategoryCreateV1 {
                    server.write_all(&17u32.to_ne_bytes()).unwrap();
                }
            }
        });
        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 7,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let mut draft = crate::model::CategoryDraft {
            id: 0,
            name: "Books".into(),
            extensions: "epub,pdf".into(),
            default_dir: "Books".into(),
        };
        ipc.save_category(&draft).unwrap();
        draft.id = 17;
        draft.name = "Reading".into();
        ipc.save_category(&draft).unwrap();
        ipc.delete_category(draft.id).unwrap();
        handler.join().unwrap();
    }

    #[test]
    fn queue_records_round_trip_over_socketpair() {
        for version in [5, 25] {
            let v2 = version >= 25;
            let (client, mut server) = UnixStream::pair().unwrap();
            let handler = thread::spawn(move || {
                let mut header = [0; 8];
                server.read_exact(&mut header).unwrap();
                assert_eq!(
                    decode_header(&header).unwrap().msg_type,
                    if v2 {
                        MsgType::QueueCreateV2
                    } else {
                        MsgType::QueueCreate
                    }
                );
                let mut row = vec![0; if v2 { 720 } else { 688 }];
                server.read_exact(&mut row).unwrap();
                assert_eq!(&row[140..146], b"23:00\0");
                server.write_all(&[0]).unwrap();
                server.write_all(&7u32.to_ne_bytes()).unwrap();
                server.read_exact(&mut header).unwrap();
                assert_eq!(
                    decode_header(&header).unwrap().msg_type,
                    if v2 {
                        MsgType::QueueListV2
                    } else {
                        MsgType::QueueList
                    }
                );
                row[..4].copy_from_slice(&7u32.to_ne_bytes());
                server.write_all(&1u32.to_ne_bytes()).unwrap();
                server.write_all(&row).unwrap();
            });
            let mut ipc = IpcClient {
                stream: Box::new(client),
                version,
                path: PathBuf::new(),
                timeout: Duration::from_secs(2),
                stop: None,
            };
            let mut queue = crate::model::Queue {
                name: "Night".into(),
                schedule_start: "23:00".into(),
                schedule_stop: "07:00".into(),
                max_concurrent: 2,
                priority: 12,
                ..Default::default()
            };
            if v2 {
                queue.weekdays = 33;
                queue.date = "2028-01-01".into();
                queue.keep_awake = true;
                queue.hourly_bytes = 1_500_000;
                queue.daily_bytes = 4_000_000_000;
            }
            ipc.save_queue(&queue).unwrap();
            queue.id = 7;
            assert_eq!(ipc.queues().unwrap(), vec![queue]);
            handler.join().unwrap();
        }
    }

    #[test]
    fn pause_round_trips_over_socketpair() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();

        let server_thread = thread::spawn(move || {
            let mut request = [0u8; 12];
            server.read_exact(&mut request).unwrap();
            assert_eq!(
                decode_header(&request[..8]).unwrap(),
                MsgHeader {
                    length: 4,
                    msg_type: MsgType::Pause
                }
            );
            assert_eq!(&request[8..], &77u32.to_ne_bytes());
            server.write_all(&[IpcResult::Ok as u8]).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 1,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        assert_eq!(ipc.pause(77).unwrap(), IpcResult::Ok);
        server_thread.join().unwrap();
    }

    #[test]
    fn commands_gate_on_daemon_version() {
        let (client, _server) = UnixStream::pair().unwrap();
        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 3,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };

        assert!(matches!(
            ipc.remove_download(1, false),
            Err(IpcError::Unsupported {
                feature: "remove_download",
                required: 4,
                daemon: 3
            })
        ));
        assert!(matches!(
            ipc.redownload(1),
            Err(IpcError::Unsupported {
                feature: "refresh_url",
                required: 9,
                daemon: 3
            })
        ));
    }

    #[test]
    fn subscribe_frames_name_the_right_message_type() {
        let v1 = encode_subscribe();
        assert_eq!(v1.len(), 8);
        assert_eq!(decode_header(&v1).unwrap().msg_type, MsgType::Subscribe);

        let v2 = encode_subscribe_v2();
        assert_eq!(v2.len(), 8);
        assert_eq!(decode_header(&v2).unwrap().msg_type, MsgType::SubscribeV2);
    }

    fn progress_v2_payload() -> Vec<u8> {
        let mut payload = vec![0u8; PROGRESS_V2_SIZE];
        payload[0..4].copy_from_slice(&7u32.to_ne_bytes());
        payload[8..16].copy_from_slice(&1234u64.to_ne_bytes());
        payload[16..24].copy_from_slice(&4096u64.to_ne_bytes());
        payload[24..32].copy_from_slice(&512u64.to_ne_bytes());
        payload[32..40].copy_from_slice(&42u64.to_ne_bytes());
        payload[40..44].copy_from_slice(&0.5f32.to_ne_bytes());
        payload[44..50].copy_from_slice(b"ACTIVE");
        payload[68..72].copy_from_slice(b"boom");
        payload
    }

    #[test]
    fn progress_v2_uses_native_offsets_and_padding() {
        let event = decode_progress_v2(&progress_v2_payload()).unwrap();
        assert_eq!(
            event,
            EventProgressV2 {
                download_id: 7,
                bytes_received: 1234,
                total_bytes: 4096,
                speed_bps: 512,
                eta_seconds: 42,
                progress: 0.5,
                status: "ACTIVE".to_string(),
                error: "boom".to_string(),
            }
        );
        assert_eq!(PROGRESS_V2_SIZE, 328);
        assert!(decode_progress_v2(&[0u8; 16]).is_err());
    }

    #[test]
    fn decode_event_reads_v1_and_v2_frames() {
        let mut v1 = Vec::new();
        push_u32(&mut v1, 11);
        push_f32(&mut v1, 0.25);
        push_string(&mut v1, "PAUSED");
        let header = MsgHeader {
            length: v1.len() as u32,
            msg_type: MsgType::StatusEvent,
        };
        assert_eq!(
            decode_event(header, &v1).unwrap(),
            Some(IpcEvent::Status(StatusEvent {
                id: 11,
                progress: 0.25,
                status: Some("PAUSED".to_string()),
            }))
        );

        let payload = progress_v2_payload();
        let header = MsgHeader {
            length: payload.len() as u32,
            msg_type: MsgType::StatusEventV2,
        };
        match decode_event(header, &payload).unwrap() {
            Some(IpcEvent::ProgressV2(event)) => assert_eq!(event.download_id, 7),
            other => panic!("unexpected event: {other:?}"),
        }

        // A v2 frame with the wrong size is ignored rather than decoded.
        let short = MsgHeader {
            length: 4,
            msg_type: MsgType::StatusEventV2,
        };
        assert_eq!(decode_event(short, &[0u8; 4]).unwrap(), None);

        // Non-event frames are ignored.
        let ignored = MsgHeader {
            length: 0,
            msg_type: MsgType::Hello,
        };
        assert_eq!(decode_event(ignored, &[]).unwrap(), None);
    }

    #[test]
    fn page_with_category_decodes_category_ids() {
        let mut response = Vec::new();
        push_u32(&mut response, 5);
        push_u32(&mut response, 1);
        push_u32(&mut response, 3);
        push_string(&mut response, "https://example.com/c.bin");
        push_string(&mut response, "/tmp/c.bin");
        push_string(&mut response, "ACTIVE");
        push_f32(&mut response, 0.5);
        push_u64(&mut response, 999);
        push_u32(&mut response, 4);

        let page = decode_page_with_category_response(&response).unwrap();
        assert_eq!(page.total, 5);
        assert_eq!(page.rows[0].category_id, 4);
        assert_eq!(page.rows[0].total_size, Some(999));
    }

    #[test]
    fn category_records_use_native_layout() {
        let mut record = vec![0u8; CATEGORY_V1_SIZE];
        record[0..4].copy_from_slice(&3u32.to_ne_bytes());
        record[4..9].copy_from_slice(b"Video");
        record[132..139].copy_from_slice(b"mp4,mkv");
        record[644..657].copy_from_slice(b"/home/me/Vids");
        record[1672..1680].copy_from_slice(&1700000000i64.to_ne_bytes());

        let categories = decode_category_records(1, &record).unwrap();
        assert_eq!(
            categories,
            vec![CategoryRecord {
                id: 3,
                name: "Video".to_string(),
                extensions: "mp4,mkv".to_string(),
                default_dir: "/home/me/Vids".to_string(),
                created_at: 1_700_000_000,
            }]
        );

        assert!(decode_category_records(MAX_CATEGORIES + 1, &[]).is_err());
        assert!(decode_category_records(1, &record[..10]).is_err());
    }

    #[test]
    fn next_event_reads_one_framed_event() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();

        let payload = progress_v2_payload();
        let server_thread = thread::spawn(move || {
            server
                .write_all(&encode_header(MsgType::StatusEventV2, payload.len() as u32))
                .unwrap();
            server.write_all(&payload).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 2,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        match ipc.next_event().unwrap() {
            EventRead::Event(IpcEvent::ProgressV2(event)) => {
                assert_eq!(event.download_id, 7)
            }
            other => panic!("unexpected event: {other:?}"),
        }
        server_thread.join().unwrap();
    }

    #[test]
    fn mirror_messages_round_trip() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let url = "https://mirror.test/file";
        let worker = thread::spawn(move || {
            let mut rows = Vec::new();
            push_u32(&mut rows, 1);
            push_string(&mut rows, url);
            push_string(&mut rows, "rejected");
            push_string(&mut rows, "Length mismatch");

            for message in 93u32..=97 {
                let mut header = [0; 8];
                server.read_exact(&mut header).unwrap();
                assert_eq!(&header[4..], &message.to_ne_bytes());
                let mut payload =
                    vec![0; u32::from_ne_bytes(header[..4].try_into().unwrap()) as usize];
                server.read_exact(&mut payload).unwrap();
                if message == 93 {
                    let mut fields = WireReader::new(&payload);
                    assert_eq!(
                        read_string(&mut fields, MAX_URL_LEN).unwrap(),
                        "https://primary.test/file"
                    );
                    assert_eq!(read_string(&mut fields, MAX_PATH_LEN).unwrap(), "/tmp/file");
                    let json: Value = serde_json::from_str(
                        &read_string(&mut fields, MAX_FRAME_SIZE as usize).unwrap(),
                    )
                    .unwrap();
                    assert_eq!(json["mirrors"], serde_json::json!([url]));
                    assert_eq!(json["category_id"], 2);
                    let mut reply = Vec::new();
                    push_u32(&mut reply, 0);
                    push_u32(&mut reply, 7);
                    server.write_all(&reply).unwrap();
                    continue;
                }
                assert_eq!(&payload[..4], &7u32.to_ne_bytes());
                match message {
                    94 | 95 => {
                        assert_eq!(&payload[4..], url.as_bytes());
                        server.write_all(&[0]).unwrap();
                    }
                    96 => {
                        assert_eq!(payload.len(), 4);
                        server.write_all(&rows).unwrap();
                    }
                    97 => {
                        assert_eq!(payload.len(), 4);
                        let mut reply = vec![1];
                        for _ in 0..4 {
                            push_string(&mut reply, "");
                        }
                        push_u64(&mut reply, 100);
                        push_string(&mut reply, "");
                        reply.push(0);
                        reply.extend_from_slice(&rows);
                        server.write_all(&reply).unwrap();
                    }
                    _ => unreachable!(),
                }
            }
        });
        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 25,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let options = AddOptions {
            mirrors: vec![url.into()],
            category_id: 2,
            ..AddOptions::default()
        };
        assert_eq!(
            ipc.add_download("https://primary.test/file", "/tmp/file", &options, true)
                .unwrap()
                .id,
            7
        );
        assert!(ipc.change_mirror(7, url, true).unwrap().is_ok());
        assert!(ipc.change_mirror(7, url, false).unwrap().is_ok());
        let rows = ipc.list_mirrors(7).unwrap();
        assert_eq!(
            rows,
            [MirrorRecord {
                url: url.into(),
                status: "rejected".into(),
                last_error: "Length mismatch".into()
            }]
        );
        let details = ipc.get_details_with_mirrors(7).unwrap().unwrap();
        assert_eq!(details.speed_limit_bps, 100);
        assert_eq!(details.mirrors, Some(rows));
        worker.join().unwrap();
    }

    #[test]
    fn get_details_decodes_v2_options() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();

        let server_thread = thread::spawn(move || {
            let mut request = [0u8; 12];
            server.read_exact(&mut request).unwrap();
            assert_eq!(
                &request[4..8],
                &(MsgType::GetDetailsV2 as u32).to_ne_bytes()
            );

            let mut response = vec![1u8];
            push_string(&mut response, "session=abc");
            push_string(&mut response, "https://example.com/");
            push_string(&mut response, "X-Test: 1");
            push_string(&mut response, "deadbeef");
            push_u64(&mut response, 4096);
            push_string(&mut response, "alice");
            response.push(1);
            server.write_all(&response).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 2,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let details = ipc.get_details(7).unwrap().expect("details exist");
        assert_eq!(details.cookie, "session=abc");
        assert_eq!(details.referrer, "https://example.com/");
        assert_eq!(details.extra_headers, "X-Test: 1");
        assert_eq!(details.expected_sha256, "deadbeef");
        assert_eq!(details.speed_limit_bps, 4096);
        assert_eq!(details.auth_user, "alice");
        assert!(details.has_password);
        server_thread.join().unwrap();
    }

    #[test]
    fn get_details_reports_a_missing_row() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let server_thread = thread::spawn(move || {
            let mut request = [0u8; 12];
            server.read_exact(&mut request).unwrap();
            server.write_all(&[0u8]).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 2,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        assert_eq!(ipc.get_details(99).unwrap(), None);
        server_thread.join().unwrap();
    }

    #[test]
    fn config_encoders_use_protocol_v18_messages() {
        let frame = encode_config_get();
        assert_eq!(&frame[..4], &0u32.to_ne_bytes());
        assert_eq!(&frame[4..8], &(MsgType::ConfigGetV1 as u32).to_ne_bytes());

        let body = br#"{"base_version":1,"config":{}}"#;
        let frame = encode_config_set(body).unwrap();
        assert_eq!(&frame[..4], &(body.len() as u32).to_ne_bytes());
        assert_eq!(&frame[4..8], &(MsgType::ConfigSetV1 as u32).to_ne_bytes());
        assert_eq!(&frame[8..], body);
    }

    #[test]
    fn config_get_reads_length_prefixed_json() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let reply = br#"{"ok":true,"version":4,"config":{}}"#.to_vec();
        let server_thread = thread::spawn(move || {
            let mut request = [0u8; 8];
            server.read_exact(&mut request).unwrap();
            server
                .write_all(&(reply.len() as u32).to_ne_bytes())
                .unwrap();
            server.write_all(&reply).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 18,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let value = ipc.config_get().unwrap();
        assert_eq!(value["version"], 4);
        server_thread.join().unwrap();
    }

    #[test]
    fn config_get_requires_protocol_v18() {
        let (client, _server) = UnixStream::pair().unwrap();
        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 17,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        match ipc.config_get() {
            Err(IpcError::Unsupported { required, .. }) => assert_eq!(required, 18),
            other => panic!("unexpected result: {other:?}"),
        }
    }

    #[test]
    fn next_event_decodes_config_changed_json() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let payload = br#"{"ok":true,"version":9,"config":{}}"#.to_vec();
        let server_thread = thread::spawn(move || {
            server
                .write_all(&encode_header(
                    MsgType::ConfigChangedV1,
                    payload.len() as u32,
                ))
                .unwrap();
            server.write_all(&payload).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 18,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        match ipc.next_event().unwrap() {
            EventRead::Event(IpcEvent::ConfigChanged(value)) => {
                assert_eq!(value["version"], 9)
            }
            other => panic!("unexpected event: {other:?}"),
        }
        server_thread.join().unwrap();
    }

    #[test]
    fn update_encoders_use_protocol_v19_messages() {
        let frame = encode_update_status();
        assert_eq!(&frame[..4], &0u32.to_ne_bytes());
        assert_eq!(
            &frame[4..8],
            &(MsgType::UpdateStatusV1 as u32).to_ne_bytes()
        );

        let frame = encode_update_check(true);
        let body = br#"{"force":true}"#;
        assert_eq!(&frame[..4], &(body.len() as u32).to_ne_bytes());
        assert_eq!(&frame[4..8], &(MsgType::UpdateCheckV1 as u32).to_ne_bytes());
        assert_eq!(&frame[8..], body);

        let frame = encode_update_check(false);
        assert_eq!(&frame[..4], &0u32.to_ne_bytes());
        assert_eq!(&frame[4..8], &(MsgType::UpdateCheckV1 as u32).to_ne_bytes());
    }

    #[test]
    fn update_status_reads_json_and_gates_on_v19() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let reply = br#"{"ok":true,"available":false,"latest_version":""}"#.to_vec();
        let server_thread = thread::spawn(move || {
            let mut request = [0u8; 8];
            server.read_exact(&mut request).unwrap();
            server
                .write_all(&(reply.len() as u32).to_ne_bytes())
                .unwrap();
            server.write_all(&reply).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 19,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        let value = ipc.update_status().unwrap();
        assert_eq!(value["available"], false);
        server_thread.join().unwrap();

        let (client, _server) = UnixStream::pair().unwrap();
        let mut old = IpcClient {
            stream: Box::new(client),
            version: 18,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        match old.update_status() {
            Err(IpcError::Unsupported { required, .. }) => assert_eq!(required, 19),
            other => panic!("unexpected result: {other:?}"),
        }
    }

    #[test]
    fn next_event_decodes_update_available_json() {
        let (client, mut server) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let payload = br#"{"ok":true,"available":true,"latest_version":"0.4.0"}"#.to_vec();
        let server_thread = thread::spawn(move || {
            server
                .write_all(&encode_header(
                    MsgType::UpdateAvailableV1,
                    payload.len() as u32,
                ))
                .unwrap();
            server.write_all(&payload).unwrap();
        });

        let mut ipc = IpcClient {
            stream: Box::new(client),
            version: 19,
            path: PathBuf::new(),
            timeout: Duration::from_secs(2),
            stop: None,
        };
        match ipc.next_event().unwrap() {
            EventRead::Event(IpcEvent::UpdateAvailable(value)) => {
                assert_eq!(value["latest_version"], "0.4.0")
            }
            other => panic!("unexpected event: {other:?}"),
        }
        server_thread.join().unwrap();
    }
}
