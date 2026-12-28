//! Shared form-field helpers for the GPUI Kit dialogs.
//!
//! Every text field is a component `Input`; this module owns only the small
//! product rules the C buffers enforced (row capacities and the numeric-only
//! filter) plus the stable debug selectors the UI tests use.

use gpui_kit::component::input::InputState;
use gpui_kit::{Context, Div, Entity, Window, div, prelude::*};

/// Component text input with a stable debug selector for UI tests.
pub(super) fn input_widget(id: &'static str, state: &Entity<InputState>) -> Div {
    div()
        .debug_selector(move || id.to_string())
        .w_full()
        .child(super::components::input(id, state).w_full())
}

/// Create a single-line component input seeded with `value`.
pub(super) fn new_input<T>(
    window: &mut Window,
    cx: &mut Context<T>,
    value: &str,
    placeholder: &str,
) -> Entity<InputState> {
    cx.new(|cx| {
        InputState::new(window, cx)
            .default_value(value.to_string())
            .placeholder(placeholder.to_string())
    })
}

/// Keep an input equal to the model value without emitting a change event.
///
/// Text fields mirror every user change into the model, so this only performs
/// work when the model was changed elsewhere, such as a folder picker or a
/// config reload.
pub(super) fn sync_input<T>(
    input: &Entity<InputState>,
    value: &str,
    window: &mut Window,
    cx: &mut Context<T>,
) {
    if input.read(cx).value() != value {
        let value = value.to_string();
        input.update(cx, |state, cx| state.set_value(value, window, cx));
    }
}

/// Enforce the C buffer capacities and the numeric field filter after a
/// component input change; return the value the model should keep.
pub(super) fn normalize(numeric: bool, capacity: usize, value: &str) -> String {
    let value = if numeric {
        value.chars().filter(char::is_ascii_digit).collect()
    } else {
        value.to_string()
    };
    truncate_utf8(value, capacity)
}

/// Clamp to a byte budget without splitting a UTF-8 code point.
fn truncate_utf8(text: String, max_bytes: usize) -> String {
    if text.len() <= max_bytes {
        return text;
    }
    let mut end = max_bytes;
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    text[..end].to_string()
}

pub(super) fn destination_controls(
    path: impl IntoElement,
    browse: impl IntoElement,
    stacked: bool,
) -> Div {
    div()
        .flex()
        .w_full()
        .gap(gpui_kit::px(super::tokens::GAP))
        .when(stacked, |row| row.flex_col().items_start())
        .when(!stacked, |row| row.items_center())
        .child(div().w_full().flex_1().min_w_0().child(path))
        .child(browse)
}

pub(super) fn pick_folder(
    prompt: &'static str,
    focus: gpui_kit::FocusHandle,
    window: &mut Window,
    cx: &mut gpui_kit::App,
    complete: impl FnOnce(Option<String>, &mut Window, &mut gpui_kit::App) + 'static,
) {
    let receiver = cx.prompt_for_paths(gpui_kit::PathPromptOptions {
        files: false,
        directories: true,
        multiple: false,
        prompt: Some(prompt.into()),
    });
    window
        .spawn(cx, async move |cx| {
            let choice = receiver
                .await
                .ok()
                .and_then(Result::ok)
                .flatten()
                .and_then(|paths| paths.into_iter().next())
                .and_then(|path| path.into_os_string().into_string().ok());
            let _ = cx.update(|window, cx| {
                focus.focus(window, cx);
                complete(choice, window, cx);
            });
        })
        .detach();
}

pub(super) fn download_fields(
    url: impl IntoElement,
    destination: impl IntoElement,
    url_error: Option<&str>,
    destination_error: Option<&str>,
    cx: &gpui_kit::App,
) -> Div {
    use super::{components, tokens::*};
    div()
        .flex()
        .flex_col()
        .gap(gpui_kit::px(INSET))
        .child(components::field("URL", url, url_error, cx))
        .child(components::field(
            "Save to",
            destination,
            destination_error,
            cx,
        ))
}

pub(super) fn download_footer(cancel: impl IntoElement, download: impl IntoElement) -> Div {
    use super::tokens::*;
    div()
        .flex()
        .justify_end()
        .items_center()
        .flex_shrink_0()
        .gap(gpui_kit::px(GAP))
        .child(cancel)
        .child(download)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn numeric_filter_keeps_digits_only() {
        assert_eq!(normalize(true, 16, "1a2b3"), "123");
        assert_eq!(
            normalize(false, 64, "https://example.com/a.zip"),
            "https://example.com/a.zip"
        );
    }

    #[test]
    fn capacity_clamps_without_splitting_utf8() {
        assert_eq!(normalize(false, 4, "añb😀"), "añb");
        assert_eq!(normalize(false, 3, "añb"), "añ");
    }
}
