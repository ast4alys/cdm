//! App-level commands shared by the toolbar, menus, and keyboard bindings.
//!
//! Defining one action per command keeps the label, shortcut, and handler in a
//! single place so a toolbar button, a native menu item, and a key binding
//! cannot drift apart. Most handlers live on [`super::RootView`]; this module
//! declares the command names, binds their shortcuts through the host-OS
//! modifier mapping, and installs the native menu bar.

use std::rc::Rc;

use gpui_kit::{Action, App, KeyBinding, KeyBindingContextPredicate, Menu, MenuItem, actions};

actions!(
    cdm,
    [
        AddDownload,
        Settings,
        FocusSearch,
        Diagnostics,
        Escape,
        Quit,
        SidebarNext,
        SidebarPrev,
        SidebarFirst,
        SidebarLast,
        SidebarActivate,
        ListNext,
        ListPrev,
        ListFirst,
        ListLast,
        ListActivate,
        ExtendListNext,
        ExtendListPrev,
        ToggleSelection,
        SelectVisible,
        RowActions,
        TogglePause,
        DeleteSelected,
    ]
);

/// Key context attached to the root view. Bindings scoped to this context are
/// shadowed by more specific contexts (such as a focused text input), so a
/// global Escape here never steals Escape-to-clear from the search field.
pub(crate) const ROOT_CONTEXT: &str = "Root";

/// Key context attached to the focusable sidebar panel. Filter movement only
/// applies while the sidebar owns focus, so it never steals arrows from the
/// download list or a text field.
pub(crate) const SIDEBAR_CONTEXT: &str = "Sidebar";

/// Key context attached to the focusable download list. Arrow/Home/End move
/// the selection and Enter opens the selected row, so the list has the same
/// keyboard contract as a native list without turning every row into a tab
/// stop.
pub(crate) const LIST_CONTEXT: &str = "DownloadList";

/// Register the app shortcuts. Call once per application instance, after
/// `gpui_kit::init`.
///
/// `secondary-` is resolved by GPUI against the host OS while loading each
/// binding: Command on macOS, Ctrl on Linux and Windows. Binding `cmd-` and
/// `ctrl-` separately would bind the wrong modifier on two of the three
/// targets and would expose the other to the user by accident.
pub(crate) fn init(cx: &mut App) {
    cx.on_action(|_: &Quit, cx: &mut App| cx.quit());
    cx.bind_keys([
        bind(cx, "secondary-n", AddDownload, ROOT_CONTEXT),
        bind(cx, "secondary-,", Settings, ROOT_CONTEXT),
        bind(cx, "secondary-f", FocusSearch, ROOT_CONTEXT),
        bind(cx, "secondary-shift-d", Diagnostics, ROOT_CONTEXT),
        bind(cx, "secondary-q", Quit, ROOT_CONTEXT),
        KeyBinding::new("escape", Escape, Some(ROOT_CONTEXT)),
        // Sidebar filter list: one focus target, arrow/Home/End move the
        // cursor and Enter/Space apply it.
        KeyBinding::new("down", SidebarNext, Some(SIDEBAR_CONTEXT)),
        KeyBinding::new("up", SidebarPrev, Some(SIDEBAR_CONTEXT)),
        KeyBinding::new("home", SidebarFirst, Some(SIDEBAR_CONTEXT)),
        KeyBinding::new("end", SidebarLast, Some(SIDEBAR_CONTEXT)),
        KeyBinding::new("enter", SidebarActivate, Some(SIDEBAR_CONTEXT)),
        KeyBinding::new("space", SidebarActivate, Some(SIDEBAR_CONTEXT)),
        // Download list: one focus target, domain selection follows the
        // cursor, Enter opens the selected row.
        KeyBinding::new("down", ListNext, Some(LIST_CONTEXT)),
        KeyBinding::new("up", ListPrev, Some(LIST_CONTEXT)),
        KeyBinding::new("home", ListFirst, Some(LIST_CONTEXT)),
        KeyBinding::new("end", ListLast, Some(LIST_CONTEXT)),
        KeyBinding::new("enter", ListActivate, Some(LIST_CONTEXT)),
        bind(cx, "secondary-a", SelectVisible, LIST_CONTEXT),
        KeyBinding::new("space", ToggleSelection, Some(LIST_CONTEXT)),
        KeyBinding::new("shift-down", ExtendListNext, Some(LIST_CONTEXT)),
        KeyBinding::new("shift-up", ExtendListPrev, Some(LIST_CONTEXT)),
        KeyBinding::new("shift-f10", RowActions, Some(LIST_CONTEXT)),
        bind(cx, "secondary-p", TogglePause, LIST_CONTEXT),
        KeyBinding::new("delete", DeleteSelected, Some(LIST_CONTEXT)),
    ]);
}

/// Resolve a `secondary-` binding through GPUI's host-OS keymap mapping.
fn bind(cx: &App, keystrokes: &str, action: impl Action, context: &str) -> KeyBinding {
    let predicate =
        KeyBindingContextPredicate::parse(context).expect("static key context predicate");
    KeyBinding::load(
        keystrokes,
        Box::new(action),
        Some(Rc::new(predicate)),
        false,
        None,
        cx,
    )
    .unwrap_or_else(|error| panic!("invalid key binding {keystrokes}: {error}"))
}

/// Build the native application menus. Call before opening the first window so
/// macOS attaches them to the app menu bar and Windows/Linux register them with
/// the window. Call again after any locale or keymap change; the labels and
/// shortcut hints are derived from the current keymap.
pub(crate) fn install_menus(cx: &App) {
    cx.set_menus([
        // The first menu is the application menu on macOS conventions; it is a
        // harmless extra menu elsewhere and keeps Settings/Quit in the same
        // place on every target.
        Menu::new("CDM").items([
            MenuItem::action("Settings…", Settings),
            MenuItem::separator(),
            MenuItem::action("Quit", Quit),
        ]),
        Menu::new("File").items([MenuItem::action("New Download", AddDownload)]),
        Menu::new("View").items([
            MenuItem::action("Focus Search", FocusSearch),
            MenuItem::action("Copy Diagnostics", Diagnostics),
        ]),
    ]);
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::TestAppContext;

    #[gpui_kit::test]
    fn secondary_bindings_follow_the_host_platform(cx: &mut TestAppContext) {
        cx.update(|cx| {
            gpui_kit::init(cx);
            init(cx);

            let keymap = cx.key_bindings();
            let keymap = keymap.borrow();
            let binding = keymap
                .bindings_for_action(&AddDownload)
                .next()
                .expect("New Download has a shortcut")
                .clone();
            let modifiers = binding.keystrokes()[0].modifiers();
            let uses_command = cx.platform_info().os == gpui_kit::OperatingSystem::Mac;

            assert_eq!(
                modifiers.platform, uses_command,
                "secondary maps to Command on macOS"
            );
            assert_eq!(
                modifiers.control, !uses_command,
                "secondary maps to Ctrl on Linux and Windows"
            );
        });
    }

    #[gpui_kit::test]
    fn native_menus_cover_the_primary_commands(cx: &mut TestAppContext) {
        cx.update(|cx| {
            gpui_kit::init(cx);
            init(cx);
            install_menus(cx);

            let menus = cx.get_menus().expect("test platform retains menus");
            assert_eq!(menus.len(), 3);
            assert_eq!(menus[0].name.as_ref(), "CDM");
            assert_eq!(menus[1].name.as_ref(), "File");
            assert_eq!(menus[2].name.as_ref(), "View");
        });
    }
}
