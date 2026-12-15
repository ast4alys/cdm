# Release notes

[CHANGELOG.md](../CHANGELOG.md) preserves curated changes by version. GitHub
releases list commit subjects and hashes from the previous release tag to the
current tag. The first release lists the history through its tag. This page
covers scope, packaging, and verification across releases.

## Linux scope

cdm provides a command-line interface, a background daemon, and a Rust/GPUI
desktop client (`cdm-gui`). It downloads HTTP(S) URLs with segmented transfer and
resume, stores its queue in SQLite, and supports per-user XDG login autostart. The
CLI offers `add`, `pause`, `resume`, `cancel`, and paginated `list` commands.

Chrome, Chromium, and Firefox extensions can hand supported URL-only GET
downloads to cdm through a native messaging host. The extensions require manual
installation and per-user host registration. Browser session context requires
per-site permission. Browser cancellation is best effort. POST, Blob, and
data URL downloads are outside this integration's current scope. See [browser integration](browser-integration.md).

The native Windows 11 x64 port is undergoing qualification. See the
[Windows contributor guide](../packaging/windows/README.md) for building the
offline setup and the [Windows VM guide](windows-testing.md) for release checks.
macOS remains on the roadmap.

## Packaging

CMake can build DEB and RPM packages. The Arch PKGBUILD and local release helper
can build an Arch package. The DEB/RPM targets install `cdm`, `cdm-gui`,
`cdm_native_host`, the desktop launcher, browser extension files, and an XDG
autostart entry. The Arch package also includes `cdm-gui`. The autostart entry
starts the daemon at the next graphical login. See [daemon startup](daemon-autostart.md).

CPack derives package names and versions from [`.release.toml`](../.release.toml).
Local CPack artifacts use names such as `cdm-<version>-Linux.deb` and
`cdm-<version>-Linux.rpm`; release workflows copy them to architecture-specific
names before upload. These names describe build output, not a published download
URL.

Local Arch-host CPack generation produced DEB and RPM files with the expected
installed file list, including `cdm-gui`. These are smoke artifacts, not
target-distro release validation: the Arch-host DEB lacks automatically
discovered non-GUI runtime dependencies, and the RPM auto-requires this host's
glibc/libxml versions. The release workflows build on Ubuntu 24.04 and Fedora 45
respectively; inspect and install those outputs on their target systems before
publishing.

## Verification before publication

Use the [release checklist](RELEASE_CHECKLIST.md) to record build, test, package,
runtime, and install checks on Debian or Ubuntu, Fedora, and Arch. Create
checksums from the exact artifacts being published. The PKGBUILD currently uses
`sha256sums=('SKIP')` and needs a reviewed checksum before publication.

## Known limitations

- Browser extension setup is manual; Firefox temporary add-ons must be reloaded
  after restart unless signed and installed persistently.
- Browser download cancellation can leave a partial browser file.
- Graphical login autostart requires a session that implements XDG autostart.
  Manual and on-demand daemon startup remain available without it.
- Public release availability and target-distro acceptance are not established
  by these draft notes.
