//! Buttons, text fields and focus treatment shared between workspace views.

use gpui_kit::assets::IconName;
use gpui_kit::component::{
    ActiveTheme as _, Icon, Sizable as _,
    button::{Button, ButtonVariants as _},
    input::{Input, InputState, Textarea, TextareaState},
    select::{SearchableVec, Select, SelectState},
};
use gpui_kit::{App, Div, ElementId, Entity, Role, SharedString, div, prelude::*, px};

use crate::ui::tokens::*;

pub(in crate::ui) trait ButtonLabel {
    fn caption(self, label: impl Into<SharedString>) -> Self;
}

impl ButtonLabel for Button {
    fn caption(self, label: impl Into<SharedString>) -> Self {
        let label = label.into();
        self.accessibility_label(label.clone())
            .child(Text::Action.style(div()).child(label))
    }
}

pub(in crate::ui) fn button(id: impl Into<ElementId>) -> Button {
    Text::Action.style(
        Button::new(id)
            .with_size(px(CONTROL))
            .h(px(CONTROL))
            .px(px(INSET))
            .rounded(px(CONTROL_RADIUS)),
    )
}

pub(in crate::ui) fn icon_target(
    id: impl Into<ElementId>,
    icon: IconName,
    label: impl Into<SharedString>,
    inline: bool,
) -> Button {
    let label = label.into();
    let edge = px(if inline { INLINE } else { CONTROL });
    Button::new(id)
        .ghost()
        .with_size(edge)
        .size(edge)
        .rounded(px(CONTROL_RADIUS))
        .icon(Icon::new(icon).size(px(ICON)))
        .accessibility_label(label.clone())
        .tooltip(label)
}

pub(in crate::ui) fn disclosure(
    id: impl Into<ElementId>,
    label: impl Into<SharedString>,
    expanded: bool,
) -> Button {
    button(id)
        .ghost()
        .self_start()
        .justify_start()
        .h(px(INLINE))
        .pl_0()
        .pr(px(GAP))
        .child(
            Icon::new(if expanded {
                IconName::ChevronDown
            } else {
                IconName::ChevronRight
            })
            .size(px(ICON_SMALL)),
        )
        .caption(label)
        .aria_expanded(expanded)
}

pub(in crate::ui) fn motion_fraction(
    id: impl Into<gpui_kit::base::TransitionId>,
    visible: bool,
    duration: std::time::Duration,
    window: &mut gpui_kit::Window,
    cx: &mut App,
) -> f32 {
    gpui_kit::base::transition(
        id,
        if visible { 1. } else { 0. },
        gpui_kit::base::Transition::new(duration),
        window,
        cx,
    )
}

pub(in crate::ui) fn input(id: impl Into<ElementId>, state: &Entity<InputState>) -> Input {
    text_input_style(Styled::h(Input::new(state).id(id), px(CONTROL)).px(px(GAP)))
}

pub(in crate::ui) fn textarea(state: &Entity<TextareaState>) -> Textarea {
    text_input_style(Textarea::new(state))
}

fn text_input_style<T: Styled>(input: T) -> T {
    // Input and Textarea share GPUI Kit's border, radius, and focus ring.
    Text::Body.style(input.bg(gpui_kit::transparent_black()))
}

pub(in crate::ui) fn select(
    id: impl Into<ElementId>,
    label: impl Into<SharedString>,
    state: &Entity<SelectState<SearchableVec<String>>>,
    cx: &App,
) -> Select<SearchableVec<String>> {
    // GPUI Kit also derives popup font size from with_size, so keep its
    // named default and set the trigger's pixel geometry independently.
    Text::Body.style(
        Select::new(state)
            .id(id)
            .accessibility_label(label)
            .w_full()
            .h(px(CONTROL))
            .px(px(INSET))
            .py_0()
            .bg(cx.theme().popover)
            .rounded(px(CONTROL_RADIUS)),
    )
}

pub(in crate::ui) fn focus_ring<T: Styled>(element: T, cx: &App, visible: bool) -> T {
    element.border(px(FOCUS_STROKE)).border_color(if visible {
        cx.theme().ring
    } else {
        gpui_kit::transparent_black()
    })
}

pub(in crate::ui) fn field(
    label: &str,
    input: impl IntoElement,
    error: Option<&str>,
    cx: &App,
) -> Div {
    let label = label.to_owned();
    div()
        .flex()
        .flex_col()
        .gap(px(LABEL_GAP))
        .child(Text::Action.style(div()).child(label))
        .child(
            div()
                .relative()
                .child(input)
                .when(error.is_some(), |element| {
                    element.child(
                        div()
                            .absolute()
                            .inset_0()
                            .rounded(px(CONTROL_RADIUS))
                            .border(px(STROKE))
                            .border_color(cx.theme().danger),
                    )
                }),
        )
        .when_some(error, |element, error| {
            element.child(
                Text::Help
                    .style(div())
                    .id("field-error")
                    .role(Role::Alert)
                    .aria_label(error.to_owned())
                    .text_color(cx.theme().danger)
                    .child(error.to_owned()),
            )
        })
}
