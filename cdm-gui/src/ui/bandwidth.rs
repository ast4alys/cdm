//! Shared speed limit form for Settings and New download.

use gpui_kit::component::{
    ActiveTheme as _, IndexPath,
    checkbox::Checkbox,
    h_flex,
    input::{InputEvent, InputState},
    label::Label,
    select::{SearchableVec, Select, SelectEvent, SelectState},
    switch::Switch,
    v_flex,
};
use gpui_kit::{Context, Entity, Render, Subscription, WeakEntity, Window, div, prelude::*, px};

use crate::model::bandwidth::{BandwidthLimit, SpeedUnit};

use super::RootView;
use super::forms::{new_input, sync_input};
use super::{components, tokens::*};

#[derive(Clone, Copy)]
pub(super) enum Scope {
    Global,
    Download,
    Job,
}

impl Scope {
    fn draft(self, root: &RootView) -> &BandwidthLimit {
        match self {
            Self::Global => &root.settings.max_speed,
            Self::Job => &root.model.downloads.dialogs.job_speed,
            Self::Download => &root.model.downloads.dialogs.add.speed_limit,
        }
    }

    fn draft_mut(self, root: &mut RootView) -> &mut BandwidthLimit {
        match self {
            Self::Global => &mut root.settings.max_speed,
            Self::Job => &mut root.model.downloads.dialogs.job_speed,
            Self::Download => &mut root.model.downloads.dialogs.add.speed_limit,
        }
    }

    fn max_speed(self) -> u64 {
        match self {
            Self::Job => i64::MAX as u64,
            _ => crate::model::bandwidth::MAX_SPEED_LIMIT,
        }
    }

    fn hint(self, enabled: bool) -> &'static str {
        match (self, enabled) {
            (Self::Job, _) => "Set to 0 for unlimited. Caps this download within the global limit.",
            (Self::Global, false) => "Unlimited (uses full available bandwidth)",
            (Self::Global, true) => "Applies across all active downloads.",
            (Self::Download, _) => "The overall speed limit still applies.",
        }
    }
}

pub(super) struct BandwidthControl {
    root: WeakEntity<RootView>,
    scope: Scope,
    amount: Entity<InputState>,
    unit: Entity<SelectState<SearchableVec<String>>>,
    _subscriptions: [Subscription; 3],
}

impl BandwidthControl {
    pub(super) fn new(
        root: &Entity<RootView>,
        scope: Scope,
        draft: &BandwidthLimit,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let amount = new_input(window, cx, &draft.amount, "1.5");
        let unit = cx.new(|cx| {
            SelectState::new(
                SearchableVec::new(SpeedUnit::ALL.map(|unit| unit.label().to_string()).to_vec()),
                Some(IndexPath::new(draft.unit.index())),
                window,
                cx,
            )
        });
        let amount_subscription = cx.subscribe_in(
            &amount,
            window,
            |this, input, event, window, cx| match event {
                InputEvent::Change => {
                    let amount = input.read(cx).value().to_string();
                    this.edit(cx, |draft| draft.amount = amount);
                }
                InputEvent::PressEnter { .. } if matches!(this.scope, Scope::Download) => {
                    if let Some(root) = this.root.upgrade() {
                        root.update(cx, |root, cx| root.submit_add_download(window, cx));
                    }
                }
                _ => {}
            },
        );
        let unit_subscription = cx.subscribe(
            &unit,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(label)) = event
                    && let Some(unit) = SpeedUnit::ALL
                        .into_iter()
                        .find(|unit| unit.label() == label)
                {
                    this.edit(cx, |draft| draft.unit = unit);
                }
            },
        );
        let root_subscription = cx.observe(root, |_, _, cx| cx.notify());
        Self {
            root: root.downgrade(),
            scope,
            amount,
            unit,
            _subscriptions: [amount_subscription, unit_subscription, root_subscription],
        }
    }

    pub(super) fn amount_input(&self) -> Entity<InputState> {
        self.amount.clone()
    }

    fn edit(&self, cx: &mut Context<Self>, edit: impl FnOnce(&mut BandwidthLimit)) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                edit(self.scope.draft_mut(root));
                cx.notify();
            });
        }
    }
}

impl Render for BandwidthControl {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let Some(root) = self.root.upgrade() else {
            return v_flex();
        };
        let draft = self.scope.draft(root.read(cx)).clone();
        sync_input(&self.amount, &draft.amount, window, cx);
        if self.unit.read(cx).selected_value().map(String::as_str) != Some(draft.unit.label()) {
            self.unit.update(cx, |state, cx| {
                state.set_selected_index(Some(IndexPath::new(draft.unit.index())), window, cx)
            });
        }

        let job = matches!(self.scope, Scope::Job);
        let global = matches!(self.scope, Scope::Global);
        let download = matches!(self.scope, Scope::Download);
        let hint_color = cx.theme().muted_foreground;
        let hint = || {
            Text::Help
                .style(Label::new(self.scope.hint(draft.enabled)))
                .text_color(hint_color)
        };
        let toggle_speed = cx.listener(|this, checked: &bool, _, cx| {
            this.edit(cx, |draft| draft.enabled = *checked);
        });
        let toggle = if global {
            Switch::new("bandwidth-toggle")
                .accessibility_label("Limit speed")
                .checked(draft.enabled)
                .on_change(toggle_speed)
                .into_any_element()
        } else {
            Checkbox::new("bandwidth-toggle")
                .checked(draft.enabled)
                .label("Limit speed")
                .on_change(toggle_speed)
                .into_any_element()
        };
        v_flex()
            .w_full()
            .gap(px(GAP))
            .when(!job, |form| {
                form.child(
                    h_flex()
                        .gap(px(GAP))
                        .flex_wrap()
                        .child(
                            div()
                                .when(global, |toggle| {
                                    toggle.flex().items_center().min_h(px(CONTROL))
                                })
                                .debug_selector(|| "bandwidth-toggle".to_string())
                                .child(toggle),
                        )
                        .when(download, |row| row.child(hint())),
                )
            })
            .when(job || draft.enabled, |form| {
                form.child(
                    h_flex()
                        .w_full()
                        .gap(px(GAP))
                        .child(
                            div()
                                .when(global, |amount| amount.w(SETTINGS_NUMBER))
                                .when(!global, |amount| amount.flex_1())
                                .min_w_0()
                                .debug_selector(|| "bandwidth-amount".to_string())
                                .child(
                                    components::input("bandwidth-amount", &self.amount)
                                        .aria_label("Speed limit amount")
                                        .w_full(),
                                ),
                        )
                        .child(
                            div()
                                .w_24()
                                .flex_shrink_0()
                                .debug_selector(|| "bandwidth-unit".to_string())
                                .child(
                                    Select::new(&self.unit)
                                        .id("bandwidth-unit")
                                        .accessibility_label("Speed limit unit")
                                        .w_full(),
                                ),
                        ),
                )
            })
            .when_some(
                draft.bytes_per_sec_with_max(self.scope.max_speed()).err(),
                |form, error| {
                    form.child(
                        div()
                            .debug_selector(|| "bandwidth-error".to_string())
                            .child(
                                Text::Help
                                    .style(Label::new(error.message()))
                                    .text_color(cx.theme().danger),
                            ),
                    )
                },
            )
            .when(!download, |form| form.child(hint()))
    }
}
