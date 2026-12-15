# Native Windows port implementation plan

**Goal.** Ship cdm for standard-user Windows desktops while continuing to ship Linux from the same tree. The first usable milestone is a CLI download that survives a daemon restart. The release milestone adds the desktop, browser offers, media, and a tested upgrade path.

**Basis.** Source review at `a7070b4`, read alongside [the original platform design](../../platform-port.md) and [the GUI boundaries](../../ui/cross-platform.md). This is a proposed execution order. Native builds, interactive checks, and installer trials are future gates. The existing Linux build directory listed 74 CTest entries during review. That is a discovery count only.

**Proposed first target.** Windows 11 x64, local NTFS, a per-user background daemon, and the existing per-user WiX MSI design. Start with clang-cl, Ninja, Windows SDK, an MSVC-compatible x64 dependency set from a pinned vcpkg baseline, and the Rust MSVC target. Confirm the combination in phase 1 before committing to a compiler support promise. Qualify ARM64 separately before advertising its artifacts. Defer portable ZIP distribution until its update and recovery gate passes. Windows 10, network destinations, and other filesystems need their own qualification if product scope expands.

## Findings that change the old plan

| Area | Current tree | Consequence |
|---|---|---|
| Build and tests | `CMakeLists.txt` requires pkg-config/libnotify and builds engine, update and platform sources together in `downloadmgr_core`. All presets select Unix Makefiles. The Rust staging paths omit the executable suffix. The workflows use Ubuntu. | A CLI-only switch for Rust still compiles the POSIX update and media code. Start with real library components and native tests, then assemble the production entry point. |
| OS primitives | `src/platform/thread.c`, `bandwidth.c`, `secrets.c`, and `daemon_autostart.c` have Windows paths, including Credential Manager and the HKCU Run key. `file_io.c` uses ANSI APIs and lacks the Windows directory-creation implementation. `diskspace.c` returns false on Windows. `paths.c` selects AppData but creates parents using POSIX conventions. | Reuse and test each implementation. Config, queue destination validation, file creation and quarantine must agree on the same resolved path. |
| Daemon and protocol | `ipc_socket.h` exposes integer descriptors and POSIX PID types. `ipc_socket.c` combines connection management, parsing, dispatch and event subscriptions. `ipc_protocol.h` defines v21, a 32,768-byte frame ceiling and 1,024-byte path fields. Rust decodes native-layout payloads and command-specific replies. | Extract transport before changing the event loop. A named pipe must pass the existing byte-level fixtures for both clients. |
| Clients and media | Rust uses the unsupported transport on Windows. Open/reveal and storage enumeration have fallback implementations. GUI default destinations and config validation still consult HOME. Windows popup spawn reports process creation, while the Unix path waits for the GUI to signal readiness. `engine_runner.c` dispatches native media and rejects the legacy site-grab flag. | Test the real offer window and native YouTube transfer path. Preserve legacy records and their current behavior. |
| Packaging and updates | WiX, winget templates, install-source detection, a restart helper branch and Win32 activation primitives exist. `src/update/apply.c` stages tar/gzip, while the Windows selector prefers ZIP. The MSI script encodes RCs in the fourth version field, which Windows Installer ignores for upgrades. | Treat MSI upgrades and portable self-update as distinct deliverables. Test RC-to-stable ordering before distributing preview installers. [Windows Installer ProductVersion](https://learn.microsoft.com/en-us/windows/win32/msi/productversion) |

## Shared contracts and verification

- Keep queue, SQLite and scheduler ownership in the daemon. Retain the wire protocol, SQLite migrations, export JSON, media restart state and native-messaging contract. Handle incompatible absolute destinations in imported records explicitly.
- Use UTF-8 in the core and existing serialized fields, UTF-16 at Windows OS boundaries, and 64-bit sizes and offsets. Reject unrepresentable values at entry, before reserving a file or accepting a job. Preserve `DOWNLOADMGR_ROOT` independently of config and DB locations.
- Keep OS code behind C platform interfaces and Rust platform/transport modules. Use the repository’s GPUI skills and verification loop when changing the client. Keep optional runtime tools external.
- For every phase, run the Linux build and full CTest suite. For Rust changes run `cargo fmt --check`, `cargo clippy --all-targets`, and `cargo test` inside `cdm-gui/`. Run the Windows gates on the dedicated Windows machine using the checked-in presets. Record interactive results against a specific build and Windows version.
- Prioritize five failure cases across phases: a junction crossing the download root (2), a stalled subscriber during shutdown (3), a partial transfer larger than 4 GiB (4), a GUI process that starts but never displays the offer (6), and an upgrade interrupted while old binaries are open (7).

## Phase 1 — Native build and test foundation

**Verification at `f86c7bb`.** A clean checkout on Windows 11 x64 build 26300.10251 configured with clang-cl 23.1.7, Windows SDK 10.0.26100.0, Ninja 1.13.2, CMake 4.5.1 and vcpkg baseline `ef7dbf94b9198bc58f45951adcf1f041fcbc5ea0`. The native build and all three CTest checks passed. Both browser ZIPs passed integrity checks, and the staged curl 8.14.1 DLL verified an HTTPS connection through Schannel with default certificate verification. The locked release build passed with Rust 1.100.1 MSVC and GPUI Kit 0.12.0. The staged GUI reported IPC protocol 21, included the Common Controls v6 manifest, and opened and closed a visible desktop window.

**Open verification.** Rust formatting, Clippy and four headless GPUI integration tests passed. The Windows Rust unit run had four failures caused by an unset `HOME` and one path fixture failure caused by Unix separator expectations. Setting `HOME` for the test process cleared the four config failures. The Linux build and full CTest suite still need a Linux runner. Use the repository's root `build-windows-x64` directory for subsequent Windows verification. See the [Windows build instructions](../../../packaging/windows/README.md).

- [x] Add Windows configure/build/test presets in `CMakePresets.json` for a dedicated x64 Windows machine. Split OS dependency discovery, install rules and target source lists in `CMakeLists.txt`. Resolve curl ≥7.60, SQLite ≥3.24, libxml2 ≥2.9 and OpenSSL Crypto through CMake targets. Check curl DLL import definitions and TLS trust. Retain Python extension bundling and run the Node tests.
- [ ] Compile the vendored parsers and a shared component such as the segmenter with C11 atomics and the selected CRT. Build a Windows CTest lane with working assertions. Classify Criterion suites, GNU linker wraps in `tests/CMakeLists.txt`, and Python PTY/Unix socket fixtures. Use native test drivers or injected dependencies where the originals cannot run. Track each behavioral replacement in the owning phase.
- [x] Probe the locked GPUI dependency and toolchain with a release client build and `cdm-gui.exe --ipc-version`. Fix executable staging in `cmake/BuildRustGui.cmake` and its CMake caller. Exercise an actual GPUI window on the target desktop early enough to change toolchain decisions.

**Exit.** A fresh checkout on the Windows machine configures with testing on, builds named production components, executes their tests and validates extension bundles. Record compiler, dependency baseline, Rust toolchain and GPUI probe results. Give later phases explicit build targets for incomplete subsystems.

## Phase 2 — Files, paths, process launch and local state

- [ ] Complete `src/platform/{paths,file_io,diskspace,thread,spawn}.c`. Cover user profile and Downloads resolution, Unicode command-line arguments, executable discovery, time, directory creation, exclusive reservation, positioned writes, durable replacement and free space. Keep file, IPC and child-process handles distinct. Centralize wide-character process creation, argument quoting, inherited handle allowlists, deadlines, exit status and child-tree cleanup.
- [ ] Route destination and import checks in `src/utils/{path,config}.c`, `src/core/queue_manager.c` and `src/persistence/export.c` through one Windows root policy. Check actual parent/target identity at file operations. Specify behavior for junctions, case folding, reserved names, alternate streams, UNC and drive-relative input. Reject unsupported namespaces explicitly.
- [ ] Exercise SQLite open/migrate/reopen, config replacement, log creation/rotation and Credential Manager round trips through the existing persistence and platform interfaces. Respect `CDM_*_HOME` overrides and portable markers. Use isolated test directories and test credentials.

**Exit.** Tests in the style of `test_file_io`, `test_platform_paths`, `test_spawn` and `test_db` pass under a Unicode profile path with spaces. Concurrent writes past 4 GiB land at the expected offsets. Collision, locked file, root escape, child timeout and excessive UTF-8 path length leave user files intact.

## Phase 3 — Same-user daemon, IPC and CLI lifecycle

**Windows verification.** The `windows-x64-lifecycle` preset builds the production daemon and CLI. All seven CTest checks passed on Windows 11 Pro 26H2 (26300.10251). The dispatcher fixture passed 40 consecutive runs, the production lifecycle fixture passed 20 consecutive runs, and the C/Rust version check reported protocol 21. Fresh and migrated SQLite databases passed integrity checks after shutdown.

Two temporary standard-user accounts ran independent daemons with separate state. Windows denied the second account access to the first account's pipe and shutdown event. The first account then queried the same daemon PID and SQLite fixture row from console Session 1 and service Session 0. The duplicate launch in Session 0 created no database. The Linux IPC regression remains deferred to the Linux test host.

- [ ] Extract transport operations from `src/platform/ipc_socket.{c,h}` with the Unix backend passing existing tests first. Retain shared handlers and the 16-client limit. Add an opaque connection type, bounded reads/writes, disconnect, shutdown wakeup and a separate singleton owner.
- [x] Implement a SID-scoped local named pipe and mutex with explicit access control, remote-client rejection, bounded overlapped I/O and cancellation. Verify endpoint ownership on connection. Match singleton scope to the per-user DB across concurrent login sessions. The default pipe descriptor grants broader read access. [Microsoft named-pipe security](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights)
- [x] Port foreground/detached lifecycle, graceful stop, restart, CLI signal/TTY assumptions and PID reporting through `src/{main.c,daemon/daemon.c,cli/cli.c}`. Make status, doctor, log and config commands report native paths and process state. Keep local version/protocol queries usable before daemon startup.
- [x] Add native equivalents of `test_daemon_lifecycle.py`, `test_ipc_socket.c` and protocol-sync coverage. Compare C bytes against Rust fixtures, including padding/offsets, partial headers, unframed replies, malformed lengths, legacy HELLO and event interleaving. Use a real Windows subprocess fixture with private state and deterministic startup/teardown.

**Exit.** The production CLI starts one daemon on demand, lists the empty queue, serves independent clients, stops cleanly and reopens the DB. Race two launches, stall a subscriber and stop during pending I/O. Test two standard-user accounts for isolation.

## Phase 4 — HTTP and persistence milestone

- [x] Connect `src/core/{scheduler,queue_manager}.c`, `src/engine/{segmenter,worker_pool,engine_runner,finalize}.c`, curl, DB and CLI to the verified file/process interfaces. Include per-queue scheduling, bandwidth limits, retries, duplicate detection and cancellation. Check all file-offset conversions for Windows type widths.
- [x] Run a loopback HTTP fixture through the real CLI. Add, pause, shut down, restart, resume and compare the completed hash. Cover servers with and without ranges, incorrect ranges, zero-byte responses, filename collisions, interrupted transfers and disk-full errors. Exercise batch, history, import/export and older DB fixtures.
- [x] Port configured scanner execution and collision-safe quarantine for primary and companion outputs. An error, timeout or locked output must surface a truthful terminal state. Verify headers and credentials stay out of logs and default exports.

**Windows verification at `c88e03e`.** On Windows 11 Pro 26H2 x64 (26300.10251), the non-elevated test session used local NTFS. The `windows-x64-core-check` build passed all six foundation checks. The `windows-x64-lifecycle` build passed all twelve CTest checks, including named-pipe lifecycle and protocol tests.

The production CLI paused a 16 MiB segmented transfer, stopped and restarted the daemon, and resumed the same job at byte offsets 131,072, 4,325,376, 8,519,680 and 12,713,984. The output matched SHA-256 `341aacac661ccb210720bedaa9ead5d668fe5ea41a73532fc147c71e34040df1` and produced one `DONE` history row. The sparse fixture resumed at byte 4,295,950,336, transferred 65,536 bytes and retained its logical length of 4,296,015,872 bytes. A rejected scan emitted `Blocked by scanner`, persisted `ERROR` and emitted zero `Done` events.

**Linux regression gate.** The Linux build and full CTest run remain open.

**Exit — CLI alpha.** A standard user completes a segmented HTTP download across a restart with matching bytes and one history entry. Repeat with offsets beyond 4 GiB using a bounded fixture. An unsuccessful scan cannot produce a successful completion event.

## Phase 5 — Native media and external tools

- [x] Replace private staging, locks, restart journals and final publication in `src/engine/{hls,dash,youtube_download,youtube_transfer}.c` using the phase 2 primitives. Preserve `youtube_sabr.c` decoding and the current browser-context recovery semantics.
- [x] Finish `spawn.c` ffmpeg probe, remux, merging and queue post-actions. Use the configured executable and shell-free argument vector. Map supported desktop/power actions to their Windows equivalents and surface denial. Preserve existing missing-tool behavior and cleanup after pause, cancel and timeout.
- [x] Adapt the HLS/DASH localhost drivers and YouTube/SABR fixtures for Windows. Exercise simultaneous jobs, restart with partial staging, missing ffmpeg, audio/video companions and scanner rejection. Test the existing disabled-site-grab result for legacy rows.

**Windows verification.** All 20 lifecycle CTest checks passed on Windows 11 26H2 x64 (26300.10251) with clang-cl 23.1.7. Loopback fixtures verified an HLS audio remux and a DASH audio/video merge with FFmpeg and ffprobe 9.1. With FFmpeg unavailable, HLS and DASH retained the original bytes. The queue fixture verified one command per completed cycle, literal arguments, and diagnostics for mocked sleep and shutdown denials.

**Open qualification.** The full Linux regression and live sleep and power-off in a disposable Windows VM remain open.

**Exit.** Native fixtures reproduce the Linux output and recovery behavior. No canceled job leaves a helper running or overwrites another job’s output.

## Phase 6 — Desktop, browser offers and login integration

The desktop work can begin after phase 3. Full media-offer acceptance needs phase 5.

- [ ] Implement Rust pipe transport in `cdm-gui/src/ipc/transport/`; adapt sibling discovery in `daemon.rs` and shared destination policy used by `config.rs` and `model.rs`. Complete Windows open/reveal, volume enumeration and offer readiness in `platform.rs`. Retain bundled fonts, GPUI asset setup and thin views. Verify normal launch and event reconnection with a running daemon.
- [ ] Complete binary stdio, concurrent stdin/daemon events, protocol probe, offer-window readiness timeout and absolute sibling discovery in `src/native_host/{main_host,browser_install}.c` and `spawn.c`. Write per-user registry registrations and browser-specific manifests. Start real-browser qualification with Chrome and Firefox, then verify each additional advertised Chromium-family browser. Keep the four-byte prefix, 1 MiB application limit and both extension implementations in sync. [Chrome native messaging](https://developer.chrome.com/docs/extensions/develop/concepts/native-messaging) · [Firefox native messaging](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/Native_messaging)
- [ ] Verify the existing HKCU login toggle. Add the Windows tray and notification adapters behind `tray.h` and `src/utils/notify.c`. Let the per-user daemon own tray lifetime and dispatch actions on its existing owner thread. Verify startup opt-in, Explorer restart, notification denial and operation with the GUI closed.

**Exit — desktop beta.** On an interactive desktop, open the app from its installed path, add and reveal a download, and use tray pause/resume/quit. From each supported browser run capture → offer → confirm/dismiss → progress. Verify host disconnect, expired offers, mismatched GUI protocol, and GUI launch without a ready signal. Check headless GPUI interactions and manually check DPI, keyboard shortcuts and theme.

**Task 7 implementation.** The [desktop staging preset](../../../packaging/windows/README.md#clean-desktop-build-and-tests) is available. The native-host test uses the real staged GUI for the expired-offer case when the Rust target is enabled. Native-host and desktop fixtures share the daemon resource lock. The browser registration fixture uses an isolated registry subtree.

| Qualification area | Result |
| --- | --- |
| Build configuration | CMake generated the desktop and lifecycle configurations on Windows 11 26H2 x64 (26300.10251) with clang-cl 23.1.7, using the worktree based on `75901d8` and cached vcpkg dependencies. CTest listed 23 tests in each configuration. The desktop native-host test includes the staged GUI argument. |
| Staged programs, protocol and fixture results | Pending the full Windows port. |
| Rust and GPUI checks on Windows and Linux | Pending the full Windows port. |
| Standard-user desktop, login, tray and Explorer restart | Pending interactive qualification. |
| Chrome, Firefox, Chromium and Edge | Pending real browser qualification. Record the browser and extension versions, extension ID, registry view and key, and the result for each browser. |
| Phase 5 carryover | Full Linux regression and live sleep and power-off in a disposable Windows VM remain open. |

The desktop beta gate remains open until the deferred checks pass.

## Phase 7 — Installation, updates and release qualification

The public channel is one offline x64 setup EXE. The bundled MSI remains
internal. Winget, portable ZIP, ARM64, and in-app installation are deferred.

- [x] Stage the desktop payload and build a per-user Burn setup using the
  release-derived MSI version. Check RC-to-RC, RC-to-stable and patch ordering.
- [x] Wire managed update discovery to the signed feed and record the MSI
  source beside the installed program. Keep installer upgrades manual.
- [x] Add the unsigned package CI build and inspect the extracted Burn
  manifest, single embedded MSI, and internal cabinet. Record the build
  commit and package versions.
- [x] Wire the Authenticode signing job and SHA-256 qualification gate. Add
  the qualified setup to release checksums, the signed feed, and the download
  page. Retain the existing release tag validation and Linux package jobs.
- [ ] Produce and archive the signed candidate. Run the interactive clean
  offline install, running upgrade and recovery, RC ordering, uninstall,
  second-user and altered-package checks on the candidate.
- [ ] Close the remaining Phase 6 desktop, browser and Linux gates and the
  Phase 5 live power tests, then publish the candidate with reviewed evidence.

Use the [Windows VM test guide](../../windows-testing.md) for the exact
acceptance steps and qualification record. The earlier offline, rollback,
and update fixture runs remain useful evidence for development builds.

**Development verification, 2026-12-14.** The Windows 11 Pro 26H2 VM
(26300.10251) built the desktop and reported protocol 21. All 25 native
CTest cases passed across the first run and the registry-fixture rerun with
scratch HKCU access. Rust formatting and Clippy passed, along with 177 unit
tests, four headless interaction tests, and the three staged-daemon tests
for endpoint identity, listener reconnect, and destination validation. The unsigned `0.4.2-rc1` setup
built from the working tree contained one embedded MSI (`0.4.513`) with an
internal cabinet. Its SHA-256 was
`f47ca74d30515e717fd83507dd79b6431cabb96f8cd8eca5f39576c7a1795d6f`.
