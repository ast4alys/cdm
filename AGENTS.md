# AGENTS.md

`cdm` is a C11 download manager released for Linux, with a Windows 11 x64 port under qualification. macOS remains on the roadmap. One `cdm` binary dispatches `daemon`, `cli`, `gui`/`ui`, and `browser install` from `src/main.c`. The separate Rust/GPUI client `cdm-gui` provides the desktop and browser offer windows. `cdm_native_host` handles browser messaging and launches `cdm-gui --offer <id>`.

## Agent working files

- `AGENTS.md` is the only tracked file dedicated to agent instructions or agent work.
- Keep agent-only prompts, task briefs, implementation plans, draft designs,
  architecture sketches, and review notes outside the tracked tree. Use the
  ignored `/.local-docs/` directory when local files are useful. Keep these
  artifacts out of commits and pull requests, including under `docs/`.
- Preserve maintained project documentation, including contributor guides,
  architecture references, and release and verification records. Review staged
  files for agent-only artifacts before committing.

## Build and verify

Use the build commands below on Linux. On Windows, follow the
[Windows contributor guide](packaging/windows/README.md) for native toolchain
setup, clean builds and packaging. Use the [Windows VM test guide](packaging/windows/README.md#vm-smoke-tests)
for installer and browser qualification.

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

- `BUILD_TESTING=ON` requires Criterion. A fresh configure builds tests by default; an existing `build/` may have it cached `OFF`, so reconfigure or use a new directory.
- Python 3 is required for **every** build (browser-extension bundling), even with `BUILD_TESTING=OFF`. Node is optional and only gates the two JS tests. Media builds link libavformat, libavcodec, and libavutil. The portable foundation-only build on Linux omits the media runtime.
- `scripts/version.py` is the only reader of `.release.toml`; it generates `cdm_version.h` and emits the C/Rust/JSON/package encodings. Use `python3 scripts/version.py check` to verify checked-in version references.
- The Rust client is built only with `-DDOWNLOADMGR_BUILD_RUST_GUI=ON`, which requires cargo (Rust 1.85+). The DEB, RPM, and Arch packages enable it and install `cdm-gui`. Both `cdm gui` and browser offers require a matching `cdm-gui` at runtime. `cmake --preset dev` enables the GUI, tests, and debug symbols; `cmake --preset core` builds without Rust.
- Single test: `ctest --test-dir build -R test_db --output-on-failure`. For Criterion filtering, run the binary directly: `build/tests/test_db --filter 'pattern'` (note `test_dash`/`test_hls` are built at `build/`, not `build/tests/`).
- Run one Python integration test directly with the binary: `python3 tests/test_cli_list.py build/cdm`.
- Sanitizers: `-DDOWNLOADMGR_SANITIZER=address|undefined|thread` (GCC/Clang only).
- System libcurl is the default. `-DDOWNLOADMGR_USE_SYSTEM_CURL=OFF` fetches pinned curl from Git, so it needs network access.
- Warnings are on by default (`-Wall -Wextra -Wpedantic`) but are not errors.

- A direct Linux `cmake --install` gracefully stops daemons running from the destination executable before replacing files. `DESTDIR` installs skip this step.

## Tests

- The full Linux desktop build registers 80 CTest targets with Python, Node.js, and Criterion installed. C/Python/JS tests use loopback or mocks and require no external network.
- Integration tests isolate state with temp `HOME`, `XDG_RUNTIME_DIR`, and `DOWNLOADMGR_ROOT`, and start the daemon with a pty. This matters: `cdm daemon` double-forks and detaches when stdin is not a TTY, so a plain background launch from a script will lose the process.
- New C tests go in `tests/CMakeLists.txt` `TEST_SOURCES`; Python/Node tests are registered there too and skipped when the interpreter is absent. Some tests compile extra source files or use linker wrapping (`test_scheduler`), so follow the existing per-test branches.

## Architecture notes

- Daemon owns the in-memory queue, SQLite DB, IPC socket, scheduler threads, and curl workers. CLI, the Rust GUI, the browser popup, and the native host are IPC clients; do not bypass IPC to mutate daemon state.
- OS-specific code belongs behind `src/platform/*`. Linux assumptions (`fork`, `flock`, Unix sockets, XDG paths, libnotify) are pervasive; don't claim portability without an adapter.
- IPC wire format is defined in `src/platform/ipc_protocol.h` and `src/platform/ipc_socket.c`. The C and Rust clients currently use v25. Keep [the IPC reference](docs/ipc.md) aligned with `IPC_PROTOCOL_VERSION` in the header. Never append fields to an existing wire struct—add a new message type or versioned payload.
- Schema changes live in `src/persistence/db.c` migrations; bump `PRAGMA user_version` and handle existing installs.
- Shared extension code lives in `browser/shared/`. CMake validates the browser overlays and assembles loadable directories and ZIPs under the build tree's `browser/` directory via `browser_extension_bundle`.
- Vendored libraries are in `src/vendor/` (cJSON and tomlc17). Avoid adding new third-party dependencies.

## Runtime state

- Linux defaults are `~/.config/cdm/config.toml` and `~/.local/share/cdm/downloads.db`. XDG and `CDM_*_HOME` overrides and portable installs can change these paths.
- Linux IPC socket: `cdm.sock` in `CDM_RUNTIME_DIR` or `XDG_RUNTIME_DIR`, with `$HOME/.local/share/cdm/ipc.sock` and per-user `/tmp` fallbacks. Windows uses a same-user named pipe. Use `cdm doctor` to report the resolved endpoint and state paths.
- `DOWNLOADMGR_ROOT` is a safety boundary for allowed download/import paths (defaults to `$HOME`), not the config/DB location; tests set it alongside `HOME`. Missing or malformed config silently falls back to defaults.

## Release and CI

- Version lives in `.release.toml` and is mirrored into README, CONTRIBUTING, release docs, PKGBUILD, both browser manifests, `install.sh`, the AUR/Fedora packaging metadata, and the Rust crate. Change it only via `./scripts/cdm-release bump rc [N]|rcreset|stable|patch|minor|major` (or `scripts/sync-release-version.py`); `tests/test_release_bump.py` enforces consistency.
- CPack derives package versions from `.release.toml`. Configure with `-DCMAKE_INSTALL_PREFIX=/usr` before building DEB/RPM, and build on the target distro for correct library deps.
- Release workflow only publishes tags matching the resolved `.release.toml` version from a commit on `main`. It generates GitHub release notes from the commit range between release tags. Version bumps continue to maintain the curated `CHANGELOG.md`.
- The default **Release** workflow publishes Linux packages plus an unsigned Windows setup in one tag run; Linux packages carry detached GPG `.sig` files. The signed Windows candidate/qualification flow is retained in `.github/workflows/release-signed.yml` for when an Authenticode certificate is available. See [Windows packaging](packaging/windows/README.md).
- The CI metadata job fails on a dirty working tree or stray `*.deb`, `*.rpm`, `SHA256SUMS*`, `*.orig`, `*.rej`, `*.tmp`, `*.swp`, or `cosign.key`. Clean these before finishing.

## CI/CD & Release Pipeline Protection

These rules apply to every automated coding agent, including Codex, OpenCode,
and Claude Code.

- Do **not** modify, simplify, bypass, or refactor `.github/workflows/*` or
  `.github/actions/*` unless the user explicitly asks for a CI/CD change in the
  current prompt.
- Keep `ci.yml` independent of `package-checks.yml`. PR CI uses a shared
  build-input check, Linux **Verify**, and standalone **Windows CI**. Keep the
  documentation exceptions for browser integration and daemon autostart and the
  full Linux regression on manual and reusable runs. Keep RPM, Arch, and WiX
  installer builds out of PR CI.
- Keep Windows PR CI to one test-enabled native desktop build. Share the Cargo
  target directory and debug profile across CMake and the Rust checks. Preserve
  the managed-update, full CTest, protocol, staging, and Rust checks.
- Preserve tag and main-ancestry verification, candidate provenance, Windows
  qualification bound to the exact signed installer digest, the signed update
  feed, and release attestations. Keep `scripts/verify-release-tag.py` and
  `scripts/verify-windows-release.py` as required release gates.
- Keep `signing-input: true` Windows builds clean and uncached, with pinned
  tool versions and a vcpkg bootstrap from the manifest baseline. Preserve
  locked Cargo builds, commit-derived `SOURCE_DATE_EPOCH`, and
  `DOWNLOADMGR_REPRODUCIBLE_BUILD=ON` for publication binaries.
- Preserve the cache key structure, restore prefixes, read-only publication
  caches, and input-derived invalidation when changing dependency manifests
  (including `vcpkg.json`, `Cargo.lock`, or `packaging/deps/*`), CMake presets,
  or release scripts. Keep weekly runner image revisions out of cache keys.
  Run `python3 -B scripts/version.py check` and
  `python3 -B tests/test_release_bump.py` for those changes.
- Keep action revisions and distribution container images pinned, and preserve
  least-privilege permissions, timeouts, and serialized publication. Validate
  workflow and composite YAML and every reusable workflow contract before
  completing an explicitly authorized pipeline change.

## Docs

- Protocol: `docs/ipc.md`; media engines: `docs/media.md`; browser setup/limits: `docs/browser-integration.md`; platform guides: [documentation index](docs/README.md); release gates: `docs/RELEASE_CHECKLIST.md`; curated release history: `CHANGELOG.md`. Hardening: `docs/key-rotation.md`, `SECURITY.md`, `docs/deprecation-policy.md`, `docs/reproducible-builds.md`.
- Distribution: `install.sh` (checksum-verified portable install), `packaging/tarball/` (self-update bundle), `packaging/appimage/`, `packaging/aur/cdm-bin/`, `packaging/apt/` (signed static repo), `packaging/fedora/` (COPR spec).
- `.release.toml` is parsed only by `scripts/version.py`; update manifests come from `scripts/gen-update-manifest.py` and `packaging/update-manifest.schema.json`.
- `PROJECT_CONTEXT.md` is a gitignored local audit snapshot and is stale in places (test counts, protocol version). Treat code and config as the source of truth.

## Rust GPUI Frontend (`cdm-gui/`)
- **Scope Boundary:** The Rust client provides the desktop UI and browser offer window. Do NOT bypass IPC to mutate daemon state. Keep the C daemon, engine, CLI, and native host working. Keep `cmake --build build && ctest --test-dir build` intact.
- **Reference Sources:**
  - IPC wire format & socket protocol: `docs/ipc.md`, `src/platform/ipc_protocol.h`, `src/platform/ipc_socket.c`.
  - Browser popup behavior: `cdm-gui/src/offer.rs` and `cdm-gui/src/ui/offer.rs`.
  - Fonts: Use the bundled Inter and JetBrains Mono faces in `assets/fonts/`; do not add host font discovery.
- **Feature locations:** `ui/queues.rs` manages named queues, schedules, quotas, and completion actions. `ui/batch.rs` and `model/batch.rs` handle URL ranges, text-file import, and browser **Download all links with CDM** review, including Moodle/LMS hints. `model/clipboard.rs` validates URLs for optional clipboard review. `ui/bandwidth.rs` contains desktop bandwidth controls, and `ui/refresh.rs` supplies the shared address-recovery dialog for the desktop list and Offer window.
- **Download options:** The daemon persists failure details and per-job limits. CLI and GUI add requests support Basic and negotiated origin authentication. Browser-captured session values use a separate in-memory path.
- **Verification Loop:** After every change in `cdm-gui/`, run `cargo fmt --check`, `cargo clippy`, and `cargo test` inside `cdm-gui/`. Fix all compiler warnings before finishing a turn.
- **Blind-UI Rules:**
  - Keep all IPC framing, state management, filtering/search, and config parsing in pure Rust modules (`cdm-gui/src/ipc/`, `cdm-gui/src/model/`) with unit tests.
  - Keep `gpui::Render` views (`cdm-gui/src/ui/`) declarative and thin—never embed socket I/O or business logic inside `render()`.
  - Write `#[gpui::test]` headless interaction tests for dialogs, category filters, and search inputs.

## GPUI Kit (`cdm-gui`)
- Always load and follow the `gpui-kit` and `gpui-kit-design-guides` skills before modifying `cdm-gui/src/`.
- Import GPUI primitives from `gpui_kit::*` and styled controls from `gpui_kit::component::*` (`Button`, `Progress`, `Input`, `Table`, `Dialog`, `Label`, `IconName`).
- Initialize windows exclusively via `gpui_kit::application().with_assets(gpui_kit::assets::AllAssets)`, `gpui_kit::init(cx)`, and `gpui_kit::open_window(...)`. Use `AllAssets` because the row/category icons come from the full Lucide catalog, not the default component subset.
- Keep platform branches out of `src/ui/` and `src/model.rs`: desktop opening belongs in `src/platform.rs`, and socket/transport details belong in `src/ipc/transport.rs` (see [desktop platform boundaries](CONTRIBUTING.md#desktop-platform-boundaries)).
- For UI tests, use `gpui-kit` headless UI integration testing (`#[gpui_kit::test]` / `TestAppContext`) and keep `cargo test -p cdm-gui` passing offline.
