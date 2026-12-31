# Changelog

All notable changes to cdm are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).
The sections below preserve the curated release history. GitHub release notes
list the commits between release tags.

## [Unreleased]

### Added

- Named queue controls in the desktop and CLI, with weekdays, overnight windows, date restrictions, sleep inhibition, and hourly or daily transfer quotas.
- Desktop Batch Add with text import and URL ranges. Browser **Download all links with CDM** opens a filterable review with file-type hints for indirect Moodle/LMS links.
- Custom categories, category routing and bulk assignment, live per-download speed limits, and negotiated origin authentication.
- Refresh Download Address for paused and failed HTTP transfers, with replacement capture from the browser and explicit restart when validators differ.
- MD5, SHA-1, and SHA-512 verification alongside SHA-256, and desktop Undo for removing history entries.

### Changed

- IPC v25 adds extended queue records. Earlier queue messages remain available.
- Desktop history loads all pages, and CLI lists show persisted failure reasons.
- Clipboard review and scheduled update modes honor desktop settings.
- Deleting a completed download file uses the OS Trash or Recycle Bin.

## [0.6.2-rc2] - 2026-12-28

_No changes recorded._

## [0.6.2-rc1] - 2026-12-24

_No changes recorded._

## [0.6.1-rc1] - 2026-12-21

_No changes recorded._

## [0.6.0-rc1] - 2026-12-21

### Removed

- Chromium and Firefox offer detected media exclusively through the extension
  toolbar popup. The in-page video pill, legacy player button, and media
  picker in Options have been removed.

## [0.5.1-rc2] - 2026-12-15

_No changes recorded._

## [0.5.1-rc1] - 2026-12-15

### Added

- Windows 11 x64 port: native daemon, CLI, HTTP engine, platform storage, scanner, history import/export, managed updates, browser native host, and the GPUI desktop client.
- Per-user offline Windows setup with a WiX MSI payload, Programs and Features registration, a desktop shortcut, and complete uninstall cleanup.
- Cross-platform release pipeline with Windows build and signing candidates, a qualification gate, Linux package jobs, and one publication step.
- `CDM_WINDOWS_MODE=unsigned` release mode for publishing unsigned Windows installers with signed update metadata until an Authenticode certificate is available.

### Changed

- Pull-request CI builds and verifies the Windows desktop client, Rust suite, and IPC protocol from one test build.
- Windows dependency setup uses pinned tools and shares Cargo caches across CMake and Rust checks.

### Fixed

- Windows downloads keep their file extensions, appear immediately in the desktop list, and resume HTTP transfers after a daemon restart.
- The Windows GUI embeds the Common Controls v6 manifest and uses a portable daylight-time constant.
- Windows Programs and Features registration is retained through updates and removed on uninstall.

## [0.4.2-rc1] - 2026-12-11

### Changed

- Direct Linux CMake installs gracefully stop daemons launched from the target installation before replacing files.
- GitHub release notes list the commits since the previous release tag. This file retains the curated history.

## [0.4.1-rc2] - 2026-12-08

### Removed

- Removed the C browser popup. Browser download confirmation requires a matching `cdm-gui`.

## [0.4.0-rc1] - 2026-12-04

### Added

- SemVer update core (`src/update/`) with pre-release ordering, strict manifest validation, a conditional-GET checker, staged-rollout policy, and an atomic `0600` state file.
- `cdm update status` and `cdm update check [--force]` with offline-safe messaging, interval/jitter, channel, pin, skip, and rollout handling.
- Install-source detection for Debian, RPM, pacman, Flatpak, Snap, AppImage, portable, and source builds, plus package-time markers in DEB, RPM, and Arch packaging.
- `[update]` settings (`mode`, `channel`, `check_interval_hours`, `base_url`, `pinned_version`) and config schema version 3.
- Per-asset SHA-256 and optional signature metadata are validated before an update is offered.
- Daemon-owned periodic update checks on a dedicated low-priority thread, with one notification per version and a persisted `notified_version` in the atomic state file.
- IPC protocol 19 with `MSG_UPDATE_STATUS_V1`, `MSG_UPDATE_CHECK_V1`, the reserved download/apply messages, and the `MSG_UPDATE_AVAILABLE_V1` event, all using length-prefixed JSON.
- A dismissible GUI update banner, a Settings → Updates section with channel/mode/interval controls and manual checks, and `#[gpui::test]` coverage for both. The GUI remains network-free.
- `cdm update download|apply|rollback` for self-managed installs: streaming asset download with the same HTTPS/same-host redirect policy, size and SHA-256 verification (plus optional Ed25519 signatures), tar/tar.gz extraction with a strict path allowlist, atomic `current` symlink activation in a versioned bundle, retained previous versions, and AppImage replacement with a `.previous` copy. Package-managed and source builds are refused with the exact manager/git command.
- A detached `cdm update-helper` restart helper and state-file fields for asset metadata, downloaded/installed/previous versions, and rollback paths.
- A checksum-verified `install.sh` for portable tarball installs, using a versioned `<root>/versions/<version>` layout that the self-updater can apply and roll back.
- Release workflow jobs for the Arch package, portable tarball, AppImage, and update-manifest signing, with every published asset listed in the update feed.
- Binary AUR package (`packaging/aur/cdm-bin`), signed static APT repository tooling, Fedora COPR spec, and a Flatpak manifest for the sandboxed desktop build.
- Phase 6 platform groundwork: OS/architecture/format-aware update asset selection with a `universal` fallback; `msi`, `winget`, `pkg`, `brew`, and `app-bundle` install sources; Windows and macOS update adapter sources; per-user MSI/winget and macOS app/pkg/signing/notarization definitions; and `scripts/gen-appcast.py` for a Sparkle feed derived from the update manifest. Native Windows/macOS builds remain gated on the platform port.
- Phase 7 release hardening: `scripts/verify-release-tag.py` verifies annotated release tags and requires a verifiable signature for stable releases; `scripts/cdm-release tag` signs when a key is configured and refuses an unsigned stable tag; `docs/key-rotation.md` documents rotation and revocation.
- Deterministic CycloneDX SBOM generation (`scripts/gen-sbom.py`), GitHub build-provenance attestations for release files, optional cosign checksum signatures, and `DOWNLOADMGR_REPRODUCIBLE_BUILD` with `SOURCE_DATE_EPOCH` plus `scripts/check-reproducible-build.sh` for two-pass binary comparison.
- Manifest `kill_switch` support in the parser, persisted state, policy decision, CLI status/check output, and apply refusal, alongside staged `rollout` controls exposed as workflow-dispatch inputs.
- Dependabot configuration for GitHub Actions and the `cdm-gui` Cargo workspace, a supported-versions table and response timelines and triage procedures in [SECURITY.md](SECURITY.md).
- A two-minor-line deprecation and compatibility policy (`docs/deprecation-policy.md`); `scripts/version.py` computes `min_supported`, and generated update manifests publish it automatically instead of pinning it to the release version.

### Changed

- The desktop client is rebuilt on `gpui-kit` with embedded Inter and JetBrains Mono fonts, a persistent status bar, one command policy shared by the toolbar, row menus, and keyboard bindings, and platform seams for the desktop opener and IPC transport (Linux X11 and Wayland).

### Removed

- The Spanish translation catalog, `[ui] locale` setting, and GUI language selector. cdm now ships a single English UI; existing `locale` keys in `config.toml` and older JSON exports are accepted but ignored.

### Security

- Stable release tags must have a signature that `git verify-tag` accepts, and update manifests can carry a feed-wide `kill_switch` to pause a bad release without deleting assets.

## [0.3.1-rc1] - 2026-12-03

### Added

- Rust/GPUI desktop client `cdm-gui` for adding single or multiple URLs, managing downloads, queues, history, settings, themes, and settings/history export. `cdm gui` and `cdm ui` exec the sibling binary and report an actionable error when it is not installed.
- IPC framing, daemon state, filtering/search, settings parsing, logging, and theme selection live in pure Rust modules with unit tests; GPUI views remain declarative.
- `cdm config export FILE` and `cdm config import FILE` for versioned, settings-only JSON. Exports omit secrets, imports validate keys and apply through the daemon, and download history stays separate.
- Versioned JSON export/import for settings and optional download history. Secrets are excluded unless `--include-secrets` is explicit, imports back up SQLite before replace, refuse while a download is active, and restore nonterminal jobs as PAUSED.
- Per-download HTTP Basic username/password persistence, plus HTTP and SOCKS5 proxy settings with optional credentials. Credentials apply to metadata probes and download workers.
- Configurable connections per download (1–16, default 8), User-Agent, connect timeout, and transfer timeout.
- Normalized active-URL duplicate detection across CLI, GUI, and browser popup.
- GUI `Remove from list` and confirmed `Delete file` actions, with active downloads refused.
- Named queues with persisted priority (0–1000), concurrency caps, local-time schedules, post-actions, and separate schedule/user pause state. Deleting a queue moves its downloads to Default.
- Categories with persisted names, extension lists, and default folders; automatic destinations route by extension and explicit folders bypass routing.
- CLI and GUI batch URL entry from a file or multiline dialog, with per-line results and 0/1/2 exit status.
- Optional Linux StatusNotifier tray with Pause all, Resume all, Quit, and aggregate progress, plus opt-in GUI clipboard review.
- Optional external antivirus scanner (`[security] scanner_command`) for published HTTP, HLS, and DASH outputs, with quarantine-on-failure and nonretryable `Blocked by scanner` handling.
- System/Light/Dark GUI palettes and a settings selector; Linux System reads the XDG Settings portal.
- Stable `tr()` keys with an installed Spanish catalog; `[ui] locale` takes effect after restart.
- OS-keyring storage for the proxy password when available, with `password = "@keyring"` in `config.toml`. Headless startup falls back to `CDM_PROXY_PASSWORD`, then to no password; `CDM_DISABLE_KEYRING=1` forces the plaintext `0600` fallback.
- `cdm.portable` marker support and `CDM_CONFIG_HOME`, `CDM_DATA_HOME`, `CDM_CACHE_HOME`, `CDM_STATE_HOME`, and `CDM_RUNTIME_DIR` overrides shared by config, daemon, logs, and IPC.
- Opt-in systemd user-unit autostart on Linux (`CDM_AUTOSTART_BACKEND=systemd`) alongside the packaged XDG autostart entry; macOS LaunchAgent and Windows per-user Run-key adapters exist behind the platform layer.
- Per-origin, optional browser-session consent with bounded Cookie/User-Agent/Referer capture. Captured context stays in memory and contextual redirects are refused.
- HTTP(S) link and page context menus, sync-backed byte/extension/MIME filters, and hostname exclusions with deny-wins matching.
- Linux installer flags for Edge, Brave, Opera, and Vivaldi, requiring existing profile roots and the actual extension ID.
- Browser media candidate collection and post-selection offers for HLS, DASH, and direct video, without opening a popup on detection alone.
- Finite HLS VOD parsing/downloading with master selection, AES-128 identity keys, initialization maps, validator-aware private resume state, and optional fixed-argument ffmpeg remux.
- Static single-period DASH parsing/downloading with highest-bandwidth audio/video selection, inherited BaseURL/SegmentTemplate/SegmentList, finite timelines, and optional ffmpeg merge. Missing or failed ffmpeg keeps both tracks and records the companion audio path.
- Metadata probing falls back from a failed HEAD to a bounded GET `Range: bytes=0-0` request; automatic filenames use a safe `Content-Disposition` name and decode URL percent escapes.
- Resume state stores ETag and Last-Modified, restarts from byte zero when a validator changes, and sends `If-Range` for suitable resumed ranges.
- Daemon progress events include received bytes, total bytes, sampled speed, ETA, and an error string; the GUI and browser popup display speed and ETA.
- Paginated history beyond the legacy 200-row list, with a bounded GUI window and `cdm cli list` offset, limit, and status filtering.
- `CHANGELOG.md` as the single release-notes source, with version bumps snapshotting the `[Unreleased]` section and never rewriting older entries.
- `scripts/gen-update-manifest.py` to generate schema-validated update manifests for each channel, OS, and architecture from a release asset directory.

### Changed

- The desktop client moved from the in-tree C/Nuklear implementation to the separate Rust/GPUI binary. The C binary still dispatches `cdm gui`/`cdm ui`; the browser confirmation popup remains C/SDL2.
- CMake keeps the Rust client opt-in with `-DDOWNLOADMGR_BUILD_RUST_GUI=ON`; DEB and RPM packages enable it and include the Rust toolchain in dependency scripts and CI.
- Added a CI Rust GUI job (format, lint, tests) and enabled the GUI in the Fedora RPM dry run and both release package jobs; release workflows target Fedora 44 instead of the end-of-life Fedora 41 image.
- Distro packaging validates that DEB/RPM artifacts contain `cdm-gui`; Debian package architecture names are mapped from the build processor instead of hard-coded `amd64`.
- Generated `FieldMeta` metadata drives settings labels, ranges, and apply hints from `config/schema.toml`.
- The external site downloader was removed. Direct video, HLS, and DASH remain supported.
- SQLite schema retains legacy `site_grab` columns for upgrades; legacy site messages are disabled and old records fail clearly when resumed.
- Versioning and release metadata use `scripts/version.py` as the only parser of `.release.toml`; runtime, package, Arch, and extension encodings are generated from one resolved release.
- Release bumps add one changelog section and stop rewriting historical version strings in documentation; the release body is taken from the matching changelog section.

### Fixed

- Unknown-size whole-file transfers, stale chunk state after parallel fallback, and the rebalance callback race.
- The Windows mutex-destroy declaration now matches its implementation.
- CLI add fails when the daemon rejects it, and repeated `--header` values survive IPC serialization.
- Zero-duration DASH Period starts such as `PT0.0S` are accepted.
- Terminal-state removal now waits for the worker join under the ASan scheduler gate.

### Removed

- The external site downloader and its runtime integration.

### Security

- Ordinary settings/history exports exclude secrets; `--include-secrets` is explicit.
- Scanner command and arguments are included in JSON only with `--include-secrets`.
- Captured browser context stays in memory and is not persisted beyond the `requires_browser_context` flag.

[Unreleased]: https://github.com/ast4alys/cdm/compare/v0.6.2-rc2...HEAD
[0.6.2-rc2]: https://github.com/ast4alys/cdm/releases/tag/v0.6.2-rc2
[0.6.2-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.6.2-rc1
[0.6.1-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.6.1-rc1
[0.6.0-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.6.0-rc1
[0.5.1-rc2]: https://github.com/ast4alys/cdm/releases/tag/v0.5.1-rc2
[0.5.1-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.5.1-rc1
[0.4.2-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.4.2-rc1
[0.4.1-rc2]: https://github.com/ast4alys/cdm/releases/tag/v0.4.1-rc2
[0.4.0-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.4.0-rc1
[0.3.1-rc1]: https://github.com/ast4alys/cdm/releases/tag/v0.3.1-rc1
