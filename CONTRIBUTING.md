# Contributing to Core Download Manager

cdm releases on Linux. The native Windows 11 x64 port is undergoing release qualification, and macOS is planned. Contributions should include a focused change, a description of its behavior, and the commands used to verify it.

## Windows development

The current release version is `0.6.2-rc2`.

Use the [Windows contributor guide](packaging/windows/README.md#build-prerequisites) to set up the x64 toolchain, build and test from a clean CMake directory. Use the [Windows VM test guide](packaging/windows/README.md#vm-smoke-tests) for install, upgrade, uninstall, and real-browser checks.

## Linux development dependencies

- A C11 compiler (GCC or Clang), CMake 3.20+, Python 3, and pkg-config.
- Development files for libcurl 7.60+, SQLite 3.24+, libnotify, GLib/GIO, OpenSSL Crypto, libxml2 2.9+, libavformat, libavcodec, and libavutil.
- Rust 1.85+ with Cargo to build the `cdm-gui` desktop client. The DEB, RPM, and Arch packages include `cdm-gui`. A current toolchain from [rustup](https://rustup.rs/) is the simplest way to get one. The desktop client also needs the X11/Wayland development headers for xkbcommon, xcb, Wayland, fontconfig, and FreeType. Node.js enables the browser JavaScript tests.
- Optional: libsecret 0.18+ to store the proxy password in the desktop keyring. Without it, cdm uses `CDM_PROXY_PASSWORD` or the plaintext `0600` config fallback.
- Criterion when configuring with `-DBUILD_TESTING=ON`.
- Git and the `file` utility (CPack uses `file` to discover package dependencies).

The distro dependency scripts show the package names for [Debian and Ubuntu](packaging/deps/deb.sh), [Fedora](packaging/deps/rpm.sh), and [Arch](packaging/deps/arch.sh). Run a script only if you want it to install packages on your machine. The RPM and Arch scripts prepare package builds without Criterion; install that library separately to run the C test suite.

## Clone, build, and test on Linux

```sh
git clone https://github.com/ast4alys/cdm.git
cd cdm
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

The `dev` preset is `CMAKE_BUILD_TYPE=Debug`, `BUILD_TESTING=ON`, and `DOWNLOADMGR_BUILD_RUST_GUI=ON`. `cmake --preset core` builds the C core without a Rust toolchain. Project warnings are on by default and can be disabled with `-DDOWNLOADMGR_ENABLE_WARNINGS=OFF`. GCC and Clang builds accept `-DDOWNLOADMGR_SANITIZER=address`, `undefined`, or `thread`.

The C build produces the daemon, CLI, and native messaging host without Cargo. The desktop and browser offer windows use the Rust client. Add `-DDOWNLOADMGR_BUILD_RUST_GUI=ON` to build and install the Rust/GPUI desktop client as `cdm-gui` next to `cdm`; without it, `cdm gui` reports that `cdm-gui` is missing. The DEB, RPM, and Arch packages enable this option.

The executable is `build/cdm`; the native messaging host is `build/cdm_native_host`; the desktop client, when enabled, is `build/cdm-gui`. To install from source using the configured prefix:

```sh
cmake --install build --prefix /usr/local
```

The XDG autostart entry is installed under `/etc/xdg/autostart`, so a system-wide install may require elevated privileges. A direct Linux install stops daemons running from the target `cdm` path and waits for them before copying files. The next normal launch starts the updated daemon. `DESTDIR` staging skips the shutdown. See [daemon startup](docs/daemon-autostart.md).

## Desktop client checks

Run the Rust checks from `cdm-gui/` before opening a pull request:

```sh
cargo fmt --check
cargo clippy --all-targets --locked
cargo test --locked
```

Keep socket I/O, framing, filtering, and config parsing in the pure Rust modules with unit tests; keep GPUI views thin. CI runs these checks on every pull request and push to `main` or `dev`.

## Browser and IPC checks

Install Node.js to enable the browser JavaScript tests. Run the focused
browser and protocol tests from the repository root after building.

```sh
ctest --test-dir build --output-on-failure -R 'test_browser_|test_youtube_sabr_capture|test_ipc'
python3 -B tests/test_ipc_protocol_sync.py build/cdm-gui
```

Use the [extension development guide](docs/browser-integration.md#build-the-extensions-for-development)
to load the bundled extensions and test real browser handoffs.

## Repository layout

- [`src/`](src/) contains the C entry point, CLI, daemon, download engines, platform adapters, and SQLite persistence.
- [`cdm-gui/src/`](cdm-gui/src/) contains the Rust/GPUI desktop client and browser Offer window, with IPC, model, and view modules.
- [`browser/shared/`](browser/shared/) contains common extension code. The Chromium and Firefox directories provide browser-specific overlays.
- [`tests/`](tests/) contains C, Python, and JavaScript tests. Rust tests live in the desktop crate.
- [`docs/`](docs/README.md) indexes user, developer, and maintainer guides. Release packaging lives under [`packaging/`](packaging/README.md).

Release and packaging procedures are in the [maintainer guides](docs/README.md#maintainers--releases).

## Desktop platform boundaries

Keep OS-specific desktop behavior in `cdm-gui/src/platform.rs` and local
socket or named-pipe transport in `cdm-gui/src/ipc/transport.rs`. The daemon
owns the single-instance lock, download state, and scheduler. On Linux, smoke
test startup, search, and dialog dismissal in both an X11 and a Wayland session.

For tray changes, verify that Pause all, Resume all, and Quit work with the
desktop window closed. On Linux, check the progress tooltip and verify the
daemon still serves downloads without a session bus or with
`DOWNLOADMGR_ENABLE_TRAY=OFF`. For Windows, use the
[VM smoke tests](packaging/windows/README.md#vm-smoke-tests).

## Submit a change

Follow the [Code of Conduct](CODE_OF_CONDUCT.md). Keep commits focused and update documentation when behavior changes. Before opening a pull request, build the affected targets and run relevant tests. Describe what changed, why, and how it was checked. For security reports, use the private route in [SECURITY.md](SECURITY.md) instead of a public issue.
