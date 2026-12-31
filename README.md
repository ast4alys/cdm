# Core Download Manager (cdm)

[Project website](https://ast4alys.github.io/cdm/) · [Downloads on GitHub](https://github.com/ast4alys/cdm/releases) · [Documentation](docs/README.md)

cdm is a download manager with a C11 core, a Rust/GPUI desktop client, and optional Chromium and Firefox browser integration. The current `v0.6.2-rc2` release supports Linux. A native Windows 11 x64 port ships as an unsigned installer while code signing is pending. macOS is planned.

## Status

The current release is [`v0.6.2-rc2`](https://github.com/ast4alys/cdm/releases/tag/v0.6.2-rc2). Linux releases publish a GPG-signed DEB, AppImage, and portable tarball on GitHub and distribute packages through APT and Fedora COPR. Arch users can build from the included PKGBUILD. Releases also include an unsigned Windows setup EXE, `install.sh`, update manifests, a CycloneDX SBOM, checksums, and GitHub build provenance. Stable tags require a verified signature. See the [changelog](CHANGELOG.md).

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

## Features

- **Reliable downloads:** HTTP(S), segmented transfer, resume with ETag/Last-Modified checks, retries, SHA-256 verification, speed limits, and HTTP/SOCKS5 proxies.
- **Organization:** SQLite history, named queues with schedules and optional completion actions, and categories that route files into folders.
- **Desktop GUI:** A Rust/GPUI client (`cdm-gui`) for adding single or multiple URLs, managing downloads and queues, viewing speed and ETA, searching history, and choosing Light/Dark/System theme. `cdm gui` launches the matching `cdm-gui` (same IPC protocol) from `$CDM_GUI_BINARY`, the directory containing `cdm`, or `PATH`.
- **CLI:** Add, pause, resume, cancel, list, and export/import settings and history as JSON.
- **Browser handoff:** Optional Chrome/Chromium and Firefox extensions offer supported downloads for confirmation; filters, context menus, and optional site-specific browser-session sharing are available.
- **Video:** Download detected videos from the extension toolbar popup, including available YouTube resolutions and supported streaming video. See [media downloads](#media-downloads).
- **Desktop extras:** On-demand or login-started daemon, notifications, optional tray and clipboard review, and an optional external antivirus scanner.

## Install a release

### Update cdm

Release builds check their channel's signed feed. Choose **Install update** in
the desktop banner to verify and install a compatible Windows setup, AppImage,
or portable tarball and reopen cdm. Package-managed installations show a
**Copy upgrade command** action. From a terminal, use `cdm update check --force`
and `cdm update apply`.

Source and custom builds need the release public key configured through
`DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX` to verify a release feed. The default update
channel follows the installed build unless you set `update.channel` explicitly.

### Portable tarball or AppImage

`install.sh` installs the published tarball into a versioned tree and verifies
its SHA-256 against the release's `SHA256SUMS.txt` before extracting anything:

```sh
curl -fsSLO https://github.com/ast4alys/cdm/releases/download/v0.6.2-rc2/install.sh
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
curl -fsSLO https://github.com/ast4alys/cdm/releases/download/v0.6.2-rc2/cdm-0.6.2-rc2-linux-x86_64.AppImage
chmod +x cdm-0.6.2-rc2-linux-x86_64.AppImage
./cdm-0.6.2-rc2-linux-x86_64.AppImage
```

AppImage installs are replaced in place by `cdm update apply` with a
`.previous` copy retained for rollback.

### Debian and Ubuntu

Use the same signed amd64 repository on Debian 13 and Ubuntu 24.04 or later.

```sh
curl -fsSL https://ast4alys.github.io/cdm/apt/cdm-archive-keyring.gpg \
  | sudo tee /usr/share/keyrings/cdm-archive-keyring.gpg >/dev/null
echo 'deb [signed-by=/usr/share/keyrings/cdm-archive-keyring.gpg] https://ast4alys.github.io/cdm/apt stable main' \
  | sudo tee /etc/apt/sources.list.d/cdm.list
sudo apt update && sudo apt install cdm
```

For release candidates, use `rc` in place of `stable`. The stable suite becomes
available with the first stable DEB published to the repository.

### Fedora

```sh
sudo dnf copr enable ast4alys/cdm && sudo dnf install cdm
```

For maintainers, copy the GitHub webhook URL from COPR **Settings → Integrations**
and make sure the path ends with `/<project-UUID>/cdm/`. In GitHub **Settings →
Webhooks → Add webhook**, paste it under **Payload URL**, choose
`application/json`, and select **Branch or tag creation** for release tags.
COPR Auto-rebuild uses the tag to build `packaging/fedora/cdm.spec`.
[Applying COPR webhooks to GitHub tags](https://docs.copr.fedorainfracloud.org/user_documentation.html#webhooks)

### Arch Linux

Install Arch's `base-devel` and `git` packages, then build the release as a regular
user.

```sh
git clone https://github.com/ast4alys/cdm.git
cd cdm/packaging/arch
makepkg -si
```

Automated `cdm-bin` publishing is paused until AUR registration reopens.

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

Run these commands from the repository root after installing the build dependencies in [CONTRIBUTING.md](CONTRIBUTING.md). The commands build from this checkout; they do not depend on a published release asset. The DEB, RPM, and Arch packages include `cdm-gui`, so those builds also need a current Rust toolchain (1.85 or newer, for example through `rustup`). Local CPack artifacts take their version from [`.release.toml`](.release.toml) and are named `cdm-<version>-Linux.deb` and `cdm-<version>-Linux.rpm`; the examples below use `0.6.2-rc2`, so adjust them if your checkout pins a different version. The release DEB uses an architecture-suffixed name such as `cdm-0.6.2-rc2-linux-amd64.deb`.

### Debian or Ubuntu

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build && cpack --config build/CPackConfig.cmake -G DEB
sudo apt install ./cdm-0.6.2-rc2-Linux.deb
```

### Fedora or RHEL

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build && cpack --config build/CPackConfig.cmake -G RPM
sudo dnf install ./cdm-0.6.2-rc2-Linux.rpm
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
lists and helper scripts are in [CONTRIBUTING.md](CONTRIBUTING.md#linux-development-dependencies).
These commands install cdm system-wide under `/usr/local`; the install also
writes `/etc/xdg/autostart/cdm-daemon.desktop`, so it needs administrator access.
Before replacing an existing installation, CMake stops any CDM daemon running
from that install path and waits for it to exit. The next normal launch starts
the updated daemon.

```sh
git clone https://github.com/ast4alys/cdm.git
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
per-user native-host registration.
To build and run the test suite before installing, follow
[CONTRIBUTING.md](CONTRIBUTING.md#clone-build-and-test-on-linux).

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

Replace the `example.invalid` URL with a real file URL. The optional argument to `cdm cli add` is a **directory**. Run `cdm cli` without a subcommand to see all CLI commands and flags. Run `cdm doctor` for the installed version, paths, daemon status, and recent log lines. Use `cdm log path` to find logs and `cdm config` to manage daemon settings.

To verify a download, enter its checksum under **New download → Advanced** or pass `--checksum HEX` to `cdm cli add`. The digest length selects MD5, SHA-1, SHA-256, or SHA-512. Existing `--sha256 HEX` commands still work.

In the desktop list, **Remove from list** offers **Undo** for six seconds. **Delete file** moves completed files to the Linux Trash or Windows Recycle Bin. If the move fails, the desktop asks whether to keep the entry or remove only the entry. Linux uses the `gio trash` command.

For a protected download, enter the username and masked password under **New download → Advanced**, or pass `--user USER --password PASS` to `cdm cli add`. Basic is the default. Select **Use Digest, NTLM, or Kerberos** or pass `--auth negotiated` to use the methods supported by the daemon's libcurl. The dialog keeps passwords out of shell history and process arguments.

Use **Manage queues** in the desktop sidebar or create a queue from the CLI.
This example limits the queue to two concurrent downloads between 22:00 and
06:00 local time. Creating a queue prints its ID.

```sh
queue_id=$(cdm queue add Night --limit 2 --start 22:00 --stop 06:00)
cdm cli add https://example.invalid/file.zip --queue "$queue_id"
cdm queue set "$queue_id" --priority 10
cdm queue list
```

Use `--weekdays Mon,Wed,Fri` to select start days or `--weekdays all` for every day.
An overnight window belongs to its start day. To restrict it to one local date,
add `--date YYYY-MM-DD`. Clear the date with `--date ''`. Enable sleep inhibition
during transfers with `--keep-awake on` and disable it with `--keep-awake off`.

Set per-queue transfer caps with `--hourly-quota 500MB` or `--daily-quota 2GB`.
MB and GB are decimal units. Usage is checkpointed in SQLite and expires in
one-minute buckets after an hour or a day. The scheduler pauses active work
on its next check, so in-flight transfers can exceed a cap. It resumes
schedule-paused downloads when both the quota and the schedule allow them.
Use `0` to remove a cap.

Clear the time window with `--start '' --stop ''`. Use `--action sleep`,
`--action shutdown`, or `--action command --command '...'` after enabling the
corresponding `post_actions.allow_*` permission. Choose `--action none` to
disable the action. Deleting a queue with `cdm queue delete ID` moves its jobs
to Default.


## Browser integration

The optional extensions hand supported GET downloads to cdm. Sites can share bounded session context with per-origin consent. Authorization headers require a separate opt-in. POST bodies, Blob/data URLs, and browser-internal URLs are unsupported. Browser cancellation is best effort and can leave a partial browser file.

## Media downloads

Chromium and Firefox detect downloadable audio, video, and supported HLS and DASH streams by default on sites the extensions can access. Start playback and open the extension toolbar popup to choose a file, stream, or available YouTube quality. The selection opens a confirmation in cdm.

Browser-captured session values stay in memory. The proxy password uses the OS keyring when one is available (`password = "@keyring"` in `config.toml`), then `CDM_PROXY_PASSWORD`, and only falls back to a plaintext `0600` file on headless systems without a keyring. Cookies and per-download credentials remain plaintext local storage; ordinary JSON exports omit secrets.

## Daemon lifecycle

Graphical sessions with XDG autostart start the packaged daemon at login. `cdm daemon status`, `cdm daemon disable`, and `cdm daemon enable` control the current user's autostart setting.

## Roadmap

- **macOS native port:** add adapters for IPC, daemon lifecycle, filesystem and process primitives, and desktop integration while keeping the download, database, and browser JSON contracts unchanged.
- **Windows release qualification:** verify the signed setup on clean Windows 11 x64 accounts, including upgrades, browser offers and retained download state.
- **Browser extension store packaging:** publish the Chrome/Chromium and Firefox extensions through their stores instead of manual unpacked or temporary installs.

## License

cdm is licensed under the [MIT License](LICENSE).
