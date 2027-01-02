//! Browser-offer IPC. Raw layouts mirror `ipc_socket.h`; newer metadata and
//! confirmation options use bounded JSON messages introduced in protocol v20.

use std::io::Read as _;
use std::path::PathBuf;
use std::time::Duration;

use serde_json::Value;

use super::{
    AddOptions, AddOutcome, EventProgressV2, IpcClient, IpcError, IpcResult, MsgType, Result,
    decode_progress_v2,
};

pub const BROWSER_OFFER_SIZE: usize = 4888;
pub const BROWSER_PROGRESS_SIZE: usize = 1336;
pub const BROWSER_REQUEST_ID_CAPACITY: usize = 128;
pub const BROWSER_FILENAME_CAPACITY: usize = 512;
pub const BROWSER_MIME_CAPACITY: usize = 128;
// Manifest inspection can take longer than a local queue command.
const OFFER_METADATA_TIMEOUT: Duration = Duration::from_secs(17);

/// Outcomes of manual and browser-assisted address replacement.
#[derive(Debug, PartialEq, Eq)]
pub enum RefreshOutcome {
    Waiting(Option<String>),
    Resumed,
    Mismatch,
    Expired,
}

impl IpcClient {
    fn send_refresh(&mut self, kind: MsgType, body: Value) -> Result<()> {
        if self.version < 22 {
            return Err(IpcError::Unsupported {
                feature: "Refresh Download Address",
                required: 22,
                daemon: self.version,
            });
        }
        self.send(&super::frame(kind, body.to_string().into_bytes())?)
    }

    pub fn replace_address(
        &mut self,
        id: u32,
        url: &str,
        headers: &str,
        restart: bool,
    ) -> Result<RefreshOutcome> {
        self.send_refresh(
            MsgType::ReplaceAddressV1,
            serde_json::json!({"id": id, "url": url, "headers": headers, "force": restart}),
        )?;
        match super::read_u8(&mut self.stream)? {
            0 => Ok(RefreshOutcome::Resumed),
            4 => Ok(RefreshOutcome::Mismatch),
            2 => Err(IpcError::Protocol(
                "Invalid headers or download is no longer paused or failed.".into(),
            )),
            _ => Err(IpcError::Protocol(
                "Could not verify or save the replacement address.".into(),
            )),
        }
    }

    pub fn browser_refresh(&mut self, id: u32, action: &str) -> Result<RefreshOutcome> {
        self.send_refresh(
            MsgType::RefreshWaitV1,
            serde_json::json!({"id": id, "action": action}),
        )?;
        let reply = self.read_json_reply()?;
        match reply["state"].as_str() {
            Some("waiting") => {
                let source =
                    reply["source"]
                        .as_str()
                        .zip(reply["token"].as_str())
                        .map(|(url, token)| {
                            let delimiter = if url.contains('#') { '&' } else { '#' };
                            format!("{url}{delimiter}cdm-refresh={token}")
                        });
                Ok(RefreshOutcome::Waiting(source))
            }
            Some("resumed") => Ok(RefreshOutcome::Resumed),
            Some("mismatch") => Ok(RefreshOutcome::Mismatch),
            Some("expired" | "canceled") => Ok(RefreshOutcome::Expired),
            _ => Err(IpcError::Protocol(
                "Could not verify the captured download.".into(),
            )),
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum BrowserOfferState {
    #[default]
    Waiting,
    Confirmed,
    Dismissed,
    Unknown(i32),
}

impl BrowserOfferState {
    fn from_i32(value: i32) -> Self {
        match value {
            0 => Self::Waiting,
            1 => Self::Confirmed,
            2 => Self::Dismissed,
            other => Self::Unknown(other),
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum BrowserMediaKind {
    #[default]
    None,
    Hls,
    Dash,
    Video,
    Unknown(u32),
}

impl BrowserMediaKind {
    fn from_u32(value: u32) -> Self {
        match value {
            0 => Self::None,
            1 => Self::Hls,
            2 => Self::Dash,
            3 => Self::Video,
            other => Self::Unknown(other),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BrowserOffer {
    pub offer_id: u32,
    pub download_id: u32,
    pub total_bytes: u64,
    pub state: BrowserOfferState,
    pub request_id: String,
    pub url: String,
    pub filename: String,
    pub mime: String,
    pub referrer: String,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct BrowserProgress {
    pub download_id: u32,
    pub bytes_received: u64,
    pub total_bytes: u64,
    pub progress: f32,
    pub status: String,
    pub error: String,
    pub dest_path: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct MediaSelection {
    pub video: String,
    pub audio: String,
    pub subtitle: String,
}

impl MediaSelection {
    fn json(&self) -> Value {
        serde_json::json!({
            "video": self.video,
            "audio": self.audio,
            "subtitle": self.subtitle,
        })
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct OfferTrack {
    pub id: String,
    pub label: String,
    pub bandwidth: u64,
    pub width: u64,
    pub height: u64,
    pub codecs: String,
    pub language: String,
    pub supported: bool,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BrowserMediaInfo {
    pub offer_version: u32,
    pub status: String,
    pub filename: Option<String>,
    pub selection: MediaSelection,
    pub mp4_output: bool,
    pub variants: Vec<OfferTrack>,
    pub audio: Vec<OfferTrack>,
    pub subtitles: Vec<OfferTrack>,
    pub alternate_audio: bool,
    pub subtitles_supported: bool,
    pub error: Option<String>,
}

impl BrowserMediaInfo {
    fn from_json(value: &Value) -> Result<Self> {
        let object = value
            .as_object()
            .ok_or_else(|| IpcError::Protocol("media info is not an object".into()))?;
        let ok = object.get("ok").and_then(Value::as_bool).unwrap_or(false);
        let offer_version = bounded_u32(object.get("offer_version"), "offer_version")?;
        let status = bounded_string(object.get("status"), 32, "status")?;
        let error = object
            .get("error")
            .and_then(Value::as_str)
            .map(str::to_string);
        if !ok && error.is_none() {
            return Err(IpcError::Protocol("media info has no error".into()));
        }
        let capabilities = object.get("capabilities").and_then(Value::as_object);
        let alternate_audio = capabilities
            .and_then(|values| values.get("alternate_audio"))
            .and_then(Value::as_bool)
            .unwrap_or(false);
        let subtitles_supported = capabilities
            .and_then(|values| values.get("subtitles"))
            .and_then(Value::as_bool)
            .unwrap_or(false);
        let selection = object
            .get("selection")
            .map(|value| bounded_string(Some(value), 63, "selection"))
            .transpose()?
            .unwrap_or_default();
        let mut ids = selection.split('|');
        let selection = MediaSelection {
            video: ids.next().unwrap_or_default().into(),
            audio: ids.next().unwrap_or_default().into(),
            subtitle: ids.next().unwrap_or_default().into(),
        };
        Ok(Self {
            offer_version,
            status,
            filename: object
                .get("filename")
                .map(|value| bounded_string(Some(value), 511, "filename"))
                .transpose()?,
            selection,
            mp4_output: object
                .get("mp4_output")
                .and_then(Value::as_bool)
                .unwrap_or(false),
            variants: parse_tracks(object.get("variants"), 32)?,
            audio: parse_tracks(object.get("audio"), 16)?,
            subtitles: parse_tracks(object.get("subtitles"), 16)?,
            alternate_audio,
            subtitles_supported,
            error,
        })
    }
}

fn bounded_u32(value: Option<&Value>, name: &str) -> Result<u32> {
    let number = value
        .and_then(Value::as_u64)
        .ok_or_else(|| IpcError::Protocol(format!("media info {name} is not an integer")))?;
    u32::try_from(number).map_err(|_| IpcError::Protocol(format!("media info {name} is too large")))
}

fn bounded_string(value: Option<&Value>, limit: usize, name: &str) -> Result<String> {
    let text = value
        .and_then(Value::as_str)
        .ok_or_else(|| IpcError::Protocol(format!("media info {name} is not text")))?;
    if text.len() > limit || text.contains('\0') {
        return Err(IpcError::Protocol(format!("media info {name} is too long")));
    }
    Ok(text.to_string())
}

fn parse_tracks(value: Option<&Value>, limit: usize) -> Result<Vec<OfferTrack>> {
    let Some(values) = value.and_then(Value::as_array) else {
        return Ok(Vec::new());
    };
    if values.len() > limit {
        return Err(IpcError::Protocol("media info track limit exceeded".into()));
    }
    values
        .iter()
        .map(|value| {
            let object = value
                .as_object()
                .ok_or_else(|| IpcError::Protocol("media track is not an object".into()))?;
            Ok(OfferTrack {
                id: bounded_string(object.get("id"), 64, "track ID")?,
                label: bounded_string(object.get("label"), 128, "track label")?,
                bandwidth: object.get("bandwidth").and_then(Value::as_u64).unwrap_or(0),
                width: object.get("width").and_then(Value::as_u64).unwrap_or(0),
                height: object.get("height").and_then(Value::as_u64).unwrap_or(0),
                codecs: object
                    .get("codecs")
                    .and_then(Value::as_str)
                    .unwrap_or_default()
                    .chars()
                    .take(256)
                    .collect(),
                language: object
                    .get("language")
                    .and_then(Value::as_str)
                    .unwrap_or_default()
                    .chars()
                    .take(64)
                    .collect(),
                supported: object
                    .get("supported")
                    .and_then(Value::as_bool)
                    .unwrap_or(false),
            })
        })
        .collect()
}

fn text(bytes: &[u8], field: &str) -> Result<String> {
    let end = bytes
        .iter()
        .position(|byte| *byte == 0)
        .unwrap_or(bytes.len());
    String::from_utf8(bytes[..end].to_vec())
        .map_err(|error| IpcError::Protocol(format!("invalid UTF-8 in {field}: {error}")))
}

fn u32_at(bytes: &[u8], offset: usize) -> u32 {
    u32::from_ne_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn i32_at(bytes: &[u8], offset: usize) -> i32 {
    i32::from_ne_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn u64_at(bytes: &[u8], offset: usize) -> u64 {
    u64::from_ne_bytes(bytes[offset..offset + 8].try_into().unwrap())
}

fn f32_at(bytes: &[u8], offset: usize) -> f32 {
    f32::from_ne_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

pub fn decode_browser_offer(bytes: &[u8]) -> Result<BrowserOffer> {
    if bytes.len() != BROWSER_OFFER_SIZE {
        return Err(IpcError::Protocol(format!(
            "browser offer needs {BROWSER_OFFER_SIZE} bytes, got {}",
            bytes.len()
        )));
    }
    Ok(BrowserOffer {
        offer_id: u32_at(bytes, 0),
        download_id: u32_at(bytes, 4),
        total_bytes: u64_at(bytes, 8),
        state: BrowserOfferState::from_i32(i32_at(bytes, 16)),
        request_id: text(&bytes[20..148], "request_id")?,
        url: text(&bytes[148..2196], "url")?,
        filename: text(&bytes[2196..2708], "filename")?,
        mime: text(&bytes[2708..2836], "mime")?,
        referrer: text(&bytes[2836..4884], "referrer")?,
    })
}

pub fn decode_browser_progress(bytes: &[u8]) -> Result<BrowserProgress> {
    if bytes.len() != BROWSER_PROGRESS_SIZE {
        return Err(IpcError::Protocol(format!(
            "browser progress needs {BROWSER_PROGRESS_SIZE} bytes, got {}",
            bytes.len()
        )));
    }
    Ok(BrowserProgress {
        download_id: u32_at(bytes, 0),
        bytes_received: u64_at(bytes, 8),
        total_bytes: u64_at(bytes, 16),
        progress: f32_at(bytes, 24),
        status: text(&bytes[28..52], "progress status")?,
        error: text(&bytes[52..308], "progress error")?,
        dest_path: text(&bytes[308..1332], "destination")?,
    })
}

fn confirm_frame(
    version: u16,
    offer_id: u32,
    dest_path: &str,
    auto_filename: bool,
) -> Result<Vec<u8>> {
    if dest_path.is_empty() || dest_path.len() >= super::MAX_PATH_LEN || dest_path.contains('\0') {
        return Err(IpcError::Protocol("invalid browser destination".into()));
    }
    let mut payload = Vec::with_capacity(8 + dest_path.len());
    super::push_u32(&mut payload, offer_id);
    super::push_u32(&mut payload, dest_path.len() as u32);
    payload.extend_from_slice(dest_path.as_bytes());
    super::frame(
        if version >= 21 && auto_filename {
            MsgType::BrowserConfirmAutoV1
        } else if version >= 3 {
            MsgType::BrowserConfirmV2
        } else {
            MsgType::BrowserConfirm
        },
        payload,
    )
}

#[derive(Clone, Debug, PartialEq)]
pub enum BrowserEvent {
    Legacy(BrowserProgress),
    Rich(EventProgressV2),
    Ignored,
}

impl IpcClient {
    pub fn browser_get_offer(&mut self, offer_id: u32) -> Result<Option<BrowserOffer>> {
        self.send(&super::encode_id_command(
            MsgType::BrowserGetOffer,
            offer_id,
        ))?;
        let mut bytes = [0u8; BROWSER_OFFER_SIZE];
        self.stream.read_exact(&mut bytes)?;
        let offer = decode_browser_offer(&bytes)?;
        Ok((offer.offer_id != 0).then_some(offer))
    }

    pub fn browser_kind_info_v1(&mut self, offer_id: u32) -> Result<BrowserMediaKind> {
        if self.version < 10 {
            return Ok(BrowserMediaKind::None);
        }
        self.send(&super::encode_id_command(
            MsgType::BrowserKindInfoV1,
            offer_id,
        ))?;
        Ok(BrowserMediaKind::from_u32(super::read_u32(
            &mut self.stream,
        )?))
    }

    pub fn browser_confirm(
        &mut self,
        offer_id: u32,
        dest_path: &str,
        auto_filename: bool,
    ) -> Result<AddOutcome> {
        let version = self.version;
        self.send(&confirm_frame(version, offer_id, dest_path, auto_filename)?)?;
        if version >= 3 {
            let result = IpcResult::try_from(super::read_u32(&mut self.stream)?)?;
            let id = super::read_u32(&mut self.stream)?;
            Ok(AddOutcome { result, id })
        } else {
            let id = super::read_u32(&mut self.stream)?;
            Ok(AddOutcome {
                result: if id == 0 {
                    IpcResult::Error
                } else {
                    IpcResult::Ok
                },
                id,
            })
        }
    }

    pub fn browser_confirm_category(
        &mut self,
        offer_id: u32,
        dest_path: &str,
        selection: Option<&MediaSelection>,
        category_id: u32,
        auto_filename: bool,
        auto_directory: bool,
    ) -> Result<AddOutcome> {
        if dest_path.is_empty() || dest_path.len() >= super::MAX_PATH_LEN {
            return Err(IpcError::Protocol("invalid browser destination".into()));
        }
        let mut request = serde_json::json!({
            "offer_id": offer_id,
            "dest_path": dest_path,
            "media": selection.is_some(),
            "auto_filename": auto_filename,
            "auto_directory": auto_directory,
        });
        if let Some(selection) = selection {
            request["selection"] = serde_json::json!({
                "video": selection.video,
                "audio": selection.audio,
                "subtitle": selection.subtitle,
            });
        }
        if category_id != 0 {
            request["category_id"] = serde_json::json!(category_id);
        }
        self.send(&super::frame(
            MsgType::BrowserConfirmCategoryV1,
            request.to_string().into_bytes(),
        )?)?;
        let result = IpcResult::try_from(super::read_u32(&mut self.stream)?)?;
        let id = super::read_u32(&mut self.stream)?;
        Ok(AddOutcome { result, id })
    }

    pub fn browser_confirm_media(
        &mut self,
        offer_id: u32,
        dest_path: &str,
        selection: &MediaSelection,
    ) -> Result<AddOutcome> {
        if self.version < 20 {
            return Err(IpcError::Unsupported {
                feature: "media selection",
                required: 20,
                daemon: self.version,
            });
        }
        if dest_path.is_empty() || dest_path.len() >= super::MAX_PATH_LEN {
            return Err(IpcError::Protocol("invalid browser destination".into()));
        }
        let request = serde_json::json!({
            "offer_id": offer_id,
            "dest_path": dest_path,
            "selection": selection.json(),
        });
        let payload = serde_json::to_vec(&request)
            .map_err(|error| IpcError::Protocol(format!("media confirmation: {error}")))?;
        self.send(&super::frame(MsgType::BrowserConfirmMediaV1, payload)?)?;
        let result = IpcResult::try_from(super::read_u32(&mut self.stream)?)?;
        let id = super::read_u32(&mut self.stream)?;
        Ok(AddOutcome { result, id })
    }

    pub fn browser_dismiss(&mut self, offer_id: u32) -> Result<IpcResult> {
        self.command(&super::encode_id_command(MsgType::BrowserDismiss, offer_id))
    }

    pub fn fetch_browser_media_info(path: PathBuf, offer_id: u32) -> Result<BrowserMediaInfo> {
        Self::connect_at(path, OFFER_METADATA_TIMEOUT, None)?.browser_media_info(offer_id)
    }

    fn browser_media_info(&mut self, offer_id: u32) -> Result<BrowserMediaInfo> {
        if self.version < 20 {
            return Err(IpcError::Unsupported {
                feature: "media information",
                required: 20,
                daemon: self.version,
            });
        }
        self.send(&super::encode_id_command(
            MsgType::BrowserMediaInfoV1,
            offer_id,
        ))?;
        let value = self.read_json_reply()?;
        BrowserMediaInfo::from_json(&value)
    }

    /// Direct manifest requests use a dedicated connection. A daemon built
    /// before they were added may close it even when it advertises v25.
    pub fn connect_for_manifest() -> Result<Self> {
        Self::connect_with_timeout(OFFER_METADATA_TIMEOUT)
    }

    pub fn probe_manifest(&mut self, url: &str, options: &AddOptions) -> Result<BrowserMediaInfo> {
        self.send_manifest(MsgType::ManifestProbeV1, url, options, None)?;
        let value = self.read_json_reply()?;
        if let Some(error) = value["error"].as_str() {
            return Err(IpcError::Protocol(error.into()));
        }
        BrowserMediaInfo::from_json(&value)
    }

    pub fn add_manifest(
        &mut self,
        url: &str,
        dest_path: &str,
        options: &AddOptions,
        selection: &MediaSelection,
    ) -> Result<AddOutcome> {
        self.send_manifest(
            MsgType::AddManifestV1,
            url,
            options,
            Some((dest_path, selection)),
        )?;
        let result = IpcResult::try_from(super::read_u32(&mut self.stream)?)?;
        let id = super::read_u32(&mut self.stream)?;
        Ok(AddOutcome { result, id })
    }

    fn send_manifest(
        &mut self,
        kind: MsgType,
        url: &str,
        options: &AddOptions,
        add: Option<(&str, &MediaSelection)>,
    ) -> Result<()> {
        if self.version < 25 {
            return Err(IpcError::Unsupported {
                feature: "direct manifest track selection",
                required: 25,
                daemon: self.version,
            });
        }
        if !options.mirrors.is_empty() || url.is_empty() || url.len() >= super::MAX_URL_LEN {
            return Err(IpcError::Protocol("Enter a single manifest URL.".into()));
        }
        let mut fields = super::add_option_fields(self.version, options, add.is_some());
        fields.insert("url".into(), url.into());
        if let Some((dest_path, selection)) = add {
            if dest_path.is_empty() || dest_path.len() >= super::MAX_PATH_LEN {
                return Err(IpcError::Protocol("Invalid manifest destination.".into()));
            }
            fields.insert("dest_path".into(), dest_path.into());
            fields.insert("selection".into(), selection.json());
        }
        self.send(&super::frame(
            kind,
            Value::Object(fields).to_string().into_bytes(),
        )?)
    }

    pub fn browser_subscribe_progress(&mut self, download_id: u32) -> Result<BrowserProgress> {
        self.send(&super::encode_id_command(
            MsgType::BrowserSubscribeProgress,
            download_id,
        ))?;
        let mut bytes = [0u8; BROWSER_PROGRESS_SIZE];
        self.stream.read_exact(&mut bytes)?;
        let initial = decode_browser_progress(&bytes)?;
        if initial.download_id != download_id || initial.status == "NOT_FOUND" {
            return Err(IpcError::Protocol(format!(
                "no progress subscription for download {download_id}"
            )));
        }
        if self.version >= 2 {
            self.subscribe()?;
        }
        Ok(initial)
    }

    pub fn next_browser_event(&mut self) -> Result<BrowserEvent> {
        let (header, payload) = self.read_event_frame()?;
        match header.msg_type {
            MsgType::BrowserProgressEvent if payload.len() == BROWSER_PROGRESS_SIZE => {
                Ok(BrowserEvent::Legacy(decode_browser_progress(&payload)?))
            }
            MsgType::StatusEventV2 if payload.len() == super::PROGRESS_V2_SIZE => {
                Ok(BrowserEvent::Rich(decode_progress_v2(&payload)?))
            }
            _ => Ok(BrowserEvent::Ignored),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(unix)]
    #[test]
    fn offer_metadata_can_arrive_after_the_default_ipc_timeout() {
        use std::io::Write as _;
        use std::os::unix::net::UnixListener;

        let path = std::env::temp_dir().join(format!("cdm-offer-meta-{}.sock", std::process::id()));
        let listener = UnixListener::bind(&path).unwrap();
        let socket = path.clone();
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            std::fs::remove_file(socket).unwrap();
            let mut hello = [0; 8];
            stream.read_exact(&mut hello).unwrap();
            stream
                .write_all(&super::super::PROTOCOL_VERSION.to_ne_bytes())
                .unwrap();
            let mut request = [0; 12];
            stream.read_exact(&mut request).unwrap();
            assert_eq!(
                request.to_vec(),
                super::super::encode_id_command(MsgType::BrowserMediaInfoV1, 42)
            );
            std::thread::sleep(super::super::DEFAULT_TIMEOUT + Duration::from_millis(300));
            let reply =
                br#"{"ok":true,"offer_version":2,"status":"automatic","filename":"DM Book.pdf"}"#;
            stream.write_all(&(reply.len() as u32).to_ne_bytes())?;
            stream.write_all(reply)
        });

        let info = IpcClient::fetch_browser_media_info(path, 42);
        assert_eq!(info.unwrap().filename.as_deref(), Some("DM Book.pdf"));
        server.join().unwrap().unwrap();
    }

    #[test]
    fn raw_offer_uses_native_offsets() {
        let mut bytes = vec![0u8; BROWSER_OFFER_SIZE];
        bytes[0..4].copy_from_slice(&42u32.to_ne_bytes());
        bytes[4..8].copy_from_slice(&7u32.to_ne_bytes());
        bytes[8..16].copy_from_slice(&1234u64.to_ne_bytes());
        bytes[16..20].copy_from_slice(&1i32.to_ne_bytes());
        bytes[20..23].copy_from_slice(b"req");
        bytes[148..156].copy_from_slice(b"https://");
        bytes[2196..2204].copy_from_slice(b"file.zip");
        let offer = decode_browser_offer(&bytes).unwrap();
        assert_eq!(offer.offer_id, 42);
        assert_eq!(offer.download_id, 7);
        assert_eq!(offer.state, BrowserOfferState::Confirmed);
        assert_eq!(offer.request_id, "req");
        assert_eq!(offer.filename, "file.zip");
    }

    #[test]
    fn raw_progress_uses_native_offsets() {
        let mut bytes = vec![0u8; BROWSER_PROGRESS_SIZE];
        bytes[0..4].copy_from_slice(&9u32.to_ne_bytes());
        bytes[8..16].copy_from_slice(&50u64.to_ne_bytes());
        bytes[16..24].copy_from_slice(&100u64.to_ne_bytes());
        bytes[24..28].copy_from_slice(&0.5f32.to_ne_bytes());
        bytes[28..34].copy_from_slice(b"ACTIVE");
        bytes[308..314].copy_from_slice(b"/tmp/a");
        let progress = decode_browser_progress(&bytes).unwrap();
        assert_eq!(progress.download_id, 9);
        assert_eq!(progress.bytes_received, 50);
        assert_eq!(progress.total_bytes, 100);
        assert_eq!(progress.status, "ACTIVE");
        assert_eq!(progress.dest_path, "/tmp/a");
    }

    #[test]
    fn media_info_rejects_excess_tracks() {
        let variants = (0..33)
            .map(|index| serde_json::json!({"id": format!("v{index}.1"), "label": "720p", "supported": true}))
            .collect::<Vec<_>>();
        let value = serde_json::json!({
            "ok": true,
            "offer_version": 3,
            "status": "ready",
            "variants": variants,
            "capabilities": {}
        });
        assert!(BrowserMediaInfo::from_json(&value).is_err());
    }

    #[test]
    fn confirmation_path_is_bounded() {
        assert!(confirm_frame(20, 1, "", false).is_err());
        assert!(confirm_frame(20, 1, "/tmp/file", false).is_ok());
        assert!(confirm_frame(20, 1, &"x".repeat(super::super::MAX_PATH_LEN), false).is_err());
    }

    #[test]
    fn automatic_confirmation_requires_protocol_21() {
        for (version, automatic, expected) in [
            (20, true, MsgType::BrowserConfirmV2),
            (21, false, MsgType::BrowserConfirmV2),
            (21, true, MsgType::BrowserConfirmAutoV1),
        ] {
            let frame = confirm_frame(version, 1, "/tmp/file", automatic).unwrap();
            assert_eq!(
                super::super::decode_header(&frame[..8]).unwrap().msg_type,
                expected
            );
        }
    }
}
