//! Standalone browser-offer utility window.

use super::components::ButtonLabel as _;
use std::cell::Cell;
use std::path::Path;
use std::rc::Rc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, mpsc};
use std::thread;
use std::time::Duration;

use gpui_kit::base::{Disableable, FocusTrapElement as _};
use gpui_kit::component::{
    ActiveTheme as _, IndexPath, Sizable as _,
    button::ButtonVariants as _,
    h_flex,
    input::{InputEvent, InputState},
    label::Label,
    progress::Progress,
    select::{SearchableVec, Select, SelectEvent, SelectState},
    v_flex,
};
use gpui_kit::{
    App, Context, Entity, FocusHandle, MouseButton, Pixels, Render, Size, Subscription,
    TestSupportExt as _, Window, div, prelude::*, px, size,
};

use crate::ipc::browser::{
    BrowserEvent, BrowserMediaInfo, BrowserMediaKind, BrowserOfferState, BrowserProgress,
    OfferTrack,
};
use crate::ipc::{IpcClient, IpcResult};
use crate::model::{TransferControl, default_download_folder};
use crate::offer::{OfferModel, OfferPhase, track_choices};

use super::components::{
    self,
    format::{bytes as format_bytes, eta as format_eta},
};
use super::forms::{self, input_widget, new_input, normalize, sync_input};
use super::tokens::*;

const RESOLVING_FILENAME: &str = "Resolving filename…";
const EVENT_POLL_INTERVAL: Duration = Duration::from_millis(120);
const RECONNECT_DELAY: Duration = Duration::from_secs(1);
const PROGRESS_DISCONNECTED: &str = "Progress connection lost; retrying.";

fn initial_review_size() -> Size<Pixels> {
    size(px(FORM_WIDTH), px(OFFER_HEIGHT))
}

struct OfferSession {
    client: IpcClient,
    model: OfferModel,
    theme: String,
}

impl OfferSession {
    fn connect(offer_id: u32) -> Result<Self, String> {
        let mut client = IpcClient::connect_with_timeout(Duration::from_millis(1500))
            .map_err(|error| error.to_string())?;
        let offer = client
            .browser_get_offer(offer_id)
            .map_err(|error| error.to_string())?
            .ok_or_else(|| "This offer has expired.".to_string())?;
        if offer.state != BrowserOfferState::Waiting {
            return Err("This offer is no longer waiting for confirmation.".into());
        }
        let media_kind = client
            .browser_kind_info_v1(offer_id)
            .map_err(|error| error.to_string())?;
        let media_pending = client.version() >= 20
            && matches!(media_kind, BrowserMediaKind::Hls | BrowserMediaKind::Dash);
        let mut default_folder = default_download_folder();
        let mut theme = "system".to_string();
        if let Ok(response) = client.config_get()
            && let Ok((_version, settings)) = crate::config::parse_config_response(&response)
        {
            if !settings.default_directory.is_empty() {
                default_folder = settings.default_directory;
            }
            theme = settings.theme;
        }
        if let Err(error) = std::fs::create_dir_all(&default_folder) {
            tracing::warn!("could not create default download folder: {error}");
        }
        let mut model = OfferModel::new(offer, media_kind, None, default_folder);
        model.media_pending = media_pending;
        if let Ok(categories) = client.categories() {
            model.categories = categories
                .iter()
                .map(crate::model::Category::from_record)
                .collect();
        }
        Ok(Self {
            model,
            client,
            theme,
        })
    }
}

enum OfferEvent {
    Initial(BrowserProgress),
    Legacy(BrowserProgress),
    Rich(crate::ipc::EventProgressV2),
    Disconnected,
    RefreshFinished(std::result::Result<IpcResult, String>),
    MediaInfo(std::result::Result<BrowserMediaInfo, String>),
}

pub struct OfferView {
    model: OfferModel,
    client: Option<IpcClient>,
    live: bool,
    interacted: bool,
    validation_attempted: bool,
    dialog_focus: FocusHandle,
    browse_focus: FocusHandle,
    filename: Entity<InputState>,
    folder: Entity<InputState>,
    category: Entity<SelectState<SearchableVec<String>>>,
    video: Entity<SelectState<SearchableVec<String>>>,
    audio: Entity<SelectState<SearchableVec<String>>>,
    subtitle: Entity<SelectState<SearchableVec<String>>>,
    events: mpsc::Receiver<OfferEvent>,
    sender: mpsc::Sender<OfferEvent>,
    stop: Arc<AtomicBool>,
    selects_dirty: bool,
    cancel_pending: bool,
    _subscriptions: Vec<Subscription>,
}

impl OfferView {
    fn new(session: OfferSession, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let theme = crate::theme::ThemeId::from_text(&session.theme);
        super::theme_bridge::apply(
            theme,
            super::theme_bridge::appearance_is_dark(window.appearance()),
            cx,
        );
        if theme == crate::theme::ThemeId::System {
            cx.observe_window_appearance(window, move |_, window, cx| {
                super::theme_bridge::apply(
                    theme,
                    super::theme_bridge::appearance_is_dark(window.appearance()),
                    cx,
                );
                cx.notify();
            })
            .detach();
        }
        let view = Self::with_model(session.model, Some(session.client), true, window, cx);
        if view.model.media_pending {
            view.start_media_info();
        }
        view
    }

    #[cfg(test)]
    fn mock(model: OfferModel, window: &mut Window, cx: &mut Context<Self>) -> Self {
        Self::with_model(model, None, false, window, cx)
    }

    fn with_model(
        model: OfferModel,
        client: Option<IpcClient>,
        live: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let placeholder = if model.resolving_filename() {
            RESOLVING_FILENAME
        } else {
            "file.zip"
        };
        let filename = new_input(window, cx, &model.filename, placeholder);
        let folder = new_input(window, cx, &model.folder, "/home/user/Downloads");
        let category =
            super::dialogs::category_choices(&model.categories, model.category_id, window, cx);
        let tracks = model.media_info.as_ref();
        let video_tracks = tracks.map(|info| info.variants.as_slice()).unwrap_or(&[]);
        let audio_tracks = tracks.map(|info| info.audio.as_slice()).unwrap_or(&[]);
        let subtitle_tracks = tracks.map(|info| info.subtitles.as_slice()).unwrap_or(&[]);
        let video = Self::new_select(
            &track_choices(video_tracks, None),
            &model.selection.video,
            window,
            cx,
        );
        let audio = Self::new_select(
            &track_choices(audio_tracks, Some("Default audio")),
            &model.selection.audio,
            window,
            cx,
        );
        let subtitle = Self::new_select(
            &track_choices(subtitle_tracks, Some("No subtitles")),
            &model.selection.subtitle,
            window,
            cx,
        );
        let (sender, events) = mpsc::channel();
        let stop = Arc::new(AtomicBool::new(false));
        let mut subscriptions = Vec::new();
        subscriptions.push(cx.subscribe_in(
            &filename,
            window,
            |this, input, event: &InputEvent, window, cx| match event {
                InputEvent::Change => {
                    let value = normalize(false, 511, &input.read(cx).value());
                    if value != input.read(cx).value() {
                        input.update(cx, |state, cx| state.set_value(value.clone(), window, cx));
                    }
                    this.model.edit_filename(value);
                    this.interacted = true;
                    cx.notify();
                }
                InputEvent::PressEnter { .. } => this.confirm_from_input(window, cx),
                _ => {}
            },
        ));
        subscriptions.push(cx.subscribe_in(
            &folder,
            window,
            |this, input, event: &InputEvent, window, cx| match event {
                InputEvent::Change => {
                    let value = normalize(false, 1023, &input.read(cx).value());
                    if value != input.read(cx).value() {
                        input.update(cx, |state, cx| state.set_value(value.clone(), window, cx));
                    }
                    this.model.folder_explicit |= this.model.folder != value;
                    this.model.folder = value;
                    this.interacted = true;
                    cx.notify();
                }
                InputEvent::PressEnter { .. } => this.confirm_from_input(window, cx),
                _ => {}
            },
        ));
        subscriptions.push(cx.subscribe(
            &video,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if matches!(event, SelectEvent::Confirm(Some(_))) {
                    this.model.selection.video = this.selected_track_id(OfferTrackKind::Video, cx);
                    cx.notify();
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &audio,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if matches!(event, SelectEvent::Confirm(Some(_))) {
                    this.model.selection.audio = this.selected_track_id(OfferTrackKind::Audio, cx);
                    cx.notify();
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &subtitle,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if matches!(event, SelectEvent::Confirm(Some(_))) {
                    this.model.selection.subtitle =
                        this.selected_track_id(OfferTrackKind::Subtitle, cx);
                    cx.notify();
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &category,
            |this, select, event: &SelectEvent<SearchableVec<String>>, cx| {
                if matches!(event, SelectEvent::Confirm(Some(_))) {
                    this.model.category_id = super::dialogs::category_choice_id(
                        &this.model.categories,
                        select.read(cx).selected_index(cx),
                    );
                    cx.notify();
                }
            },
        ));
        let view = Self {
            model,
            client,
            live,
            interacted: false,
            validation_attempted: false,
            dialog_focus: cx.focus_handle(),
            browse_focus: cx.focus_handle(),
            filename,
            folder,
            category,
            video,
            audio,
            subtitle,
            events,
            sender,
            stop,
            selects_dirty: false,
            cancel_pending: false,
            _subscriptions: subscriptions,
        };
        view.dialog_focus.focus(window, cx);
        view.start_sync(cx);
        view
    }

    fn new_select(
        tracks: &[OfferTrack],
        selected_id: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Entity<SelectState<SearchableVec<String>>> {
        let selected = tracks
            .iter()
            .position(|track| track.id == selected_id)
            .unwrap_or(0);
        let labels = tracks
            .iter()
            .map(|track| track.label.clone())
            .collect::<Vec<_>>();
        cx.new(|cx| {
            SelectState::new(
                SearchableVec::new(labels),
                Some(IndexPath::new(selected)),
                window,
                cx,
            )
        })
    }

    fn start_media_info(&self) {
        let Some(client) = self.client.as_ref().filter(|client| client.version() >= 20) else {
            return;
        };
        let path = client.path().clone();
        let offer_id = self.model.offer.offer_id;
        let sender = self.sender.clone();
        let spawned = thread::Builder::new()
            .name("cdm-offer-media-info".into())
            .spawn(move || {
                let result = IpcClient::fetch_browser_media_info(path, offer_id)
                    .map_err(|error| error.to_string());
                let _ = sender.send(OfferEvent::MediaInfo(result));
            });
        if spawned.is_err() {
            let _ = self.sender.send(OfferEvent::MediaInfo(Err(
                "Could not start media discovery.".into(),
            )));
        }
    }

    fn start_sync(&self, cx: &mut Context<Self>) {
        cx.spawn(async move |this, cx| {
            loop {
                cx.background_executor().timer(EVENT_POLL_INTERVAL).await;
                if this
                    .update(cx, |this, cx| {
                        this.pump_events();
                        cx.notify();
                    })
                    .is_err()
                {
                    break;
                }
            }
        })
        .detach();
    }

    fn pump_events(&mut self) {
        while let Ok(event) = self.events.try_recv() {
            match event {
                OfferEvent::Initial(progress) => {
                    self.model.apply_progress_snapshot(progress);
                    if self.model.error.as_deref() == Some(PROGRESS_DISCONNECTED) {
                        self.model.error = None;
                    }
                }
                OfferEvent::Legacy(progress) => {
                    self.model.apply_legacy_progress(progress);
                }
                OfferEvent::Rich(progress) => {
                    self.model.apply_rich_progress(progress);
                }
                OfferEvent::Disconnected => {
                    if !self.model.is_done() && !self.model.is_stopped() && !self.cancel_pending {
                        self.model.error = Some(PROGRESS_DISCONNECTED.into());
                    }
                }
                OfferEvent::MediaInfo(result) => {
                    let media_pending = std::mem::take(&mut self.model.media_pending);
                    self.selects_dirty = true;
                    match result {
                        Ok(info) => self.model.apply_media_info(info),
                        Err(_) if media_pending => {
                            self.model.media_failed = true;
                            self.model.error = Some(
                                "Could not determine this offer's media options. Close and retry."
                                    .into(),
                            );
                        }
                        Err(_) => {}
                    }
                }
                OfferEvent::RefreshFinished(result) => {
                    self.model.submitting = false;
                    self.model.error = match result {
                        Ok(result) if result.is_ok() => {
                            Some("URL refreshed. Resume from the main window.".into())
                        }
                        _ => Some(
                            "Could not refresh the URL. Re-offer the media and try again.".into(),
                        ),
                    };
                }
            }
        }
    }

    fn sync_selects(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if !self.selects_dirty {
            return;
        }
        self.selects_dirty = false;
        for kind in [
            OfferTrackKind::Video,
            OfferTrackKind::Audio,
            OfferTrackKind::Subtitle,
        ] {
            let tracks = self.tracks(kind);
            let automatic = match kind {
                OfferTrackKind::Video => None,
                OfferTrackKind::Audio => Some("Default audio"),
                OfferTrackKind::Subtitle => Some("No subtitles"),
            };
            let choices = track_choices(tracks, automatic);
            let selected_id = match kind {
                OfferTrackKind::Video => &self.model.selection.video,
                OfferTrackKind::Audio => &self.model.selection.audio,
                OfferTrackKind::Subtitle => &self.model.selection.subtitle,
            };
            let selected = choices
                .iter()
                .position(|track| track.id == *selected_id)
                .unwrap_or(0);
            let labels = choices
                .iter()
                .map(|track| track.label.clone())
                .collect::<Vec<_>>();
            let select = match kind {
                OfferTrackKind::Video => &self.video,
                OfferTrackKind::Audio => &self.audio,
                OfferTrackKind::Subtitle => &self.subtitle,
            };
            select.update(cx, |state, cx| {
                state.set_items(SearchableVec::new(labels), window, cx);
                state.set_selected_index(Some(IndexPath::new(selected)), window, cx);
            });
        }
    }

    fn tracks(&self, kind: OfferTrackKind) -> &[OfferTrack] {
        let Some(info) = self.model.media_info.as_ref() else {
            return &[];
        };
        match kind {
            OfferTrackKind::Video => &info.variants,
            OfferTrackKind::Audio => &info.audio,
            OfferTrackKind::Subtitle => &info.subtitles,
        }
    }

    fn selected_track_id(&self, kind: OfferTrackKind, cx: &App) -> String {
        let select = match kind {
            OfferTrackKind::Video => &self.video,
            OfferTrackKind::Audio => &self.audio,
            OfferTrackKind::Subtitle => &self.subtitle,
        };
        let row = select
            .read(cx)
            .selected_index(cx)
            .map(|index| index.row)
            .unwrap_or(0);
        let offset = usize::from(!matches!(kind, OfferTrackKind::Video));
        let Some(track_row) = row.checked_sub(offset) else {
            return String::new();
        };
        self.tracks(kind)
            .iter()
            .filter(|track| track.supported)
            .nth(track_row)
            .map(|track| track.id.clone())
            .unwrap_or_default()
    }

    fn confirm_from_input(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.interacted && self.model.validate().is_ok() {
            self.confirm(window, cx);
        }
    }

    fn confirm(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.model.phase != OfferPhase::Review || self.model.submitting {
            return;
        }
        self.validation_attempted = true;
        if self.model.media_pending || self.model.media_failed {
            return;
        }
        let destination = match self.model.validate() {
            Ok(path) => path,
            Err(_) => {
                let input = if offer_folder_error(&self.model.folder).is_some() {
                    &self.folder
                } else {
                    &self.filename
                };
                input.update(cx, |input, cx| input.focus(window, cx));
                cx.notify();
                return;
            }
        };
        self.model.submitting = true;
        self.model.error = None;
        let offer_id = self.model.offer.offer_id;
        let selection = self.model.selection.clone();
        let outcome = if self.live {
            let Some(client) = self.client.as_mut() else {
                self.model.submitting = false;
                self.model.error = Some("Could not reach the daemon.".into());
                cx.notify();
                return;
            };
            let result = super::commands::confirm_browser_offer(
                client,
                &self.model,
                &destination,
                &selection,
            );
            match result {
                Ok(outcome) => outcome,
                Err(error) => {
                    self.model.submitting = false;
                    self.model.error = Some(error.to_string());
                    cx.notify();
                    return;
                }
            }
        } else {
            crate::ipc::AddOutcome {
                result: IpcResult::Ok,
                id: 1,
            }
        };
        let result = (outcome.result, outcome.id);
        if self.model.confirm_started(outcome, destination) {
            self.model.progress.download_id = self.model.download_id;
            self.model.progress.status = "QUEUED".into();
            if self.live {
                self.start_progress(self.model.download_id);
            }
        } else {
            tracing::warn!(
                offer_id,
                result = result.0.as_str(),
                download_id = result.1,
                "browser offer confirmation failed"
            );
        }
        cx.notify();
    }

    fn start_progress(&self, download_id: u32) {
        let sender = self.sender.clone();
        let stop = self.stop.clone();
        let _ = thread::Builder::new()
            .name("cdm-offer-progress".into())
            .spawn(move || progress_loop(download_id, sender, stop));
    }

    fn dismiss(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.model.should_dismiss_on_close()
            && let Some(client) = self.client.as_mut()
        {
            let _ = client.browser_dismiss(self.model.offer.offer_id);
        }
        self.model.offer.offer_id = 0; // Prevent a duplicate WM-close dismissal.
        window.remove_window();
        cx.notify();
    }

    fn cancel_download(&mut self, cx: &mut Context<Self>) {
        if !self.live || self.cancel_pending {
            return;
        }
        self.cancel_pending = true;
        self.model.error = None;
        cx.notify();
        let id = self.model.download_id;
        let request = cx.background_spawn(async move {
            crate::daemon::control_download(id, TransferControl::Cancel)
        });
        cx.spawn(async move |view, cx| {
            if !request.await.is_ok_and(|reply| reply.is_ok()) {
                let _ = view.update(cx, |this, cx| {
                    this.cancel_pending = false;
                    if !this.model.is_done() && !this.model.is_stopped() {
                        this.model.error = Some(TransferControl::Cancel.failure_message().into());
                    }
                    cx.notify();
                });
            }
        })
        .detach();
    }

    fn refresh_url(&mut self, cx: &mut Context<Self>) {
        if self.model.submitting {
            return;
        }
        self.model.submitting = true;
        self.model.error = None;
        let download_id = self.model.download_id;
        let sender = self.sender.clone();
        let spawned = thread::Builder::new()
            .name("cdm-offer-refresh".into())
            .spawn(move || {
                let result = IpcClient::connect()
                    .map_err(|error| error.to_string())
                    .and_then(|mut client| {
                        client
                            .refresh_url(download_id)
                            .map_err(|error| error.to_string())
                    });
                let _ = sender.send(OfferEvent::RefreshFinished(result));
            });
        if spawned.is_err() {
            self.model.submitting = false;
            self.model.error = Some("Could not start the refresh operation.".into());
        }
        cx.notify();
    }

    fn pick_folder(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let view = cx.entity();
        forms::pick_folder(
            "Choose download folder",
            self.browse_focus.clone(),
            window,
            cx,
            move |path, _, cx| {
                if let Some(path) = path {
                    view.update(cx, |this, cx| {
                        this.model.folder = path;
                        this.model.folder_explicit = true;
                        this.interacted = true;
                        cx.notify();
                    });
                }
            },
        );
    }

    fn open_destination(&mut self, folder: bool, cx: &mut Context<Self>) {
        let Some(path) = self.model.completed_destination().map(str::to_owned) else {
            return;
        };
        self.model.error = None;
        if folder {
            let reveal =
                cx.background_spawn(
                    async move { crate::platform::reveal_download(Path::new(&path)) },
                );
            cx.spawn(async move |view, cx| {
                if !reveal.await {
                    let _ = view.update(cx, |this, cx| {
                        this.model.error = Some("Could not show the downloaded file.".into());
                        cx.notify();
                    });
                }
            })
            .detach();
        } else if !crate::platform::open_path(&path) {
            self.model.error = Some("Could not open the downloaded file.".into());
        }
        cx.notify();
    }

    fn render_form(
        &mut self,
        width: Pixels,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> gpui_kit::Div {
        self.sync_selects(window, cx);
        sync_input(&self.filename, &self.model.filename, window, cx);
        sync_input(&self.folder, &self.model.folder, window, cx);
        let muted = cx.theme().muted_foreground;
        let path_error = if self.validation_attempted {
            self.model.destination_input().err()
        } else {
            None
        };
        let folder_error = if self.validation_attempted {
            offer_folder_error(&self.model.folder)
        } else {
            None
        };
        let name_error = path_error.as_deref().filter(|_| folder_error.is_none());
        let browse = components::button("offer-browse")
            .outline()
            .caption("Browse")
            .track_focus(&self.browse_focus)
            .on_click(cx.listener(|this, _, window, cx| this.pick_folder(window, cx)));
        let mut body = div()
            .flex()
            .flex_col()
            .gap(px(INSET))
            .child(
                Text::Help
                    .style(Label::new(self.model.offer.url.clone()).id("offer-download-url"))
                    .w_full()
                    .min_w_0()
                    .truncate()
                    .text_color(muted),
            )
            .child(components::field(
                "Save to",
                forms::destination_controls(
                    input_widget("offer-folder", &self.folder),
                    browse,
                    width < px(STACK_BROWSE_AT),
                ),
                folder_error.as_deref(),
                cx,
            ))
            .when(!self.model.categories.is_empty(), |form| {
                form.child(components::field(
                    "Category",
                    Select::new(&self.category)
                        .id("offer-category")
                        .accessibility_label("Category")
                        .w_full(),
                    None,
                    cx,
                ))
            })
            .child(components::field(
                "File name",
                div()
                    .debug_selector(|| "offer-filename".to_string())
                    .w_full()
                    .child(
                        components::input("offer-filename", &self.filename)
                            .w_full()
                            .disabled(!self.model.filename_editable()),
                    ),
                name_error,
                cx,
            ));
        for (kind, id, label, select) in [
            (
                OfferTrackKind::Video,
                "offer-video",
                "Video quality",
                &self.video,
            ),
            (
                OfferTrackKind::Audio,
                "offer-audio",
                "Audio track",
                &self.audio,
            ),
            (
                OfferTrackKind::Subtitle,
                "offer-subtitle",
                "Subtitles",
                &self.subtitle,
            ),
        ] {
            if self.tracks(kind).iter().any(|track| track.supported) {
                body = body.child(components::field(
                    label,
                    components::select(id, label, select, cx),
                    None,
                    cx,
                ));
            }
        }
        if self.model.offer.total_bytes > 0 {
            body = body.child(Text::Help.style(div()).text_color(muted).child(format!(
                "File size · {}",
                format_bytes(self.model.offer.total_bytes)
            )));
        }
        if let Some(error) = self.model.error.clone() {
            body = body.child(
                Text::Help
                    .style(div())
                    .text_color(cx.theme().danger)
                    .child(error),
            );
        }
        body
    }

    fn render_transfer(&mut self, draggable: bool, cx: &mut Context<Self>) -> impl IntoElement {
        let muted = cx.theme().muted_foreground;
        let canceled = self.model.is_canceled();
        let received = self.model.bytes_received();
        let total = self.model.total_bytes();
        let fraction = self.model.progress_fraction();
        let percent = fraction.map(|fraction| fraction * 100.0);
        let amount = if total > 0 {
            format!(
                "{} of {} ({:.0}%)",
                format_bytes(received),
                format_bytes(total),
                percent.unwrap_or_default()
            )
        } else {
            format!("{} downloaded", format_bytes(received))
        };
        let transferring = crate::model::Status::parse(self.model.status())
            == crate::model::Status::Active
            && !self.cancel_pending
            && !self.model.is_finishing();
        let connecting = transferring && received == 0;
        let title = if self.model.is_done() {
            "Download complete"
        } else if canceled {
            "Download canceled"
        } else if self.cancel_pending && !self.model.is_stopped() {
            TransferControl::Cancel.pending_label()
        } else if self.model.is_finishing() {
            "Finishing file"
        } else if self.model.is_stopped() {
            "Download stopped"
        } else if connecting {
            "Connecting…"
        } else if crate::model::Status::parse(self.model.status()) == crate::model::Status::Queued {
            "Queued"
        } else {
            "Downloading"
        };
        let speed = self.model.speed_bps();
        let remaining = transferring
            .then(|| self.model.active_eta_seconds())
            .flatten()
            .map_or_else(|| super::components::format::UNAVAILABLE.into(), format_eta);
        let fill = if self.model.is_done() {
            cx.theme().success
        } else {
            cx.theme().primary
        };
        let mut body = v_flex()
            .w_full()
            .gap(px(INSET))
            .child(offer_heading(
                Text::Title.style(Label::new(title).id("offer-transfer-title")),
                draggable,
            ))
            .when(self.model.duplicate && !canceled, |this| {
                this.child(
                    Text::Help
                        .style(Label::new(format!(
                            "Already downloading · ID {}",
                            self.model.download_id
                        )))
                        .text_color(cx.theme().info),
                )
            })
            .child(
                Label::new(if self.model.resolving_filename() {
                    RESOLVING_FILENAME.to_string()
                } else {
                    self.model.filename.clone()
                })
                .w_full(),
            )
            .when(!canceled, |this| {
                this.when(!connecting, |this| {
                    this.child(
                        Text::Help
                            .style(Label::new(amount).id("offer-transfer-amount"))
                            .text_color(muted),
                    )
                })
                .child(if connecting || (percent.is_none() && transferring) {
                    div()
                        .id("offer-indeterminate-progress")
                        .test_support()
                        .child(
                            Progress::new("offer-progress-activity")
                                .accessibility_label("Download activity")
                                .loading(true)
                                .color(fill)
                                .with_size(px(TRACK)),
                        )
                        .into_any_element()
                } else {
                    components::progress_track(
                        "offer-progress",
                        if total == 0 && !self.model.is_done() {
                            "Estimated download progress"
                        } else {
                            "Download progress"
                        },
                        percent,
                        fill,
                        cx,
                    )
                    .test_support()
                    .into_any_element()
                })
            })
            .when(!connecting, |this| {
                this.child(
                    h_flex()
                        .gap(px(REGION))
                        .flex_wrap()
                        .when(transferring, |this| {
                            this.child(
                                Text::Help
                                    .style(Label::new(format!("Speed · {}/s", format_bytes(speed))))
                                    .text_color(muted),
                            )
                        })
                        .child(
                            Text::Help
                                .style(
                                    Label::new(format!("Time remaining · {remaining}"))
                                        .id("offer-eta"),
                                )
                                .text_color(muted),
                        ),
                )
            });
        if !canceled
            && let Some(error) = self
                .model
                .daemon_error()
                .map(str::to_string)
                .or_else(|| self.model.error.clone())
        {
            body = body.child(
                Text::Help
                    .style(Label::new(error))
                    .text_color(cx.theme().danger),
            );
        }
        let mut actions = h_flex().w_full().justify_end().gap(px(GAP));
        if self.model.completed_destination().is_some() {
            actions = actions
                .child(
                    components::button("offer-open-file")
                        .caption("Open file")
                        .primary()
                        .on_click(cx.listener(|this, _, _, cx| this.open_destination(false, cx))),
                )
                .child(
                    components::button("offer-open-folder")
                        .caption("Open folder")
                        .on_click(cx.listener(|this, _, _, cx| this.open_destination(true, cx))),
                );
        } else if self.model.is_failed() {
            actions = actions.child(
                components::button("offer-refresh")
                    .caption("Refresh URL")
                    .loading(self.model.submitting)
                    .on_click(cx.listener(|this, _, _, cx| this.refresh_url(cx))),
            );
        } else if !canceled && !self.model.is_done() {
            actions = actions.child(
                components::button("offer-cancel-download")
                    .caption("Cancel download")
                    .loading(self.cancel_pending)
                    .on_click(cx.listener(|this, _, _, cx| this.cancel_download(cx))),
            );
        }
        body.child(
            actions.child(
                components::button("offer-close")
                    .caption("Close")
                    .on_click(cx.listener(|this, _, window, cx| this.dismiss(window, cx))),
            ),
        )
    }
}

impl Render for OfferView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let fits_window = crate::platform::can_fit_browser_offer(window);
        let draggable = crate::platform::draws_browser_offer_titlebar(window);
        let frame = gpui_kit::component::window_paddings(window);
        let width = window.viewport_size().width - frame.left - frame.right;
        let surface = cx.theme().table;
        let foreground = cx.theme().foreground;
        let review = self.model.phase == OfferPhase::Review;
        let (body, title, footer) = if review {
            let body = self.render_form(width, window, cx).into_any_element();
            let title = div()
                .flex()
                .items_center()
                .flex_shrink_0()
                .child(offer_heading(
                    Text::Title.style(div()).child("Download with CDM"),
                    draggable,
                ))
                .when(draggable, |title| {
                    title.child(
                        components::icon_target(
                            "offer-close",
                            gpui_kit::assets::IconName::X,
                            "Close",
                            true,
                        )
                        .on_click(cx.listener(|this, _, window, cx| this.dismiss(window, cx))),
                    )
                });
            let footer = forms::download_footer(
                components::button("offer-cancel")
                    .outline()
                    .caption("Cancel")
                    .on_click(cx.listener(|this, _, window, cx| this.dismiss(window, cx))),
                components::button("offer-download")
                    .primary()
                    .caption("Download")
                    .loading(self.model.submitting || self.model.media_pending)
                    .disabled(self.model.media_failed)
                    .on_click(cx.listener(|this, _, window, cx| this.confirm(window, cx))),
            );
            (body, Some(title), Some(footer))
        } else {
            (
                self.render_transfer(draggable, cx).into_any_element(),
                None,
                None,
            )
        };
        // GPUI Kit adds a one-pixel border inside each client shadow inset.
        let frame_border = if draggable { 2. * STROKE } else { 0. };
        let review_chrome = if review {
            let header_height = if draggable { INLINE } else { TITLE_LINE_HEIGHT };
            header_height + CONTROL + 2. * INSET
        } else {
            0.
        };
        let fixed_height =
            frame.top + frame.bottom + px(2. * FORM_INSET + frame_border + review_chrome);
        Text::Body
            .style(div())
            .id("offer-panel")
            .debug_selector(|| "offer-panel".into())
            .size_full()
            .flex()
            .flex_col()
            .gap(px(INSET))
            .p(px(FORM_INSET))
            .bg(surface)
            .text_color(foreground)
            .focus_trap("offer-focus", &self.dialog_focus)
            .key_context(super::actions::ROOT_CONTEXT)
            .on_action(
                cx.listener(|this, _: &super::actions::Escape, window, cx| {
                    this.dismiss(window, cx)
                }),
            )
            .children(title)
            .child(
                div()
                    .id("offer-scroll")
                    .flex_1()
                    .min_h_0()
                    .overflow_y_scroll()
                    .child(div().w_full().child(body).on_children_prepainted(
                        move |children, window, cx| {
                            if !fits_window {
                                return;
                            }
                            let available = crate::platform::browser_offer_available_height(
                                window,
                                cx,
                                WORK_AREA_FRACTION,
                            );
                            let height = (children[0].size.height + fixed_height)
                                .ceil()
                                .max(px(if review { FORM_HEIGHT_MIN } else { 0. }))
                                .min(available);
                            if (height - window.viewport_size().height).abs() > px(STROKE) {
                                window.defer(cx, move |window, _| {
                                    if crate::platform::can_fit_browser_offer(window) {
                                        window.resize(size(window.viewport_size().width, height));
                                    }
                                });
                            }
                        },
                    )),
            )
            .children(footer)
    }
}

fn offer_heading(title: impl IntoElement, draggable: bool) -> gpui_kit::Div {
    div().child(title).when(draggable, |heading| {
        heading
            .flex_1()
            .on_mouse_down(MouseButton::Left, |_, window, cx| {
                cx.stop_propagation();
                window.start_window_move();
            })
    })
}

fn offer_folder_error(folder: &str) -> Option<String> {
    if folder.trim().is_empty() {
        Some("Choose a destination folder.".into())
    } else {
        crate::platform::validate_download_path(Path::new(folder)).err()
    }
}

impl Drop for OfferView {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
    }
}

#[derive(Clone, Copy)]
enum OfferTrackKind {
    Video,
    Audio,
    Subtitle,
}

fn progress_loop(download_id: u32, sender: mpsc::Sender<OfferEvent>, stop: Arc<AtomicBool>) {
    let mut disconnected = false;
    while !stop.load(Ordering::Relaxed) {
        let connected = IpcClient::connect_listener_until(stop.clone()).and_then(|mut client| {
            let initial = client.browser_subscribe_progress(download_id)?;
            Ok((client, initial))
        });
        let Ok((mut client, initial)) = connected else {
            if stop.load(Ordering::Relaxed)
                || (!disconnected && sender.send(OfferEvent::Disconnected).is_err())
            {
                return;
            }
            disconnected = true;
            thread::sleep(RECONNECT_DELAY);
            continue;
        };
        let terminal = matches!(initial.status.as_str(), "DONE" | "CANCELED");
        if stop.load(Ordering::Relaxed)
            || sender.send(OfferEvent::Initial(initial)).is_err()
            || terminal
        {
            return;
        }
        loop {
            if stop.load(Ordering::Relaxed) {
                return;
            }
            match client.next_browser_event() {
                Ok(BrowserEvent::Legacy(progress)) if progress.download_id == download_id => {
                    let terminal = matches!(progress.status.as_str(), "DONE" | "CANCELED");
                    if sender.send(OfferEvent::Legacy(progress)).is_err() || terminal {
                        return;
                    }
                }
                Ok(BrowserEvent::Rich(progress)) if progress.download_id == download_id => {
                    if sender.send(OfferEvent::Rich(progress)).is_err() {
                        return;
                    }
                }
                Ok(_) => {}
                Err(_) => break,
            }
        }
        if stop.load(Ordering::Relaxed) || sender.send(OfferEvent::Disconnected).is_err() {
            return;
        }
        disconnected = true;
        thread::sleep(RECONNECT_DELAY);
    }
}

pub fn run(offer_id: u32) -> Result<(), String> {
    let session = OfferSession::connect(offer_id)?;
    let open_error = Rc::new(Cell::new(None));
    let startup_error = Rc::clone(&open_error);
    gpui_kit::application()
        .with_assets(gpui_kit::assets::AllAssets)
        .run(move |cx| {
            gpui_kit::init(cx);
            cx.set_text_rendering_mode(gpui_kit::TextRenderingMode::Grayscale);
            super::load_fonts(cx);
            super::actions::init(cx);
            let opened = gpui_kit::open_window(
                crate::platform::browser_offer_window_options(
                    cx,
                    initial_review_size(),
                    px(SECTION),
                ),
                cx,
                |window, cx| {
                    let view = cx.new(|cx| OfferView::new(session, window, cx));
                    let close_view = view.clone();
                    window.on_window_should_close(cx, move |_window, cx| {
                        close_view.update(cx, |this, _cx| {
                            if this.model.should_dismiss_on_close() {
                                if let Some(client) = this.client.as_mut() {
                                    let _ = client.browser_dismiss(this.model.offer.offer_id);
                                }
                                this.model.offer.offer_id = 0;
                            }
                        });
                        true
                    });
                    view
                },
            );
            let result = opened.and_then(|(handle, _)| {
                handle.update(cx, |_, window, _| {
                    // GPUI runs next-frame callbacks before drawing that frame.
                    window.on_next_frame(|window, _| {
                        window.refresh();
                        window.on_next_frame(|_, _| crate::platform::report_browser_ready());
                    });
                })
            });
            match result {
                Ok(()) => cx.activate(true),
                Err(error) => {
                    startup_error.set(Some(error.to_string()));
                    cx.quit();
                }
            }
        });
    open_error.take().map_or(Ok(()), Err)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ipc::browser::{BrowserMediaInfo, BrowserOffer};
    use gpui_kit::test::TestWindowExt as _;
    use gpui_kit::{TestAppContext, VisualTestContext};

    fn fixture() -> OfferModel {
        OfferModel::new(
            BrowserOffer {
                offer_id: 7,
                url: "https://example.invalid/master.m3u8".into(),
                filename: "master.m3u8".into(),
                total_bytes: 1024,
                ..BrowserOffer::default()
            },
            BrowserMediaKind::Hls,
            Some(BrowserMediaInfo {
                offer_version: 3,
                status: "ready".into(),
                variants: vec![
                    OfferTrack {
                        id: "v0.100".into(),
                        label: "720p".into(),
                        height: 720,
                        supported: true,
                        ..OfferTrack::default()
                    },
                    OfferTrack {
                        id: "v1.200".into(),
                        label: "1080p".into(),
                        height: 1080,
                        supported: true,
                        ..OfferTrack::default()
                    },
                ],
                ..BrowserMediaInfo::default()
            }),
            crate::platform::test_download_directory().into(),
        )
    }

    fn add_window(cx: &mut TestAppContext) -> (Entity<OfferView>, &mut VisualTestContext) {
        add_window_with_resize(cx, false)
    }

    fn add_window_with_resize(
        cx: &mut TestAppContext,
        is_resizable: bool,
    ) -> (Entity<OfferView>, &mut VisualTestContext) {
        cx.update(gpui_kit::init);
        let (handle, view) = cx.update(|cx| {
            gpui_kit::open_window(
                gpui_kit::WindowOptions {
                    is_resizable,
                    ..Default::default()
                },
                cx,
                |window, cx| cx.new(|cx| OfferView::mock(fixture(), window, cx)),
            )
            .expect("open offer test window")
        });
        (view, VisualTestContext::from_window(handle, cx).into_mut())
    }

    fn draw(cx: &mut VisualTestContext) {
        cx.update(|window, cx| window.render_frame(cx));
    }

    #[gpui_kit::test]
    fn native_decorations_hide_the_review_close_button(cx: &mut TestAppContext) {
        let (_, cx) = add_window(cx);
        cx.simulate_window_decorations_change(cx.windows()[0], gpui_kit::Decorations::Server);
        draw(cx);
        cx.update(|window, _| {
            assert!(window.try_find("offer-close").is_none());
            assert!(window.find("offer-cancel").visible());
        });
    }

    #[gpui_kit::test]
    fn client_decorations_show_review_close_only_in_the_compact_offer(cx: &mut TestAppContext) {
        for is_resizable in [false, true] {
            let shows_close =
                !is_resizable && crate::platform::supports_negotiated_client_decorations();
            let (view, cx) = add_window_with_resize(cx, is_resizable);
            cx.simulate_window_decorations_change(
                cx.windows().last().copied().unwrap(),
                gpui_kit::Decorations::Client {
                    tiling: gpui_kit::Tiling::default(),
                },
            );
            draw(cx);
            cx.update(|window, cx| {
                let close = window.try_find("offer-close");
                assert_eq!(close.is_some_and(|close| close.visible()), shows_close);
                window.click(
                    if shows_close {
                        "offer-close"
                    } else {
                        "offer-cancel"
                    },
                    cx,
                );
            });
            view.read_with(cx, |view, _| assert_eq!(view.model.offer.offer_id, 0));
        }
    }

    #[gpui_kit::test]
    fn escape_dismisses_the_offer(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        cx.update(|_, cx| super::super::actions::init(cx));
        draw(cx);
        cx.simulate_keystrokes("escape");
        view.read_with(cx, |view, _| assert_eq!(view.model.offer.offer_id, 0));
    }

    #[gpui_kit::test]
    fn window_regression_tiled_offer_fills_its_viewport(cx: &mut TestAppContext) {
        let (view, cx) = add_window_with_resize(cx, true);
        let tiled = size(px(960.), px(720.));
        cx.simulate_resize(tiled);
        draw(cx);
        let panel = cx.debug_bounds("offer-panel").unwrap();
        assert_eq!(panel.origin, gpui_kit::point(px(0.), px(0.)));
        assert_eq!(panel.size, tiled);
        let url_size = cx.update(|window, _| window.find("offer-download-url").bounds().size);
        view.update(cx, |view, cx| {
            view.model.offer.url =
                format!("https://example.invalid/download?id={}", "a".repeat(1500));
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(window.find("offer-download-url").bounds().size, url_size);
        });
    }

    #[gpui_kit::test]
    fn offer_height_follows_state_and_wrapped_text(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        cx.update(|_, cx| {
            super::super::theme_bridge::apply(crate::theme::ThemeId::Light, false, cx);
        });
        view.update(cx, |view, cx| {
            view.model.media_kind = BrowserMediaKind::Video;
            cx.notify();
        });
        cx.simulate_resize(size(px(FORM_WIDTH), px(OFFER_HEIGHT)));
        let draw_fitted = |cx: &mut VisualTestContext| {
            draw(cx);
            // The test backend records the requested size. Simulate the OS resize event.
            let requested = cx.update(|window, _| window.bounds().size);
            cx.simulate_resize(requested);
            draw(cx);
        };
        draw_fitted(cx);
        let review_height = cx.update(|window, _| {
            let height = window.viewport_size().height;
            let button_bottom = window.find("offer-download").bounds().bottom();
            assert!(
                button_bottom + px(FORM_INSET) <= height + px(STROKE),
                "height {height:?}, button bottom {button_bottom:?}"
            );
            height
        });

        cx.update(|window, cx| window.click("offer-download", cx));
        view.read_with(cx, |view, _| {
            assert_eq!(
                view.model.phase,
                OfferPhase::Progress,
                "{:?}",
                view.model.error
            );
        });
        draw_fitted(cx);
        let progress_height = cx.update(|window, _| {
            let height = window.viewport_size().height;
            let button_bottom = window.find("offer-close").bounds().bottom();
            assert!(
                button_bottom + px(FORM_INSET) <= height + px(STROKE),
                "height {height:?}, button bottom {button_bottom:?}"
            );
            height
        });
        eprintln!("Offer client heights: review {review_height:?}, progress {progress_height:?}");
        assert!(progress_height < review_height);

        view.update(cx, |view, cx| {
            view.model.filename = format!("{}.mp4", "unbroken".repeat(36));
            view.model.error = Some("The download encountered an error. ".repeat(10));
            cx.notify();
        });
        draw_fitted(cx);
        cx.update(|window, _| {
            let height = window.viewport_size().height;
            let button_bottom = window.find("offer-close").bounds().bottom();
            assert!(height >= progress_height + window.rem_size() * 4.);
            assert!(
                button_bottom + px(FORM_INSET) <= height + px(STROKE),
                "height {height:?}, button bottom {button_bottom:?}"
            );
        });
    }

    #[gpui_kit::test]
    fn long_download_url_keeps_the_same_space_as_a_short_url(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        draw(cx);
        let short_bounds = cx.update(|window, _| {
            let url = window.find("offer-download-url");
            assert_eq!(url.value(), Some("https://example.invalid/master.m3u8"));
            url.bounds()
        });

        let long = format!(
            "https://example.invalid/file?signature={}",
            "abcdefgh01234567".repeat(96)
        );
        view.update(cx, |view, cx| {
            view.model.offer.url = long.clone();
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            let url = window.find("offer-download-url");
            assert_eq!(url.bounds().size, short_bounds.size);
            assert_eq!(url.value(), Some(long.as_str()));
        });
        cx.update(|window, cx| window.click("offer-download-url", cx));
        cx.simulate_input("modified");
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(
                window.find("offer-download-url").value(),
                Some(long.as_str())
            );
        });
    }

    #[gpui_kit::test]
    fn reconnected_snapshot_replaces_stale_telemetry(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, _| {
            view.model.download_id = 1;
            view.model.error = Some(PROGRESS_DISCONNECTED.into());
            view.model.apply_rich_progress(crate::ipc::EventProgressV2 {
                download_id: 1,
                status: "Downloading".into(),
                ..Default::default()
            });
            view.sender
                .send(OfferEvent::Initial(BrowserProgress {
                    download_id: 1,
                    status: "ACTIVE".into(),
                    bytes_received: 500,
                    total_bytes: 1000,
                    dest_path: Path::new(&view.model.folder)
                        .join("DM Book.pdf")
                        .to_string_lossy()
                        .into_owned(),
                    ..Default::default()
                }))
                .unwrap();
            view.pump_events();
            assert_eq!(view.model.bytes_received(), 500);
            assert_eq!(view.model.total_bytes(), 1000);
            assert_eq!(view.model.filename, "DM Book.pdf");
            assert!(view.model.error.is_none());
        });
    }

    #[gpui_kit::test]
    fn editing_and_enter_confirms_through_the_offer_state(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        draw(cx);
        let folder = cx.debug_bounds("offer-folder").unwrap();
        cx.update(|window, _| {
            assert!(window.try_find("offer-advanced").is_none());
            let filename = window.find("offer-filename").bounds();
            assert_eq!(filename.left(), folder.left());
        });
        draw(cx);
        cx.update(|window, cx| window.click("offer-filename", cx));
        cx.simulate_keystrokes("ctrl-a");
        cx.simulate_input("selected.ts");
        view.read_with(cx, |view, _| assert_eq!(view.model.filename, "selected.ts"));
        cx.simulate_keystrokes("enter");
        view.read_with(cx, |view, _| {
            assert_eq!(view.model.phase, OfferPhase::Progress);
            assert_eq!(
                Path::new(&view.model.destination),
                Path::new(&view.model.folder).join("selected.ts")
            );
        });
        draw(cx);
        assert!(
            cx.update(|window, _| window.find("offer-close").bounds())
                .size
                .width
                > px(0.)
        );
    }

    #[gpui_kit::test]
    fn drive_offer_filename_is_disabled(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            let mut offer = view.model.offer.clone();
            offer.url = "https://drive.usercontent.google.com/download?id=fixture".into();
            view.model = OfferModel::new(
                offer,
                BrowserMediaKind::None,
                None,
                view.model.folder.clone(),
            );
            view.model.apply_suggested_filename("DM Book.pdf");
            cx.notify();
        });
        draw(cx);
        cx.update(|window, cx| window.click("offer-filename", cx));
        cx.simulate_keystrokes("ctrl-a x");
        view.read_with(cx, |view, cx| {
            assert_eq!(view.filename.read(cx).value(), "DM Book.pdf");
            assert_eq!(view.model.filename, "DM Book.pdf");
            assert!(view.model.auto_filename());
        });
    }

    #[gpui_kit::test]
    fn generic_browser_filename_stays_hidden_until_server_names_it(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            let mut offer = view.model.offer.clone();
            offer.filename = "download".into();
            view.model = OfferModel::new(
                offer,
                BrowserMediaKind::None,
                None,
                view.model.folder.clone(),
            );
            cx.notify();
        });
        draw(cx);
        view.read_with(cx, |view, cx| {
            assert!(view.model.resolving_filename());
            assert!(view.filename.read(cx).value().is_empty());
            assert!(view.model.validate().unwrap().ends_with("download"));
        });
        view.update(cx, |view, cx| {
            view.model.download_id = 1;
            view.model.phase = OfferPhase::Progress;
            view.model.apply_legacy_progress(BrowserProgress {
                download_id: 1,
                dest_path: view.model.folder.clone() + "/download(1)",
                ..Default::default()
            });
            assert!(view.model.resolving_filename());
            view.model.apply_legacy_progress(BrowserProgress {
                download_id: 1,
                dest_path: view.model.folder.clone() + "/DM Book(4).pdf",
                ..Default::default()
            });
            assert_eq!(view.model.filename, "DM Book(4).pdf");
            cx.notify();
        });
    }

    #[gpui_kit::test]
    fn browser_filename_suggestions_preserve_popup_edits(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            view.model.media_kind = BrowserMediaKind::None;
            view.model.apply_suggested_filename("file-name.png");
            cx.notify();
        });
        draw(cx);
        view.read_with(cx, |view, cx| {
            assert_eq!(view.filename.read(cx).value(), "file-name.png");
            assert!(view.model.auto_filename());
        });
        cx.update(|window, cx| window.click("offer-filename", cx));
        cx.simulate_keystrokes("ctrl-a");
        cx.simulate_input("my-name.png");
        view.update(cx, |view, cx| {
            view.model.apply_suggested_filename("late-probe.png");
            assert_eq!(view.model.filename, "my-name.png");
            assert!(!view.model.auto_filename());
            cx.notify();
        });
    }

    #[gpui_kit::test]
    fn select_confirm_maps_to_the_stable_track_id(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            let mut info = view.model.media_info.clone().unwrap();
            info.selection.video = "v0.100".into();
            info.mp4_output = true;
            let mut duplicate = info.variants[1].clone();
            duplicate.id = "v2.300".into();
            duplicate.bandwidth = 1;
            info.variants.push(duplicate);
            view.sender.send(OfferEvent::MediaInfo(Ok(info))).unwrap();
            view.pump_events();
            cx.notify();
        });
        draw(cx);
        view.read_with(cx, |view, _| {
            assert_eq!(view.model.selection.video, "v0.100");
            assert_eq!(view.model.filename, "master.mp4");
            assert_eq!(view.tracks(OfferTrackKind::Video).len(), 2);
        });
        view.update_in(cx, |view, window, cx| {
            view.video.update(cx, |state, cx| {
                state.set_selected_index(Some(IndexPath::new(0)), window, cx);
                cx.emit(SelectEvent::Confirm(Some("1080p".to_string())));
            });
        });
        view.read_with(cx, |view, _| {
            assert_eq!(view.model.selection.video, "v1.200")
        });
    }

    #[gpui_kit::test]
    fn cancel_dismisses_only_the_unconfirmed_offer(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        draw(cx);
        cx.update(|window, cx| window.click("offer-cancel", cx));
        view.read_with(cx, |view, _| assert_eq!(view.model.offer.offer_id, 0));
    }

    #[gpui_kit::test]
    fn canceled_download_shows_close_without_progress_or_refresh(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            view.model.download_id = 1;
            view.model.phase = OfferPhase::Progress;
            view.model.apply_rich_progress(crate::ipc::EventProgressV2 {
                download_id: 1,
                status: "Downloading".into(),
                progress: -1.0,
                ..Default::default()
            });
            cx.notify();
        });
        draw(cx);
        cx.update(|window, cx| {
            assert!(window.find("offer-indeterminate-progress").visible());
            window.click("offer-cancel-download", cx);
        });
        view.update(cx, |view, cx| {
            view.sender
                .send(OfferEvent::Legacy(BrowserProgress {
                    download_id: 1,
                    status: "CANCELED".into(),
                    ..BrowserProgress::default()
                }))
                .unwrap();
            view.pump_events();
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(
                window.find("offer-transfer-title").value(),
                Some("Download canceled")
            );
            assert!(window.find("offer-close").visible());
            for id in [
                "offer-progress",
                "offer-indeterminate-progress",
                "offer-cancel-download",
                "offer-refresh",
                "offer-open-folder",
            ] {
                assert!(window.try_find(id).is_none(), "{id} is still visible");
            }
        });
    }

    #[gpui_kit::test]
    fn browser_offer_keeps_eta_visible_through_transfer_states(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, cx| {
            view.model.download_id = 1;
            view.model.phase = OfferPhase::Progress;
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(window.find("offer-eta").value(), Some("Time remaining · —"));
        });
        view.update(cx, |view, cx| {
            view.model.progress.status = "ACTIVE".into();
            view.model.offer.total_bytes = 1000;
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(
                window.find("offer-transfer-title").value(),
                Some("Connecting…")
            );
            assert!(window.find("offer-indeterminate-progress").visible());
        });
        view.update(cx, |view, cx| {
            view.model.offer.total_bytes = 0;
            view.model.apply_rich_progress(crate::ipc::EventProgressV2 {
                download_id: 1,
                status: "Downloading".into(),
                bytes_received: 400,
                speed_bps: 200,
                eta_seconds: crate::model::UNKNOWN_ETA,
                progress: -1.0,
                ..Default::default()
            });
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(window.find("offer-eta").value(), Some("Time remaining · —"));
            assert!(window.find("offer-indeterminate-progress").visible());
        });
        view.update(cx, |view, cx| {
            view.model.rich_progress.as_mut().unwrap().total_bytes = 1000;
            view.model.rich_progress.as_mut().unwrap().progress = 0.0;
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(
                window.find("offer-eta").value(),
                Some("Time remaining · 3s")
            );
            assert_eq!(
                window.find("offer-transfer-amount").value(),
                Some("400 B of 1.0 KB (40%)")
            );
        });
        view.update(cx, |view, cx| {
            view.model.offer.total_bytes = 0;
            view.sender
                .send(OfferEvent::Rich(crate::ipc::EventProgressV2 {
                    download_id: 1,
                    status: "Downloading".into(),
                    bytes_received: 500,
                    speed_bps: 250,
                    eta_seconds: 2,
                    progress: 0.5,
                    ..Default::default()
                }))
                .unwrap();
            view.pump_events();
            assert_eq!(view.model.total_bytes(), 0);
            assert_eq!(view.model.progress_fraction(), Some(0.5));
            view.model.rich_progress.as_mut().unwrap().progress = -1.0;
            assert_eq!(view.model.progress_fraction(), Some(0.5));
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            let progress = window.find("offer-progress");
            assert!(progress.visible());
            assert!(progress.bounds().size.width > px(100.0));
            assert_eq!(
                window.find("offer-transfer-amount").value(),
                Some("500 B downloaded")
            );
            assert!(window.try_find("offer-indeterminate-progress").is_none());
            assert_eq!(
                window.find("offer-eta").value(),
                Some("Time remaining · 2s")
            );
        });
        view.update(cx, |view, cx| {
            view.model.apply_legacy_progress(BrowserProgress {
                download_id: 1,
                status: "FINISHING".into(),
                ..Default::default()
            });
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| {
            assert_eq!(
                window.find("offer-transfer-title").value(),
                Some("Finishing file")
            );
            assert_eq!(window.find("offer-eta").value(), Some("Time remaining · —"));
        });
    }

    #[gpui_kit::test]
    fn open_actions_wait_for_completed_destination(cx: &mut TestAppContext) {
        let (view, cx) = add_window(cx);
        view.update(cx, |view, _| {
            view.model.download_id = 1;
            view.model.phase = OfferPhase::Progress;
            view.model.progress.status = "FINISHING".into();
            view.model.progress.total_bytes = 100;
            view.model.progress.bytes_received = 100;
            view.model.progress.progress = 1.0;
        });
        draw(cx);
        cx.update(|window, _| assert!(window.try_find("offer-open-folder").is_none()));
        view.update(cx, |view, cx| {
            view.model.apply_rich_progress(crate::ipc::EventProgressV2 {
                download_id: 1,
                status: "Done".into(),
                progress: 1.0,
                ..Default::default()
            });
            cx.notify();
        });
        draw(cx);
        cx.update(|window, _| assert!(window.try_find("offer-open-folder").is_none()));
        view.update(cx, |view, cx| {
            view.model.apply_legacy_progress(BrowserProgress {
                download_id: 1,
                status: "DONE".into(),
                progress: 1.0,
                dest_path: "/tmp/final-file.ts".into(),
                ..Default::default()
            });
            assert_eq!(
                view.model.completed_destination(),
                Some("/tmp/final-file.ts")
            );
            cx.notify();
        });
        draw(cx);
        assert!(
            cx.update(|window, _| window.find("offer-open-file").bounds())
                .size
                .width
                > px(0.)
        );
        assert!(
            cx.update(|window, _| window.find("offer-open-folder").bounds())
                .size
                .width
                > px(0.)
        );
    }
}
