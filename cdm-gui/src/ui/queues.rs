//! Queue management in a single dialog with list and editor views.

use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, IconName, IndexPath, Sizable as _, WindowExt as _,
    button::{Button, ButtonVariants as _},
    checkbox::Checkbox,
    dialog::Dialog,
    h_flex,
    input::InputState,
    notification::Notification,
    select::{SearchableVec, SelectEvent, SelectState},
    v_flex,
};
use gpui_kit::{
    App, Context, Div, Entity, FocusHandle, Focusable as _, Role, Subscription, Window, div,
    prelude::*, rems,
};

use crate::model::{Queue, QueueDraft};

use super::components::{self, ButtonLabel as _};
use super::forms::{self, new_input};
use super::{RootView, tokens::Text};

const DAYS: [&str; 7] = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"];
const DEFAULT_QUEUE_ID: u32 = 1;
const POST_ACTIONS: [(&str, &str); 4] = [
    ("none", "None"),
    ("sleep", "Sleep"),
    ("shutdown", "Shutdown"),
    ("command", "Custom command"),
];

impl RootView {
    pub(super) fn open_queue_manager(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let root = cx.entity();
        let focus = cx.focus_handle();
        let manager = cx.new(|_| QueueManager {
            root,
            list_focus: focus.clone(),
            editor: None,
        });
        window.open_dialog(cx, move |dialog, window, cx| {
            manager.read(cx).dialog(dialog, &manager, window, cx)
        });
        focus.focus(window, cx);
    }
}

struct QueueManager {
    root: Entity<RootView>,
    list_focus: FocusHandle,
    editor: Option<QueueEditor>,
}

impl QueueManager {
    fn dialog(&self, dialog: Dialog, manager: &Entity<Self>, window: &Window, cx: &App) -> Dialog {
        let rem = window.rem_size();
        let width = rems(41.5).to_pixels(rem);
        let dialog = dialog.centered().w(width).px_5().py_3().on_ok(|_, _, cx| {
            // Enter activates the focused control in both views.
            cx.propagate();
            false
        });
        if let Some(editor) = &self.editor {
            let creating = editor.id == 0;
            let title = if creating {
                "Create queue"
            } else {
                "Edit queue"
            };
            let cancel = manager.clone();
            let escape = manager.clone();
            let save = manager.clone();
            let narrow = window.viewport_size().width < rems(34.).to_pixels(rem);
            dialog
                .title(
                    Text::Title
                        .style(div())
                        .id("queue-editor-title")
                        .role(Role::Heading)
                        .aria_label(title)
                        .pt_2()
                        .child(title),
                )
                .child(editor.form(narrow, manager, cx))
                .footer(
                    forms::download_footer(
                        components::button("cancel-queue")
                            .outline()
                            .caption("Cancel")
                            .on_click(move |_, window, cx| {
                                cancel.update(cx, |this, cx| this.show_list(window, cx))
                            }),
                        components::button("save-queue")
                            .primary()
                            .caption(if creating { "Create" } else { "Save" })
                            .on_click(move |_, window, cx| {
                                save.update(cx, |this, cx| this.save(window, cx))
                            }),
                    )
                    .pb_2(),
                )
                .on_cancel(move |_, window, cx| {
                    escape.update(cx, |this, cx| this.show_list(window, cx));
                    false
                })
        } else {
            let add = manager.clone();
            let queues = self.root.read(cx).model.downloads.queues();
            dialog
                .title(
                    v_flex()
                        .id("queue-manager-title")
                        .track_focus(&self.list_focus)
                        .gap_1()
                        .pt_2()
                        .child(
                            Text::Title
                                .style(div())
                                .id("queue-manager-heading")
                                .role(Role::Heading)
                                .aria_label("Queue Manager")
                                .child("Queue Manager"),
                        )
                        .child(
                            Text::Help
                                .style(div())
                                .text_color(cx.theme().muted_foreground)
                                .child("Organize downloads, schedules, and completion actions."),
                        ),
                )
                .child(
                    v_flex()
                        .gap_2()
                        .py_1()
                        .children(queues.iter().map(|queue| Self::row(queue, manager, cx)))
                        .when(queues.is_empty(), |list| {
                            list.child(
                                Text::Body
                                    .style(div())
                                    .py_3()
                                    .text_color(cx.theme().muted_foreground)
                                    .child("No queues available."),
                            )
                        }),
                )
                .footer(
                    forms::download_footer(
                        components::button("close-queues")
                            .outline()
                            .caption("Close")
                            .on_click(|_, window, cx| window.close_dialog(cx)),
                        components::button("create-queue")
                            .primary()
                            .icon(IconName::Plus)
                            .caption("Create queue")
                            .on_click(move |_, window, cx| {
                                add.update(cx, |this, cx| this.edit(None, window, cx))
                            }),
                    )
                    .pb_2(),
                )
        }
    }

    fn row(queue: &Queue, manager: &Entity<Self>, cx: &App) -> Div {
        let theme = cx.theme();
        let id = queue.id;
        let edit = manager.clone();
        let delete = manager.clone();
        let protected = id == DEFAULT_QUEUE_ID;
        h_flex()
            .w_full()
            .justify_between()
            .gap_3()
            .px_3()
            .py_2()
            .rounded(theme.radius)
            .border_1()
            .border_color(theme.border)
            .bg(theme.group_box)
            .child(
                v_flex()
                    .flex_1()
                    .min_w_0()
                    .gap_1()
                    .child(
                        h_flex()
                            .gap_2()
                            .flex_wrap()
                            .child(
                                Text::Action
                                    .style(div())
                                    .min_w_0()
                                    .child(queue.name.clone()),
                            )
                            .when(protected, |name| {
                                name.child(
                                    Text::Help
                                        .style(div())
                                        .rounded_full()
                                        .bg(theme.muted)
                                        .text_color(theme.muted_foreground)
                                        .px_2()
                                        .child("Default"),
                                )
                            }),
                    )
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(theme.muted_foreground)
                            .child(queue_summary(queue)),
                    ),
            )
            .child(
                h_flex()
                    .gap_1()
                    .flex_shrink_0()
                    .child(
                        Button::new(("edit-queue", id))
                            .small()
                            .outline()
                            .label("Edit")
                            .accessibility_label(format!("Edit {}", queue.name))
                            .on_click(move |_, window, cx| {
                                edit.update(cx, |this, cx| this.edit(Some(id), window, cx))
                            }),
                    )
                    .child(
                        Button::new(("delete-queue", id))
                            .small()
                            .ghost()
                            .label("Delete")
                            .accessibility_label(format!("Delete {}", queue.name))
                            .disabled(protected)
                            .on_click(move |_, window, cx| {
                                delete.update(cx, |this, cx| this.delete(id, window, cx))
                            }),
                    ),
            )
    }

    fn edit(&mut self, id: Option<u32>, window: &mut Window, cx: &mut Context<Self>) {
        let draft = match id {
            Some(id) => {
                let Some(queue) = self
                    .root
                    .read(cx)
                    .model
                    .downloads
                    .queues()
                    .iter()
                    .find(|queue| queue.id == id)
                else {
                    return;
                };
                QueueDraft::from_queue(queue)
            }
            None => QueueDraft::default(),
        };
        let editor = QueueEditor::new(draft, window, cx);
        editor.name.read(cx).focus_handle(cx).focus(window, cx);
        self.editor = Some(editor);
        cx.notify();
    }

    fn show_list(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.editor = None;
        self.list_focus.focus(window, cx);
        cx.notify();
    }

    fn save(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(editor) = &self.editor else {
            return;
        };
        let result = editor
            .draft(cx)
            .validate(|action| matches!(action, "sleep" | "shutdown" | "command"))
            .map_err(|error| error.to_string())
            .and_then(|queue| {
                self.root.update(cx, |root, _| {
                    root.daemon
                        .as_mut()
                        .ok_or_else(|| "Daemon disconnected".to_string())?
                        .save_queue(&queue)
                        .map_err(|error| error.to_string())
                })
            });
        match result {
            Ok(()) => self.show_list(window, cx),
            Err(error) => window.push_notification(Notification::error(error), cx),
        }
    }

    fn delete(&self, id: u32, window: &mut Window, cx: &mut Context<Self>) {
        let result = self.root.update(cx, |root, _| {
            root.daemon.as_mut().map(|daemon| daemon.delete_queue(id))
        });
        match result {
            Some(Ok(())) => self.list_focus.focus(window, cx),
            Some(Err(error)) => {
                window.push_notification(Notification::error(error.to_string()), cx)
            }
            None => {}
        }
    }
}

fn queue_summary(queue: &Queue) -> String {
    let mut summary = format!("Priority {}", queue.priority);
    if queue.max_concurrent == 0 {
        summary.push_str(" · Global limit");
    } else {
        summary.push_str(&format!(" · Max {} concurrent", queue.max_concurrent));
    }
    if !queue.date.is_empty() {
        summary.push_str(&format!(" · {}", queue.date));
    }
    if queue.weekdays != 0 && queue.weekdays != 127 {
        summary.push_str(" · ");
        summary.push_str(
            &DAYS
                .iter()
                .enumerate()
                .filter(|(i, _)| queue.weekdays & (1 << i) != 0)
                .map(|(_, day)| *day)
                .collect::<Vec<_>>()
                .join(", "),
        );
    }
    if queue.schedule_start.is_empty() && queue.schedule_stop.is_empty() {
        summary.push_str(if queue.date.is_empty() && queue.weekdays == 0 {
            " · Always active"
        } else {
            " · All day"
        });
    } else {
        summary.push_str(&format!(
            " · {}–{} local",
            queue.schedule_start, queue.schedule_stop
        ));
    }
    match queue.post_action.as_str() {
        "sleep" => summary.push_str(" · Sleep on finish"),
        "shutdown" => summary.push_str(" · Shut down on finish"),
        "command" => summary.push_str(" · Custom command on finish"),
        _ => {}
    }
    summary
}

struct QueueEditor {
    weekdays: u8,
    keep_awake: bool,
    date: Entity<InputState>,
    hourly_quota: Entity<InputState>,
    daily_quota: Entity<InputState>,
    id: u32,
    name: Entity<InputState>,
    priority: Entity<InputState>,
    concurrent: Entity<InputState>,
    start: Entity<InputState>,
    stop: Entity<InputState>,
    command: Entity<InputState>,
    action: Entity<SelectState<SearchableVec<String>>>,
    _action_subscription: Subscription,
}

impl QueueEditor {
    fn new(draft: QueueDraft, window: &mut Window, cx: &mut Context<QueueManager>) -> Self {
        let action = cx.new(|cx| {
            SelectState::new(
                SearchableVec::new(POST_ACTIONS.map(|(_, label)| label.to_owned()).to_vec()),
                Some(IndexPath::new(
                    POST_ACTIONS
                        .iter()
                        .position(|(value, _)| *value == draft.post_action)
                        .unwrap_or(0),
                )),
                window,
                cx,
            )
        });
        Self {
            id: draft.id,
            weekdays: draft.weekdays,
            keep_awake: draft.keep_awake,
            date: new_input(window, cx, &draft.date, "YYYY-MM-DD"),
            hourly_quota: new_input(window, cx, &draft.hourly_quota, "Unlimited"),
            daily_quota: new_input(window, cx, &draft.daily_quota, "Unlimited"),
            name: new_input(window, cx, &draft.name, "Overnight downloads"),
            priority: new_input(window, cx, &draft.priority_text, ""),
            concurrent: new_input(window, cx, &draft.max_concurrent_text, ""),
            start: new_input(window, cx, &draft.schedule_start, "23:00"),
            stop: new_input(window, cx, &draft.schedule_stop, "06:00"),
            command: new_input(
                window,
                cx,
                &draft.post_action_arg,
                r#"notify-send "Queue finished""#,
            ),
            _action_subscription: cx.subscribe(&action, |_, _, _: &SelectEvent<_>, cx| cx.notify()),
            action,
        }
    }

    fn action_value(&self, cx: &App) -> &'static str {
        let selected = self.action.read(cx).selected_value().map(String::as_str);
        POST_ACTIONS
            .iter()
            .find(|(_, label)| Some(*label) == selected)
            .map_or("none", |(value, _)| *value)
    }

    fn draft(&self, cx: &App) -> QueueDraft {
        let value = |field: &Entity<InputState>| field.read(cx).value().to_string();
        QueueDraft {
            id: self.id,
            weekdays: self.weekdays,
            keep_awake: self.keep_awake,
            date: value(&self.date),
            hourly_quota: value(&self.hourly_quota),
            daily_quota: value(&self.daily_quota),
            name: value(&self.name),
            priority_text: value(&self.priority),
            max_concurrent_text: value(&self.concurrent),
            schedule_start: value(&self.start),
            schedule_stop: value(&self.stop),
            post_action: self.action_value(cx).into(),
            post_action_arg: value(&self.command),
        }
    }

    fn form(&self, narrow: bool, manager: &Entity<QueueManager>, cx: &App) -> Div {
        let awake_manager = manager.clone();
        let muted = cx.theme().muted_foreground;
        let field = |id: &'static str, label: &'static str, state: &Entity<InputState>| {
            components::field(
                label,
                components::input(id, state).aria_label(label).w_full(),
                None,
                cx,
            )
            .flex_1()
            .min_w_0()
        };
        let columns = || {
            h_flex()
                .items_start()
                .gap_3()
                .when(narrow, |row| row.flex_col().items_stretch())
        };
        let heading = |label: &'static str| Text::Section.style(div()).child(label);

        v_flex()
            .gap_4()
            .py_1()
            .child(field("queue-name", "Name", &self.name))
            .child(
                v_flex()
                    .gap_1()
                    .child(
                        columns()
                            .child(field("queue-priority", "Priority (0–1000)", &self.priority))
                            .child(field(
                                "queue-concurrent",
                                "Concurrent downloads (0–64)",
                                &self.concurrent,
                            )),
                    )
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(muted)
                            .child("0 uses the global download limit."),
                    ),
            )
            .child(
                v_flex()
                    .gap_2()
                    .child(heading("Schedule"))
                    .child(
                        h_flex()
                            .gap_2()
                            .flex_wrap()
                            .children(DAYS.iter().enumerate().map(|(i, &day)| {
                                let manager = manager.clone();
                                let bit = 1 << i;
                                Checkbox::new(day)
                                    .small()
                                    .label(day)
                                    .checked(self.weekdays & bit != 0)
                                    .disabled(self.weekdays == bit)
                                    .on_change(move |checked, _, cx| {
                                        manager.update(cx, |this, cx| {
                                            if let Some(editor) = &mut this.editor {
                                                if *checked {
                                                    editor.weekdays |= bit;
                                                } else {
                                                    editor.weekdays &= !bit;
                                                }
                                                cx.notify();
                                            }
                                        })
                                    })
                            })),
                    )
                    .child(field(
                        "queue-date",
                        "One-off start date (optional)",
                        &self.date,
                    ))
                    .child(
                        columns()
                            .child(field("queue-start", "Local start (HH:MM)", &self.start))
                            .child(field("queue-stop", "Local stop (HH:MM)", &self.stop)),
                    )
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(muted)
                            .child("Leave both times blank to keep the queue active all day."),
                    ),
            )
            .child(
                v_flex()
                    .gap_2()
                    .child(heading("Transfer limits"))
                    .child(
                        columns()
                            .child(field(
                                "queue-hourly",
                                "Hourly quota (MB or GB)",
                                &self.hourly_quota,
                            ))
                            .child(field(
                                "queue-daily",
                                "Daily quota (MB or GB)",
                                &self.daily_quota,
                            )),
                    )
                    .child(
                        Checkbox::new("queue-awake")
                            .label("Keep computer awake while downloading")
                            .checked(self.keep_awake)
                            .on_change(move |checked, _, cx| {
                                awake_manager.update(cx, |this, cx| {
                                    if let Some(editor) = &mut this.editor {
                                        editor.keep_awake = *checked;
                                        cx.notify();
                                    }
                                })
                            }),
                    ),
            )
            .child(
                v_flex()
                    .gap_2()
                    .child(heading("After queue finishes"))
                    .child(components::field(
                        "Post-queue action",
                        components::select("queue-action", "Post-queue action", &self.action, cx),
                        None,
                        cx,
                    ))
                    .when(self.action_value(cx) == "command", |section| {
                        section.child(field("queue-command", "Custom command", &self.command))
                    }),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::{TestAppContext, test::TestWindowExt as _};

    #[gpui_kit::test]
    fn queue_manager_swaps_views_and_restores_keyboard_focus(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        root.update_in(cx, |root, _, cx| {
            root.model.downloads.apply_queues(vec![
                Queue {
                    id: DEFAULT_QUEUE_ID,
                    name: "Default".into(),
                    ..Queue::default()
                },
                Queue {
                    id: 2,
                    name: "Night".into(),
                    schedule_start: "23:00".into(),
                    schedule_stop: "06:00".into(),
                    post_action: "command".into(),
                    post_action_arg: "notify-send done".into(),
                    ..Queue::default()
                },
            ]);
            cx.notify();
        });
        for theme in [crate::theme::ThemeId::Light, crate::theme::ThemeId::Dark] {
            cx.update(|window, cx| {
                crate::ui::theme_bridge::apply(theme, false, cx);
                window.render_frame(cx);
                let manage = window.find("Manage queues").bounds();
                let settings = window.find("Settings").bounds();
                assert_eq!(manage.left(), settings.left());
                assert_eq!(manage.size.width, settings.size.width);

                window.click("All downloads", cx);
                window.press("up", cx);
                window.press("up", cx);
                window.press("enter", cx);
                assert_ne!(
                    window.find(("edit-queue", DEFAULT_QUEUE_ID)).focused(),
                    Some(true)
                );
                assert_eq!(
                    window.find(("delete-queue", DEFAULT_QUEUE_ID)).disabled(),
                    Some(true)
                );

                window.press("tab", cx);
                assert_eq!(
                    window.find(("edit-queue", DEFAULT_QUEUE_ID)).focused(),
                    Some(true)
                );
                window.press("enter", cx);
                assert_eq!(window.find_all("dialog").len(), 1);
                assert!(window.try_find("create-queue").is_none());
                assert!(window.try_find("queue-command").is_none());
                assert_eq!(window.find("queue-name").focused(), Some(true));
                let priority = window.find("queue-priority").bounds();
                let concurrent = window.find("queue-concurrent").bounds();
                assert_eq!(priority.top(), concurrent.top());
                assert!(priority.right() < concurrent.left());
                window.press("escape", cx);
                window.press("tab", cx);
                assert_eq!(
                    window.find(("edit-queue", DEFAULT_QUEUE_ID)).focused(),
                    Some(true)
                );

                window.click(("edit-queue", 2u32), cx);
                assert!(window.try_find("queue-command").is_some());
                assert_eq!(window.find("queue-start").value(), Some("23:00"));
                assert_eq!(window.find("Mon").checked(), Some(true));
                window.click("Mon", cx);
                assert_eq!(window.find("Mon").checked(), Some(false));
                if !window.find("queue-action").visible() {
                    window.scroll(
                        "Mon",
                        gpui_kit::ScrollDelta::Lines(gpui_kit::point(0., -28.)),
                        cx,
                    );
                }
                window.click("queue-awake", cx);
                assert_eq!(window.find("queue-awake").checked(), Some(true));
                window.click("queue-action", cx);
                window.press("up", cx);
                window.press("enter", cx);
            });
            cx.run_until_parked();
            cx.update(|window, cx| {
                window.render_frame(cx);
                assert!(window.try_find("queue-command").is_none());
                window.click("cancel-queue", cx);

                window.click("create-queue", cx);
                assert_eq!(window.find("queue-name").focused(), Some(true));
                assert!(window.try_find("queue-command").is_none());
                window.click("cancel-queue", cx);
                window.press("escape", cx);
                assert!(!window.has_active_dialog(cx));
                assert!(root.read(cx).sidebar_focus.is_focused(window));
            });
        }
    }
}
