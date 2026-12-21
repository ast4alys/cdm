# Contributing to Core Download Manager

cdm releases on Linux. The native Windows 11 x64 port is undergoing release qualification, and macOS is planned. Contributions should include a focused change, a description of its behavior, and the commands used to verify it.

## Windows development

Use the [Windows contributor guide](packaging/windows/README.md) to set up the x64 toolchain, build and test from a clean CMake directory, and generate an unsigned setup EXE. Use the [Windows VM test guide](packaging/windows/README.md#vm-smoke-tests) for install, upgrade, uninstall, and real-browser checks.

## Linux development dependencies

- A C11 compiler (GCC or Clang), CMake 3.20+, Python 3, and pkg-config.
- Development files for libcurl 7.60+, SQLite 3.24+, libnotify, GLib/GIO, OpenSSL Crypto, libxml2 2.9+, libavformat, libavcodec, and libavutil.
- Rust 1.85+ with Cargo to build the `cdm-gui` desktop client. The DEB, RPM, and Arch packages include `cdm-gui`. A current toolchain from [rustup](https://rustup.rs/) is the simplest way to get one. The desktop client also needs the X11/Wayland development headers for xkbcommon, xcb, Wayland, fontconfig, and FreeType.
- Optional: libsecret 0.18+ to store the proxy password in the desktop keyring. Without it, cdm uses `CDM_PROXY_PASSWORD` or the plaintext `0600` config fallback.
- Criterion when configuring with `-DBUILD_TESTING=ON`.
- Git and the `file` utility (CPack uses `file` to discover package dependencies).

The distro dependency scripts show the package names for [Debian and Ubuntu](packaging/deps/deb.sh), [Fedora](packaging/deps/rpm.sh), and [Arch](packaging/deps/arch.sh). Run a script only if you want it to install packages on your machine. The RPM and Arch scripts prepare package builds without Criterion; install that library separately to run the C test suite.

## Clone, build, and test on Linux

```sh
git clone https://github.com/opu-hossain/cdm.git
cd cdm
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

The `dev` preset is `CMAKE_BUILD_TYPE=Debug`, `BUILD_TESTING=ON`, and `DOWNLOADMGR_BUILD_RUST_GUI=ON`. `cmake --preset core` builds the C core without a Rust toolchain; `cmake --preset package` matches release packaging. Project warnings are on by default and can be disabled with `-DDOWNLOADMGR_ENABLE_WARNINGS=OFF`. GCC and Clang builds accept `-DDOWNLOADMGR_SANITIZER=address`, `undefined`, or `thread`.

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

## Build Linux packages

Configure with `-DCMAKE_INSTALL_PREFIX=/usr` before making distro packages. `CMakeLists.txt` defines the DEB and RPM generators; the Arch PKGBUILD uses `makepkg`. Add `-DDOWNLOADMGR_BUILD_RUST_GUI=ON` (and install a current Rust toolchain) so the DEB/RPM/Arch packages include the desktop client. Package output names follow `.release.toml`, currently `0.5.1-rc2`. Build DEB/RPM packages on the target distro so their automatic library dependencies match that distro; see the [release checklist](docs/RELEASE_CHECKLIST.md). The release workflow also builds the portable tarball (`packaging/tarball/`) and AppImage (`packaging/appimage/`), and publishes the AUR (`packaging/aur/`), APT (`packaging/apt/`), Fedora COPR (`packaging/fedora/`), and Flatpak (`packaging/flatpak/`) metadata.

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build
cpack --config build/CPackConfig.cmake -G DEB
cpack --config build/CPackConfig.cmake -G RPM
```

Build the Arch package from the local checkout with `./scripts/cdm-release arch` on an Arch system with the tools in `packaging/deps/arch.sh`. The public source PKGBUILD fetches a tagged source archive and requires that tag to exist; `packaging/aur/cdm-bin` consumes the published binary Arch asset instead. Do not publish a source PKGBUILD with `sha256sums=('SKIP')` without generating and reviewing a checksum. `./scripts/cdm-release bundle` and `./scripts/cdm-release appimage` build the portable tarball and AppImage into `dist/`; the AppImage needs `linuxdeploy` on `PATH` or `CDM_APPIMAGE_DOWNLOAD_TOOLS=1`.

Use `./scripts/cdm-release bump rc [N]`, `bump rcreset`, `bump stable`, or
`bump patch|minor|major` to change release versions. The command updates
`.release.toml`, the Arch and AUR PKGBUILDs, the Fedora spec, the Flatpak
manifest, `install.sh`, browser manifest versions, the Cargo metadata, current
version references in the README, contribution guide, and checklist, and the
supported-versions table in [SECURITY.md](SECURITY.md). It adds a section to
[CHANGELOG.md](CHANGELOG.md) for the new version. Older
changelog sections are preserved. GitHub release notes list the commits since
the previous release tag on the first-parent history, including release
candidates. Preview them with `python3 -B scripts/release-commits.py <tag>`
from a full checkout. Browser
manifests use four numeric components (`MAJOR.MINOR.PATCH.RC`, with `0` for
stable); package metadata and tags carry the SemVer RC form. A version change
resets release checklist boxes so each candidate is verified separately. Run
`python3 -B scripts/version.py check` and review the diff before tagging.

Distribution packages update through their package manager. On a self-managed
portable bundle or AppImage, run `cdm update check`, `cdm update download`, and
`cdm update apply`. Run `cdm update rollback` to restore the retained version,
or `cdm update status` to see the installation source and feed status.

The same bump supplies the Windows CLI and GUI version, the setup EXE name,
and the numeric WiX Bundle and MSI versions. The bump prints the Windows
encoding and rejects version components above 255 or RC numbers above 254.

`./scripts/cdm-release tag` creates a signed tag when `user.signingkey` or
`tag.gpgSign` is configured and refuses to create an unsigned stable tag; see
[key rotation](docs/key-rotation.md). CI verifies the tag with
`scripts/verify-release-tag.py`. Release builds can be made reproducible with
`-DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON` and a fixed `SOURCE_DATE_EPOCH`; see
[reproducible builds](docs/reproducible-builds.md).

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
