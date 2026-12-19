# Core Download Manager (cdm)

[Project website](https://opu-hossain.github.io/cdm/) · [Downloads on GitHub](https://github.com/opu-hossain/cdm/releases)

cdm is a download manager with a C11 core, a Rust/GPUI desktop client, and optional Chromium and Firefox browser integration. The current `v0.5.1-rc2` release supports Linux. A native Windows 11 x64 port ships as an unsigned installer while code signing is pending. macOS is planned.

## Status

The current release is [`v0.5.1-rc2`](https://github.com/opu-hossain/cdm/releases/tag/v0.5.1-rc2) on GitHub Releases. It provides Linux DEB, RPM, Arch, AppImage, and portable tarball assets, an unsigned Windows setup EXE, a checksum-verified `install.sh`, update manifests, a CycloneDX SBOM, and GitHub build provenance. Signed APT and Fedora COPR channels are published when their repository credentials are configured. Stable tags require a verified signature. See the [changelog](CHANGELOG.md), [key rotation](docs/key-rotation.md), and [reproducible builds](docs/reproducible-builds.md).

When a release includes Windows, download `cdm-<version>-windows-x86_64-setup.exe`
from that release. The installer is not Authenticode-signed yet, so Windows
SmartScreen may show a warning; the release notes list the setup SHA-256, and
you can verify it against `SHA256SUMS.txt`. Run the setup from your Windows
account, then launch cdm from Start.
The same offline wizard upgrades an existing installation when you run a newer
setup. On the first setup page, enable **Add cdm to my PATH** if you want to use the
CLI from a new terminal. Choose **Browser setup** after installation to load
the bundled extensions in Chrome, Edge, or Firefox.

To build the port from source, follow the [Windows contributor guide](packaging/windows/README.md).
For extension activation, see the [Windows browser setup guide](docs/browser-integration.md#register-on-windows).

The download engine, SQLite persistence, and IPC contracts are platform-neutral, with OS-specific code isolated behind the `src/platform/*` interfaces. The [platform port plan](docs/platform-port.md) tracks remaining work and acceptance gates. Supported browser extensions are loaded as unpacked or temporary extensions.

## Features

- **Reliable downloads:** HTTP(S), segmented transfer, resume with ETag/Last-Modified checks, retries, SHA-256 verification, speed limits, and HTTP/SOCKS5 proxies.
- **Organization:** SQLite history, named queues with schedules and optional completion actions, and categories that route files into folders.
- **Desktop GUI:** A Rust/GPUI client (`cdm-gui`) for adding single or multiple URLs, managing downloads and queues, viewing speed and ETA, searching history, and choosing Light/Dark/System theme. `cdm gui` launches the matching `cdm-gui` (same IPC protocol) from `$CDM_GUI_BINARY`, the directory containing `cdm`, or `PATH`.
- **CLI:** Add, pause, resume, cancel, list, and export/import settings and history as JSON.
- **Browser handoff:** Optional Chrome/Chromium and Firefox extensions offer supported downloads for confirmation; filters, context menus, and optional site-specific browser-session sharing are available.
- **Video:** Download videos from the in-page control, including available YouTube resolutions and supported streaming video. See [video downloads](#video-downloads).
- **Desktop extras:** On-demand or login-started daemon, notifications, optional tray and clipboard review, and an optional external antivirus scanner.

## Install a release

### Portable tarball or AppImage

`install.sh` installs the published tarball into a versioned tree and verifies
its SHA-256 against the release's `SHA256SUMS.txt` before extracting anything:

```sh
curl -fsSLO https://github.com/opu-hossain/cdm/releases/download/v0.5.1-rc2/install.sh
chmod +x install.sh
./install.sh --prefix "$HOME/.local"
~/.local/bin/cdm gui
```

The default prefix is `/usr/local`. The version is pinned to the release that
published the script, and `--version`, `--prefix`, and `--root` override it. The
resulting `<root>/versions/<version>` + `current` layout supports
`cdm update apply` and `cdm update rollback`.

Download the AppImage directly if you prefer a single file:

```sh
curl -fsSLO https://github.com/opu-hossain/cdm/releases/download/v0.5.1-rc2/cdm-0.5.1-rc2-linux-x86_64.AppImage
chmod +x cdm-0.5.1-rc2-linux-x86_64.AppImage
./cdm-0.5.1-rc2-linux-x86_64.AppImage
```

AppImage installs are replaced in place by `cdm update apply` with a
`.previous` copy retained for rollback.

### Arch Linux

Install the published package directly:

```sh
sudo pacman -U https://github.com/opu-hossain/cdm/releases/download/v0.5.1-rc2/cdm-0.5.1-rc2-linux-x86_64.pkg.tar.zst
```

The binary AUR package (`cdm-bin`) and the in-repo `packaging/arch/PKGBUILD`
track the same release.

### Flatpak

The Flatpak manifest lives in `packaging/flatpak/`. Build and install it with
`flatpak-builder` from the repository; see
[`packaging/flatpak/README.md`](packaging/flatpak/README.md).

## Build presets

`CMakePresets.json` selects the common configurations, including the Rust/GPUI client:

```sh
cmake --preset dev      # Debug, tests, and cdm-gui in ./build
cmake --build --preset dev
ctest --preset dev      # when the Python/Criterion tools are installed

cmake --preset core     # daemon/CLI only, no Rust toolchain
cmake --preset package  # Release, /usr prefix, cdm-gui, reproducible flags
```

`dev` is the recommended local loop. `core` is for headless or minimal builds. `package` matches what distro packaging does; add `cpack --config build-package/CPackConfig.cmake -G DEB` (or RPM) afterwards.

## Install a locally built package

Run these commands from the repository root after installing the build dependencies in [CONTRIBUTING.md](CONTRIBUTING.md). The commands build from this checkout; they do not depend on a published release asset. The DEB, RPM, and Arch packages include `cdm-gui`, so those builds also need a current Rust toolchain (1.85 or newer, for example through `rustup`). Local CPack artifacts take their version from [`.release.toml`](.release.toml) and are named `cdm-<version>-Linux.deb` and `cdm-<version>-Linux.rpm`; the examples below use `0.5.1-rc2`, so adjust them if your checkout pins a different version. Published release assets use architecture-suffixed names instead, such as `cdm-0.5.1-rc2-linux-amd64.deb`, `cdm-0.5.1-rc2-linux-x86_64.rpm`, and `cdm-0.5.1-rc2-linux-x86_64.pkg.tar.zst`.

### Debian or Ubuntu

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build && cpack --config build/CPackConfig.cmake -G DEB
sudo apt install ./cdm-0.5.1-rc2-Linux.deb
```

### Fedora or RHEL

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build && cpack --config build/CPackConfig.cmake -G RPM
sudo dnf install ./cdm-0.5.1-rc2-Linux.rpm
```

### Arch Linux

The release helper builds an Arch package from this checkout and leaves it in `packaging/arch/`. The PKGBUILD builds the C core and `cdm-gui`.

```sh
./scripts/cdm-release arch
sudo pacman -U "$(find packaging/arch -maxdepth 1 -name 'cdm-*.pkg.tar.zst' ! -name '*-debug-*' -print -quit)"
```

## Install from source

CDM remuxes HLS, DASH, and adaptive YouTube media in process with libavformat.
Linux builds require the libavformat, libavcodec, and libavutil development
libraries. Portable tarballs require the matching shared-library ABI on the
target system.

Install the build dependencies for your Linux distribution first. The package
lists and helper scripts are in [CONTRIBUTING.md](CONTRIBUTING.md#development-dependencies).
These commands install cdm system-wide under `/usr/local`; the install also
writes `/etc/xdg/autostart/cdm-daemon.desktop`, so it needs administrator access.
Before replacing an existing installation, CMake stops any CDM daemon running
from that install path and waits for it to exit. The next normal launch starts
the updated daemon.

```sh
git clone https://github.com/opu-hossain/cdm.git
cd cdm
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build -j
sudo cmake --install build
/usr/local/bin/cdm daemon status
/usr/local/bin/cdm gui
```

Run the daemon and GUI as your normal user, without `sudo`. A graphical session
with XDG autostart starts the daemon at the next login; the CLI and GUI can also
start it on demand. Browser integration needs a separate extension install and
per-user native-host registration; see [browser integration](docs/browser-integration.md).
To build and run the test suite before installing, follow
[CONTRIBUTING.md](CONTRIBUTING.md#clone-build-and-test).

## Quick start

```sh
cdm gui
cdm cli add https://example.invalid/file.zip ~/Downloads
cdm cli list --limit 20
cdm config get downloads.max_concurrent
cdm config set downloads.max_concurrent 6
cdm config check
cdm config export cdm-settings.json
cdm daemon status
cdm log tail -n 50
```

Replace the `example.invalid` URL with a real file URL. The optional argument to `cdm cli add` is a **directory**. Run `cdm cli` without a subcommand to see all CLI commands and flags. `cdm log path` lists each process log destination and `cdm log tail` reads the daemon log without requiring a running daemon; `cdm doctor` prints version, platform, paths, daemon status, config health, and recent log lines for support; `CDM_LOG_LEVEL=debug cdm daemon` enables one-off verbose logging and `CDM_LOG_NATIVE=1` also sends records to the platform log (`syslog`/`os_log`/`OutputDebugString`). `cdm config` reads and writes the daemon's live settings; the daemon validates and persists them atomically, while the GUI's Settings dialog uses the same path. Configuration lives in `~/.config/cdm/config.toml` (or the platform equivalent), the database in `~/.local/share/cdm/`, and logs in `~/.local/state/cdm/`. A `cdm.portable` marker next to the executable keeps all of them under a sibling `cdm-portable/` tree; `CDM_CONFIG_HOME`, `CDM_DATA_HOME`, `CDM_CACHE_HOME`, `CDM_STATE_HOME`, and `CDM_RUNTIME_DIR` override individual locations. See [`docs/config.md`](docs/config.md) for every key, default, and range.

## Browser integration

The optional extensions hand supported GET downloads to cdm. Per-origin consent can include bounded Cookie, User-Agent and Referer context; Authorization headers, POST bodies, Blob/data URLs, and browser-internal URLs are unsupported. Browser cancellation is best effort and can leave a partial browser file. See [browser integration](docs/browser-integration.md) for setup and limits.

## Media downloads

Chromium and Firefox detect downloadable audio, video, and supported HLS and DASH streams by default on sites the extensions can access. Start playback and open the toolbar popup, or use **Download with cdm** on the video player. YouTube quality choices update during playback. Choose a file or stream and confirm it in cdm. See [media downloads](docs/media.md) for supported formats.

Browser-captured session values stay in memory. The proxy password uses the OS keyring when one is available (`password = "@keyring"` in `config.toml`), then `CDM_PROXY_PASSWORD`, and only falls back to a plaintext `0600` file on headless systems without a keyring. Cookies and per-download credentials remain plaintext local storage; ordinary JSON exports omit secrets.

## Daemon lifecycle

Graphical sessions with XDG autostart start the packaged daemon at login. `cdm daemon status`, `cdm daemon disable`, and `cdm daemon enable` control the current user's autostart setting. See [daemon startup at login](docs/daemon-autostart.md) for behavior and exit codes.

## Roadmap

- **macOS native port:** add adapters for IPC, daemon lifecycle, filesystem and process primitives, and desktop integration while keeping the download, database, and browser JSON contracts unchanged.
- **Windows release qualification:** verify the signed setup on clean Windows 11 x64 accounts, including upgrades, browser offers and retained download state.
- **Browser extension store packaging:** publish the Chrome/Chromium and Firefox extensions through their stores instead of manual unpacked or temporary installs.

The [platform port plan](docs/platform-port.md) describes the portability boundaries and native acceptance gates.

## License

cdm is licensed under the [MIT License](LICENSE).
