//! Fixed-choice selects with product typography and geometry.

use gpui_kit::assets::IconName;
use gpui_kit::base::{
    Align, DeferredPopover, ElementExt as _, GlobalState, POPUP_PRIORITY, Positioner,
    Select as BaseSelect,
    actions::{SelectDown, SelectUp},
};
use gpui_kit::component::{ActiveTheme as _, Icon};
use gpui_kit::{
    Bounds, Context, EventEmitter, FocusHandle, Pixels, Render, Role, Subscription, TextRun,
    Window, deferred, div, font, prelude::*, px,
};

use crate::ui::tokens::*;

pub(in crate::ui) struct ChoiceChanged(pub(in crate::ui) &'static str);

impl EventEmitter<ChoiceChanged> for ChoiceSelect {}

pub(in crate::ui) struct ChoiceSelect {
    id: &'static str,
    label: &'static str,
    options: Vec<&'static str>,
    selected: usize,
    cursor: usize,
    focus: FocusHandle,
    bounds: Bounds<Pixels>,
    popup: Option<DeferredPopover>,
    _blur: Subscription,
}

impl ChoiceSelect {
    pub(in crate::ui) fn new(
        id: &'static str,
        label: &'static str,
        options: Vec<&'static str>,
        selected: usize,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        assert!(selected < options.len());
        let focus = cx.focus_handle();
        let blur = cx.on_blur(&focus, window, |this, _, cx| this.set_open(false, cx));
        Self {
            id,
            label,
            options,
            selected,
            cursor: selected,
            focus,
            bounds: Bounds::default(),
            popup: None,
            _blur: blur,
        }
    }

    fn set_open(&mut self, open: bool, cx: &mut Context<Self>) {
        if open != self.popup.is_some() {
            self.popup = open.then(|| GlobalState::register_deferred_popover(cx));
            self.cursor = self.selected;
            cx.notify();
        }
    }

    pub(in crate::ui) fn sync_selected(&mut self, label: &str, cx: &mut Context<Self>) {
        let selected = self
            .options
            .iter()
            .position(|&option| option == label)
            .unwrap_or(0);
        if self.selected != selected {
            self.selected = selected;
            self.cursor = selected;
            cx.notify();
        }
    }

    fn confirm(&mut self, index: usize, window: &mut Window, cx: &mut Context<Self>) {
        self.selected = index;
        self.set_open(false, cx);
        self.focus.focus(window, cx);
        cx.emit(ChoiceChanged(self.options[index]));
    }

    fn popup(&self, window: &Window, cx: &mut Context<Self>) -> impl IntoElement {
        let theme = cx.theme();
        let (surface, foreground, edge) = (theme.popover, theme.popover_foreground, theme.border);
        let (hover, selected, muted) = (theme.list_hover, theme.selection, theme.muted_foreground);
        let bounds = self.bounds;
        let longest_label = self
            .options
            .iter()
            .map(|&option| {
                window
                    .text_system()
                    .shape_line(
                        option.into(),
                        px(BODY_SIZE),
                        &[TextRun {
                            len: option.len(),
                            font: font(FONT_FAMILY),
                            color: foreground,
                            background_color: None,
                            underline: None,
                            strikethrough: None,
                        }],
                        None,
                    )
                    .width
            })
            .max()
            .unwrap_or_default();
        let width = (longest_label + px(2. * (INSET + STROKE) + LABEL_GAP + ICON_SMALL))
            .ceil()
            .max(px(SETTINGS_SELECT))
            .min(window.viewport_size().width - px(GAP * 2.))
            .max(bounds.size.width);

        deferred(
            Positioner::side(bounds)
                .align(Align::Start)
                .margin(px(GAP))
                .offset(px(LABEL_GAP))
                .occlude()
                .child(
                    div()
                        .id("options")
                        .debug_selector({
                            let id = self.id;
                            move || format!("{id}-options")
                        })
                        .role(Role::ListBox)
                        .aria_label(self.label)
                        .w(width)
                        .bg(surface)
                        .border(px(STROKE))
                        .border_color(edge)
                        .rounded(px(OVERLAY_RADIUS))
                        .overflow_hidden()
                        .on_mouse_down_out(cx.listener(
                            move |this, event: &gpui_kit::MouseDownEvent, _, cx| {
                                if !bounds.contains(&event.position) {
                                    this.set_open(false, cx);
                                }
                            },
                        ))
                        .children(self.options.iter().enumerate().map(|(index, &option)| {
                            let checked = index == self.selected;
                            Text::Body
                                .style(div())
                                .id(option)
                                .debug_selector(move || option.to_owned())
                                .role(Role::ListBoxOption)
                                .aria_label(option)
                                .aria_selected(checked)
                                .h(px(CONTROL))
                                .px(px(INSET))
                                .flex()
                                .items_center()
                                .justify_between()
                                .gap(px(LABEL_GAP))
                                .text_color(foreground)
                                .when(index == self.cursor, |row| row.aria_active_descendant())
                                .when(index == self.cursor && !checked, |row| row.bg(hover))
                                .when(checked, |row| row.bg(selected))
                                .hover(|row| row.bg(hover))
                                .child(div().whitespace_nowrap().child(option))
                                .when(checked, |row| {
                                    row.child(
                                        Icon::new(IconName::Check)
                                            .size(px(ICON_SMALL))
                                            .text_color(muted),
                                    )
                                })
                                .on_click(cx.listener(move |this, _, window, cx| {
                                    this.confirm(index, window, cx);
                                }))
                        })),
                ),
        )
        .with_priority(POPUP_PRIORITY)
    }
}

impl Render for ChoiceSelect {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let open = self.popup.is_some();
        let focus = &self.focus;
        let theme = cx.theme();
        let (surface, foreground, muted) =
            (theme.popover, theme.foreground, theme.muted_foreground);
        let edge = if open || focus.is_focused(window) {
            theme.ring
        } else {
            theme.input
        };
        let id = self.id;
        let option = self.options[self.selected];
        let state = cx.entity().downgrade();
        let trigger = Text::Body
            .style(div())
            .id("trigger")
            .flex()
            .items_center()
            .justify_between()
            .gap(px(LABEL_GAP))
            .size_full()
            .px(px(INSET))
            .rounded(px(CONTROL_RADIUS))
            .border(px(STROKE))
            .border_color(edge)
            .bg(surface)
            .text_color(foreground)
            .on_prepaint({
                let state = state.clone();
                move |bounds, window, cx| {
                    _ = state.update(cx, |this, _| {
                        if this.bounds != bounds {
                            this.bounds = bounds;
                            if this.popup.is_some() {
                                window.request_animation_frame();
                            }
                        }
                    });
                }
            })
            .on_click(cx.listener(|this, _, window, cx| {
                cx.stop_propagation();
                this.focus.focus(window, cx);
                this.set_open(this.popup.is_none(), cx);
            }))
            .child(div().min_w_0().truncate().child(option))
            .child(
                Icon::new(IconName::ChevronDown)
                    .size(px(ICON))
                    .flex_shrink_0()
                    .text_color(muted),
            );
        div()
            .debug_selector(move || id.to_owned())
            .w_full()
            .max_w(px(SETTINGS_SELECT))
            .h(px(CONTROL))
            .when(open, |outer| {
                outer
                    .on_action(cx.listener(|this, _: &SelectDown, _, cx| {
                        this.cursor = (this.cursor + 1) % this.options.len();
                        cx.notify();
                    }))
                    .on_action(cx.listener(|this, _: &SelectUp, _, cx| {
                        this.cursor = (this.cursor + this.options.len() - 1) % this.options.len();
                        cx.notify();
                    }))
            })
            .child(
                BaseSelect::new(id)
                    .size_full()
                    .open(open)
                    .focus_handle(focus)
                    .accessibility_label(self.label)
                    .accessibility_value(option)
                    .on_open_change({
                        let state = state.clone();
                        move |open, _, cx| {
                            _ = state.update(cx, |this, cx| this.set_open(open, cx));
                        }
                    })
                    .on_confirm(move |window, cx| {
                        _ = state.update(cx, |this, cx| this.confirm(this.cursor, window, cx));
                    })
                    .child(trigger)
                    .when(open, |select| select.child(self.popup(window, cx))),
            )
    }
}
