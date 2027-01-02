//! Desktop address recovery dialog. Each network operation uses a dedicated
//! command connection so editing the form and dismissing it stay responsive.
use super::components::ButtonLabel as _;
use super::forms::{input_widget, new_input};
use super::{components, tokens::*};
use crate::ipc::{IpcClient, browser::RefreshOutcome};
use gpui_kit::component::{
    WindowExt as _,
    button::ButtonVariants as _,
    input::{InputState, Textarea, TextareaState},
    v_flex,
};
use gpui_kit::{Context, Entity, Render, Window, div, prelude::*, px};
use std::time::Duration;

pub(super) fn open_address_refresh<T: 'static>(
    id: u32,
    manifest: bool,
    window: &mut Window,
    cx: &mut Context<T>,
) {
    let view = cx.new(|cx| AddressForm {
        id,
        manifest,
        url: new_input(
            window,
            cx,
            "",
            if manifest {
                "https://example.com/manifest"
            } else {
                "https://example.com/file"
            },
        ),
        headers: cx.new(|cx| {
            TextareaState::new(window, cx)
                .auto_grow(1, 4)
                .placeholder("One Name: value per line")
        }),
        message: String::new(),
        browser: false,
        busy: false,
        mismatch: None,
        resumed: false,
        closed: false,
    });
    window.open_dialog(cx, move |dialog, _, _| {
        let form = view.clone();
        dialog
            .centered()
            .w(px(FORM_WIDTH))
            .title(if manifest {
                "Refresh Manifest Address"
            } else {
                "Refresh Download Address"
            })
            .child(view.clone())
            .on_close(move |_, _, cx| {
                form.update(cx, |form, cx| form.close(cx));
            })
    });
}

struct AddressForm {
    id: u32,
    manifest: bool,
    url: Entity<InputState>,
    headers: Entity<TextareaState>,
    message: String,
    browser: bool,
    busy: bool,
    // Bind restart confirmation to the exact candidate that was probed.
    mismatch: Option<(String, String)>,
    resumed: bool,
    closed: bool,
}

impl AddressForm {
    fn close(&mut self, cx: &mut Context<Self>) {
        self.closed = true;
        if self.browser {
            let id = self.id;
            self.browser = false;
            cx.background_spawn(async move {
                let _ = IpcClient::connect().and_then(|mut ipc| ipc.browser_refresh(id, "cancel"));
            })
            .detach();
        }
    }

    fn request(&mut self, action: &'static str, cx: &mut Context<Self>) {
        if self.closed {
            return;
        }
        let id = self.id;
        let restart = action == "restart";
        let (url, headers) = if restart {
            self.mismatch.clone().unwrap_or_default()
        } else {
            (
                self.url.read(cx).value().to_string(),
                self.headers.read(cx).value().to_string(),
            )
        };
        if action == "paste" && !crate::model::is_http_url(&url) {
            self.message = "Enter an HTTP or HTTPS download URL.".into();
            cx.notify();
            return;
        }
        self.browser |= action == "start";
        let browser = self.browser;
        self.busy = true;
        self.message = if action == "status" {
            "Waiting for a download in the opened browser tab…"
        } else {
            "Checking download address…"
        }
        .into();
        cx.notify();
        let candidate = (url.clone(), headers.clone());
        let request = cx.background_spawn(async move {
            let mut ipc = IpcClient::connect_with_timeout(Duration::from_secs(15))?;
            if browser {
                ipc.browser_refresh(id, action)
            } else {
                ipc.replace_address(id, &url, &headers, restart)
            }
        });
        cx.spawn(async move |view, cx| {
            let reply = request.await;
            let waiting = matches!(reply, Ok(RefreshOutcome::Waiting(_)));
            if view.update(cx, |form, cx| {
                if form.closed { return; }
                form.busy = waiting;
                form.mismatch = None;
                form.message = match reply {
                    Ok(RefreshOutcome::Waiting(source)) => {
                        if let Some(source) = source { crate::platform::open_url(&source); }
                        "Waiting for a download in the opened browser tab…".into()
                    }
                    Ok(RefreshOutcome::Resumed) => {
                        form.resumed = true;
                        form.browser = false;
                        if form.manifest {
                            "Manifest address accepted. The download will resume with its selected tracks."
                        } else {
                            "Address verified. Download queued."
                        }.into()
                    }
                    Ok(RefreshOutcome::Mismatch) => {
                        form.mismatch = Some(candidate);
                        "The size, file validator, or range support differs. Restarting discards saved segments.".into()
                    }
                    Ok(RefreshOutcome::Expired) => {
                        form.browser = false;
                        "Browser refresh is unavailable or timed out. Try again or paste a URL.".into()
                    }
                    Err(error) => { form.browser = false; format!("{error}. Retry or paste a fresh download URL.") },
                };
                cx.notify();
            }).is_ok() && waiting {
                cx.background_executor().timer(Duration::from_secs(1)).await;
                let _ = view.update(cx, |form, cx| form.request("status", cx));
            }
        }).detach();
    }
}

impl Render for AddressForm {
    fn render(&mut self, _: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let choosing = !self.busy && self.mismatch.is_none() && !self.resumed;
        v_flex()
            .gap(px(GAP))
            .when(choosing, |form| {
                form.child(
                    components::button("browser-refresh")
                        .outline()
                        .caption("Refresh via Browser")
                        .on_click(cx.listener(|form, _, _, cx| form.request("start", cx))),
                )
                .child(if self.manifest {
                    "New manifest URL"
                } else {
                    "Paste New URL"
                })
                .child(input_widget("refresh-url", &self.url))
                .child("Request headers (optional)")
                .child(
                    Textarea::new(&self.headers)
                        .aria_label("Request headers")
                        .w_full(),
                )
                .child(
                    components::button("submit-refresh")
                        .primary()
                        .caption(if self.manifest {
                            "Update and Resume"
                        } else {
                            "Verify and Resume"
                        })
                        .on_click(cx.listener(|form, _, _, cx| form.request("paste", cx))),
                )
            })
            .when(!self.message.is_empty(), |form| {
                form.child(
                    div()
                        .debug_selector(|| "refresh-feedback".into())
                        .child(self.message.clone()),
                )
            })
            .when(self.mismatch.is_some() && !self.busy, |form| {
                form.child(
                    components::button("restart-refresh")
                        .danger()
                        .caption("Restart Download from Scratch")
                        .on_click(cx.listener(|form, _, _, cx| form.request("restart", cx))),
                )
            })
            .child(
                components::button("cancel-refresh")
                    .outline()
                    .caption(if self.resumed { "Close" } else { "Cancel" })
                    .on_click(cx.listener(|form, _, window, cx| {
                        form.close(cx);
                        window.close_dialog(cx);
                    })),
            )
    }
}

#[cfg(test)]
mod tests {
    use gpui_kit::test::TestWindowExt as _;

    #[gpui_kit::test]
    fn recovery_dialog_validates_input_and_dismisses(cx: &mut gpui_kit::TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        root.update_in(cx, |_, window, cx| {
            super::open_address_refresh(7, false, window, cx)
        });
        cx.update(|window, cx| window.render_frame(cx));
        assert!(cx.debug_bounds("refresh-url").is_some());
        cx.update(|window, cx| window.click("submit-refresh", cx));
        cx.update(|window, cx| window.render_frame(cx));
        assert!(cx.debug_bounds("refresh-feedback").is_some());
        cx.simulate_keystrokes("escape");
        cx.update(|window, cx| window.render_frame(cx));
        assert!(cx.debug_bounds("refresh-url").is_none());
    }
}
