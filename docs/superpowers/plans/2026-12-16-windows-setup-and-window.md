# Windows Setup and Desktop Window Implementation Plan

> **For agentic workers:** Use `superpowers:executing-plans` or `superpowers:subagent-driven-development`. Steps use checkboxes for tracking.

**Goal.** Open the Windows desktop app in a compact native window and ship a guided, branded per-user installer with opt-in state deletion.

**Architecture.** The platform layer owns main-window geometry. WiX Standard Bootstrapper Application owns package detection, planning, progress, and errors, with a theme for navigation and a small native extension for interactive validation and Finish. MSI owns installed files, shortcuts, and registry changes.

**Tech stack.** Rust and GPUI Kit, C11 and Win32, WiX 4.0.6 Burn and MSI, Python 3, PowerShell, MSVC, Ninja, and vcpkg.

**Spec.** [Windows setup, removal, and desktop window design](../specs/2026-12-16-windows-setup-and-window-design.md)

## Global constraints

- Keep the desktop layout, styling, and browser offer window intact. Use a 1000 × 640 logical-pixel Windows startup size and the existing 900 × 600 minimum where the work area permits.
- Preserve one per-user x64 offline EXE with one embedded MSI, current upgrade identities, quiet update behavior, existing signing, and one public Installed Apps entry.
- Preserve user data on quiet uninstall and on interactive removal with the checkbox cleared. Leave downloaded files and other accounts' data alone.
- Verify in the existing Windows toolchain. Keep CI and release workflows within the repository's protected scope.

## Review focus

- A small scaled work area still gets a centered window and operable native frame. Task 1 covers size, origin, and restore.
- A custom path with spaces, including another local NTFS volume, survives repair, update, and removal. Tasks 2 and 4 cover the registered path and browser instructions.
- An upgrade from the flat Start Menu shortcut preserves intended shortcut and PATH choices. Tasks 2 and 4 cover component ownership and legacy cleanup.
- Canceling an operation, holding installed files open, and opting into deletion only at final uninstall preserve user state when removal fails. Tasks 2 and 4 cover the existing lock checks and opt-in guard.
- A passive or quiet update ignores interactive launch and deletion defaults. Tasks 3 and 4 exercise Burn's noninteractive flows.

### Task 1: Native first-run window geometry

**Files.** `cdm-gui/src/platform.rs`, plus tests in that module. The existing main-window caller continues to pass its preferred and minimum size.

**Interface.** Preserve `main_window_geometry(&App, Size<Pixels>, Size<Pixels>) -> (WindowBounds, Size<Pixels>)`. Use the primary display's visible bounds on Windows, including their origin, and return `WindowBounds::Windowed`.

- [ ] Add a Windows geometry regression check for 1000 × 640 on a normal work area with a nonzero origin, 900 × 600 minimum on a fitting work area, and clipping to an 800 × 540 work area. Run the targeted Cargo test and confirm it fails on the previous sizing behavior.
- [ ] Implement the geometry in the platform layer. Center the result in the work area. Fall back to the compact size when no display bounds are available.
- [ ] Run `cargo fmt --check`, `cargo clippy --all-targets --locked -- -D warnings`, and `cargo test --locked` from `cdm-gui`. Expect successful, warning-free checks. Review the platform-only diff and record the result.

### Task 2: MSI properties, install ownership, and final removal

**Files.** `packaging/windows/cdm.wxs`, `prepare-msi.py`, `build-msi.ps1`, `install-lifecycle.c`, `build-lifecycle.ps1` if new system imports are required, `browser-setup.html`, and `tests/test_windows_package_version.py`.

**Interface.** Burn supplies `CDM_INSTALL_DIR`, `CDM_DESKTOP_SHORTCUT`, `CDM_START_MENU_SHORTCUT`, `CDM_START_MENU_FOLDER`, `CDM_START_ON_LOGIN`, `CDM_ADD_TO_PATH`, and `CDM_REMOVE_USER_DATA`. Boolean inputs use the string `1` for opt-in. Use metadata `estimatedSizeKiB` for the visible ARP registration and wizard display. Preserve the existing bundle ID and filename properties.

- [ ] Add assertions for generated MSI cleanup directory properties. Standard state directories must require `CDM_REMOVE_USER_DATA = "1"` in addition to final removal. Program and shortcut cleanup must still run on final removal without that property. Verify the metadata estimate is a positive integer derived from the staged input plus expanded browser payload. Run `python -B tests/test_windows_package_version.py` and confirm the missing behavior fails.
- [ ] Pass the new destination through MSI directory costing, reuse the previous path on upgrade, and preserve stable payload component IDs. Keep per-user options in MSI-owned components. Keep the legacy shortcut removal safe when changing its Start Menu location, and remove only the MSI-owned login item. Add `EstimatedSize` to the public uninstall entry.
- [ ] Move existing optional state deletion behind the explicit property. Include existing log and database sidecars and avoid recursive removal. Retain existing graceful daemon quiescence and lock checks. Present a clear close-and-retry message for a locked GUI or native host.
- [ ] Make Browser setup's Chrome, Edge, and Firefox path instructions derive from its installed location. Run the targeted package tests, `python -B scripts/version.py check`, and `python -B tests/test_release_bump.py`. Expect exit 0 from each.

### Task 3: Branded Burn wizard

**Files.** `packaging/windows/bundle.wxs`, `setup-theme.xml`, `build-setup.ps1`, a native wizard extension source and build step, artwork and license generation as needed, and `check-setup.ps1`.

**Interface.** Use the MSI properties and estimate from Task 2. Burn registry searches recover the registered installation path and options. The wizard extension updates destination free-space readouts and handles browser help and the checked-by-default launch action after successful interactive install. Use the pinned WiX 4 native interface and build a self-contained x64 DLL with `/W4 /WX`.

- [ ] Extend `check-setup.ps1` to require the wizard pages, expected asset payloads, selection defaults, package property bindings, and ARP values. Run it against the baseline build and confirm it reports the missing wizard; use the updated build for the passing run.
- [ ] Author the CDM-branded Welcome, License, Destination, Additional Tasks, Review, Progress, Success, and uninstall confirmation/completion states. Keep navigation usable by keyboard with consistent Back, Next, Cancel, and Finish placement. Use the bundled MIT license and CDM icon artwork. Display live required and available space for the selected local folder and disable advancement when it cannot be used.
- [ ] Wire launch and uninstall behavior to the selected operation. Finish launches the GUI once only when checked. Expose Browser setup separately. Default retention to on by leaving the removal checkbox clear. Preserve Burn quiet, cancellation, restart, error and log behavior. Include the helper DLL in the existing signing block when signing is enabled.
- [ ] Rebuild and inspect using `build-setup.ps1` and `check-setup.ps1`. Expect one offline EXE with one per-user MSI, no WiX/MSVC warnings, and all required assets in the bootstrapper container.

### Task 4: Windows end-to-end verification

**Files.** `packaging/windows/README.md` and `docs/windows-testing.md` for changed user-facing steps and acceptance evidence.

- [ ] Use the test-enabled `windows-x64-desktop` preset with the contributor guide's test key. Build with `cmake --build <test-build> --parallel`, run `ctest --test-dir <test-build> --output-on-failure`, and run the IPC protocol and staging checks. Expect both binaries and a passing suite.
- [ ] Build a separate test-disabled package with the release verification key unset as the contributor guide documents. Run `stage-desktop.ps1`, `build-setup.ps1`, and `check-setup.ps1`. Inspect the resulting EXE and logs.
- [ ] In an isolated Windows account or VM, exercise setup navigation and scaling, custom paths and available space, Start Menu and desktop choices, PATH and startup cleanup, browser setup, quiet upgrade, finish launch, file locks, cancellation, keep/purge choices, and two-account isolation. Check the compact native desktop, including resize, maximize/restore, and minimize.
- [ ] Update the contributor and Windows test guides with the new option labels and default data policy. Review the whole diff, run `git diff --check`, and report the exact build, test, and installer evidence and any unverified cases.

## Execution evidence

- The test-enabled and packaging desktop builds produced `cdm.exe` and `cdm-gui.exe`. All 24 Windows CTest tests passed, as did 184 standard Cargo tests, the three Windows daemon tests run separately, formatting, Clippy, the protocol check, and the Windows packaging and release metadata tests.
- WiX built and inspected the unsigned offline EXE from the newly staged desktop. The final preview verified Welcome through Review, rejected an invalid folder, accepted a custom path containing spaces, and preserved a changed option on Back. The native desktop preview opened with a 1016 × 679 outer frame at 96 DPI and passed the resize-style, maximize, restore, and minimize checks.
- The temporary install probe stopped before installation because this account already had a CDM native messaging registration. End-to-end install, upgrade, both uninstaller data choices, second-account isolation, and the multi-DPI sweep still need an isolated Windows account or VM.
