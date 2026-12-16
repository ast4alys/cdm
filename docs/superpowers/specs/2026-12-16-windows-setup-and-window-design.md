# Windows setup, removal, and desktop window design

Open CDM in a compact Windows desktop window and give its per-user offline setup a guided install and uninstall flow. Use original CDM branding and native Windows controls.

## Screenshot comparison

All 30 captures under `tmp/` were reviewed. Dimensions below describe the captures and include any surrounding desktop or Explorer margin.

| Reference set | What the captures show |
| --- | --- |
| `current_cdm_ui` | `064408` fills the 1908 × 991 capture above the taskbar. `064426` shows the restored window in a 1221 × 823 capture. `064440` and `064454` show the Settings dialog and its scrolled state. `064518` shows New download, `064544` and `064551` show the right-aligned Filter and Sort menus, and `064606` shows Storage details. CDM has a fixed left sidebar with storage, an empty download pane, and a narrow connection strip. |
| `Insprire_ui_windows_fdm` | `055710` shows the default view with desktop visible around the native frame. `055746`, `055756`, `055807`, and `055817` show the application, selection, sort, and file-filter menus. `055830` shows a centered Add download dialog. `055850` and `055910` show the speed selector and snail-mode strip. The captures stay within 966–994 × 651–674. FDM uses top filters, a cyan Add download button, a full-width drop area with a dashed outline, and a compact transfer footer. Only the outer window size and proportions inform CDM's desktop change. |
| `current_install_ui_cdm` | `064243` shows a white three-page setup starting with the optional PATH checkbox and Install. `064248` shows a native green progress bar with `cdm` as the package status. `064302` shows Setup Successful, a Browser setup button, and Close. Branding is limited to the title-bar icon and a `cdm` text heading. |
| `inspire_ui_windows_install_fdm` | `061520` shows a destination field, Browse, and required space at the lower left. `061531` shows a Start Menu folder field and Browse. `061538` shows a checked desktop shortcut under Additional tasks. `061549` summarizes the destination, Start Menu folder, and tasks in a scrollable panel. `061556` shows the current extraction operation, filename, and a green progress bar. `061623` shows a pale-blue illustration sidebar, a two-line completion heading, and Finish. The intermediate pages share a white heading area with a small illustration, a light-gray body, and a consistent right-aligned button footer. Welcome, License, and launch-on-finish are requirements from the task. |
| `current_uninstall_ui_cdm` | `064720` opens the generic Modify Setup page from Programs and Features, offering Repair, Uninstall, and Cancel. It states that settings, logs, and history will be deleted. `064728` displays the generic Setup Successful heading and Close. Both use the same sparse white surface as setup. |
| `inspire_ui_windows_uninstall_fdm` | `060454` confirms complete removal with No focused. `060526` asks separately about retaining settings, with Yes focused. `060536` confirms successful removal with a blue information icon and OK. CDM will put the removal scope and retention choice on one branded confirmation page, then show progress and completion. |

## Approach

Extend the existing WiX 4.0.6 standard bootstrapper theme with native wizard page transitions and a narrowly scoped BAFunctions extension for controls that need code, such as destination validation and Finish. A theme alone has no live disk-space calculation. A complete custom bootstrapper would duplicate Burn's established interactive and quiet behavior. Keep the offline EXE, the single per-user MSI, the existing upgrade identities and signing flow, the managed update path, and the single public Installed Apps entry. [WiX standard bootstrapper](https://docs.firegiant.com/wix/tools/burn/wixstdba/) · [Theme actions](https://docs.firegiant.com/wix/schema/thmutil/) · [BAFunctions in WiX 4](https://docs.firegiant.com/wix/whatsnew/faqs/)

## Desktop window

- Change the Windows main-window geometry in `cdm-gui/src/platform.rs` to a centered 1000 × 640 logical-pixel, windowed default. Keep the tested 900 × 600 minimum on work areas that can fit it, and fit smaller work areas as closely as Windows allows. Keep native resize, minimize, and maximize/restore. Validate at 100%, 125%, and 150% scaling, including a work area with a taskbar.
- Use the same default whenever no saved geometry exists. CDM currently has no saved main-window geometry. Keep browser-offer window behavior and all desktop views, menus, styling, and components intact. Preserve other platforms' existing startup sizing.

## Install wizard

- Use Segoe UI, native controls, one tab order, a consistently positioned footer, and CDM's download mark from `resources/cdm.svg` or `resources/cdm.ico`. Use a prominent logo panel on the Welcome and Finish pages and a smaller mark on intermediate pages. Validate the artwork and text at 100%, 150%, and 200% Windows scaling.
- Welcome → License → Destination → Additional Tasks → Review → Install Progress → Finish. Provide Back, Next, and Cancel where users can revise choices. Show the repository license and require acknowledgment for interactive install. Preserve quiet and managed-update behavior.
- Default new installations to `%LOCALAPPDATA%\Programs\cdm` and allow setup to reuse that folder when it already exists. Offer a destination picker on fresh install, show approximate installed size and free space on its volume, and require a dedicated new or empty directory on local NTFS for other destinations. Use the registered destination on upgrade, repair, and removal so Windows Installer retains stable file ownership.
- Group the Desktop and Start Menu shortcut options together. Start with both enabled. Display the fixed `Core Download Manager` Start Menu folder, or the previously registered folder on upgrade. Migrate the MSI-owned flat CDM shortcut on upgrade. Keep the PATH option and make opening the desktop app at Windows sign-in optional and off by default. Use the existing native-messaging support and give Browser setup instructions based on its installed location. Preserve supported options on later setup runs. Leave extension enablement to the user in each browser.
- Show selected destination and tasks on Review. Show native Burn progress and a readable phase or MSI message during install. On successful interactive install, show a checked `Launch Core Download Manager` checkbox and a Finish action. Use the installed GUI path. Expose Browser setup using the installed setup page.
- Keep the existing publisher and product version. Use the bundled program icon for the app entry and record estimated size in KiB from the packaged payload. Use MSI-managed shortcuts and integration entries so uninstall can remove the values it owns.

## Uninstall wizard

- Confirm removal of the program, shortcuts, and installed integrations. Offer an unchecked `Remove settings, download history, and logs` checkbox. Keep user data on quiet removal and whenever the checkbox is clear. Preserve downloaded files for either choice.
- Reuse the daemon's graceful IPC shutdown path. Detect use of the installed executables, prompt users to close matching CDM windows or browsers holding files, and check locks again before removal. If a lock persists, give users Retry or Cancel. Avoid forcibly terminating unrelated apps or processes from other installations.
- Scope opt-in deletion to known CDM state files and their supported sidecars in the current user's standard state directories. Leave custom download paths and other accounts' data alone. Apply data cleanup only to a final uninstall, with transactional MSI removal so cancellation or rollback preserves it. Continue removing owned shortcuts, PATH entries, browser registration, startup items, and Installed Apps metadata on final uninstall. Keep foreign registry values intact.
- Use the same CDM artwork and layout on confirmation, removal progress, and completion. The completion page reports whether the user chose to retain or remove settings and history. Surface Burn/MSI errors with a log link.

## Acceptance

Build and stage the x64 Windows desktop binaries with the repository's MSVC, Ninja, vcpkg, and Cargo pipeline. Run the full test-enabled Windows CTest suite, locked Cargo tests and Clippy, package payload checks, and the WiX 4.0.6 setup build and inspection. On an isolated Windows test account or VM, exercise fresh install, custom destination, quiet upgrade, launch after Finish, cancel, uninstall while the app is running, default retention, explicit deletion, and two-account isolation. Confirm the native window controls work and verify setup at multiple DPI scales.
