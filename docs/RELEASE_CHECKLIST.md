# Release checklist: 0.6.2-rc2 draft

This checklist covers the Linux packages and the Windows 11 x64 release gate. Check an item after its verification run passes.
After `scripts/cdm-release bump` changes the version, all checkboxes reset. Dated observations then describe earlier candidates until the checks are repeated.

Maintainer-only checklist for release builds, qualification, and publication.

## Prepare the version

Use `./scripts/cdm-release bump rc [N]`, `bump rcreset`, `bump stable`, or
`bump patch|minor|major` to update the release source of truth and synchronized
metadata. Bumping also creates the changelog section and resets the release
checklist for the next candidate. Browser manifests use `MAJOR.MINOR.PATCH.RC`
with `0` for stable. The same bump computes the numeric WiX version and checks
its component ranges. Run `python3 -B scripts/version.py check` and review the
diff before creating a release tag. See the [tag signing runbook](key-rotation.md#git-tag-signing).

## Release workflows

Preview the GitHub release notes with `python3 -B scripts/release-commits.py <tag>` from a full checkout. Confirm the commit range starts after the previous release tag, including RC tags, and ends at the new tag.

Push a new matching annotated tag from the intended release commit on `main` to build and publish the Linux release artifacts and unsigned Windows installer. If the current version is already tagged at an older commit, bump the version before tagging the new commit. Use `./scripts/cdm-release bump rc` for the next release candidate. Keep the previous tag in place. Stable tags require a verified signature.

For signed Windows releases, dispatch **Release (signed Windows)** from that tag or its exact commit to build and sign the candidate, then dispatch it again with the candidate run ID and qualification JSON to publish. Manual version and channel inputs assert the values from `.release.toml`. Set rollout or withdrawal when dispatching the active tag for a channel. See [release signing and publication](../packaging/windows/README.md#release-signing-and-publication).

The default **Release** workflow publishes an unsigned Windows installer in one tag run. Both release workflows use `RELEASE_GPG_PRIVATE_KEY` to sign the DEB, AppImage, and tarball with detached `.sig` files and to publish `SHA256SUMS.txt.asc`. Cosign still produces `SHA256SUMS.txt.sig` when configured, and the update feed is Ed25519-signed. The signed Windows candidate/qualification flow is retained in `release-signed.yml` and is used once an Authenticode certificate and signing runner are available. See [unsigned releases](../packaging/windows/README.md#unsigned-releases).

## Scope

- [ ] Run `python3 -B scripts/version.py check` to verify the synchronized release references and security support table.
- [ ] Confirm the README, download site and release notes reflect verified Windows and Linux support and the macOS roadmap.
- [ ] Confirm browser integration is described as manual unpacked/temporary extension installation with per-user native-host registration (2026-12-03 source review).

## Build and runtime checks

- [ ] Configure and build the Release core tree with `BUILD_TESTING=ON` (74/74 CTest targets, 2026-12-12, local Arch host).
- [ ] Run the full Debug CTest suite (74/74, 2026-12-12). The Rust client passed formatting, Clippy, and `cargo test --locked --offline` (209 passed, 2 ignored).
- [ ] Repeat the sanitizer checks. On 2026-12-03, 24 Criterion targets aborted before assertions in this environment, also reproduced outside cdm.
- [ ] Run `cdm daemon status`, `disable`, and `enable` in an isolated user environment; verify the output and exit codes in [daemon startup](daemon-autostart.md).
- [ ] Start `cdm daemon` twice and verify one serving PID; restart after `SIGKILL` to check stale socket recovery.
- [ ] Upgrade a direct CMake install while its daemon is running. Confirm it exits before replacement and that the next launch uses the new binary.
- [ ] Verify the installed Rust GUI (`cdm-gui`), `cdm cli` commands, and native browser host from a clean prefix. The Rust GUI unit/interaction suite passes headlessly and `cdm-gui` has built in Fedora and Ubuntu package containers; visual interaction is still unchecked.
- [ ] On a release desktop, inspect queue schedules, quotas and actions, category editing, per-job speed limits, tray controls, clipboard review, and both GUI themes. Confirm dialogs before destructive actions.
- [ ] In installed Chromium and Firefox, load each extension and register its native host. Verify confirmation/progress, context consent, filters/exclusions, context menus, Batch Add with indirect Moodle-style link hints, and the desktop and Offer address recovery dialog against a local HTTP server.
- [ ] Download ffmpeg-generated HLS and DASH VOD over `127.0.0.1` and verify both published outputs contain playable video and audio with ffprobe (2026-09-28).
- [ ] Confirm direct video/HLS/DASH offers through the toolbar popup in both installed browsers. Verify in-process remuxing and exercise YouTube SABR with a public video and an active playback session.
- [ ] Confirm staged `/etc/xdg/autostart/cdm-daemon.desktop`, desktop launcher, browser extension files, `cdm-gui` (DEB/RPM), and native-host binary are present (`DESTDIR` install and DEB/RPM file-list inspection, 2026-12-03).

## Linux package checks

- [ ] Run **Distribution package metadata** to validate the Fedora spec.
- [ ] Verify the Ubuntu release job reuses one production build for the AppImage, portable tarball, and DEB. Inspect dependencies, installed files, autostart, browser registration, and remove/upgrade behavior.
- [ ] Confirm the released DEB has internal version `0.6.2~rc2` and install it on clean Debian 13 and Ubuntu 24.04 amd64 systems. Run the CLI and GUI and verify media remuxing against the bundled libraries.
- [ ] Install the portable tarball with `install.sh` into a clean prefix. Verify the script rejects a modified archive and that `cdm update apply` and `rollback` work.
- [ ] Run the AppImage on a clean Linux host and verify `cdm update apply` replaces it and retains a `.previous` copy.

## Distribution channels

- [ ] Configure `APT_GPG_PRIVATE_KEY` and, if needed, `APT_GPG_PASSPHRASE`. Confirm the release stages the DEB, detached signature, signed suite metadata, and `cdm-archive-keyring.gpg` under `apt/` on `gh-pages`.
- [ ] Verify the main website and the [APT repository](https://ast4alys.github.io/cdm/apt/) after the release-driven Pages deploy and again after a site-only deploy. Under `dists/stable/`, check `InRelease`, `Release`, `Release.gpg`, and `main/binary-amd64/Packages` after a stable release. For an RC, check the same files under `dists/rc/`. Install and upgrade on Debian and Ubuntu.
- [ ] Verify the [local Arch installation](../packaging/README.md#arch-linux) with `makepkg -si`. Automated `cdm-bin` publishing is paused until AUR registration reopens.
- [ ] Copy the GitHub webhook URL from COPR **Settings → Integrations**. Make sure the path ends with `/<project-UUID>/cdm/` so COPR can match release tags such as `v0.6.2-rc2` to the `cdm` package.
- [ ] In GitHub **Settings → Webhooks → Add webhook**, paste the COPR URL into **Payload URL**, select `application/json`, and under **Let me select individual events** select **Branch or tag creation** for release tags. Confirm the next release tag delivery queues a build from the matching tag in COPR. [COPR webhook documentation](https://docs.copr.fedorainfracloud.org/user_documentation.html#webhooks)
- [ ] On a clean Fedora system, run `sudo dnf copr enable ast4alys/cdm && sudo dnf install cdm` and verify upgrades from COPR.
- [ ] Confirm GitHub Releases contains the DEB, AppImage, and portable tarball with detached GPG signatures, the signing public key, `SHA256SUMS.txt` and its GPG signature, `install.sh`, and the update manifests.
- [ ] Confirm the signed `update-<channel>.json` lists the Linux artifacts and the sole Windows setup EXE with matching SHA-256 values.
- [ ] Check `releases/latest/download/update-stable.json` and `update-rc.json` for each channel already published. Check that their asset URLs point to the matching version tags. On an existing RC install, select the RC channel before checking for its update notification.
- [ ] For signed Windows releases, verify Authenticode and run the [Windows VM qualification matrix](../packaging/windows/README.md#qualify-the-signed-candidate) against the exact setup SHA-256. Archive the logs.
- [ ] Check the public Windows asset list contains one `cdm-<version>-windows-x86_64-setup.exe` and the download page points to it.

## Release integrity

- [ ] Confirm the release tag is annotated. For a stable release, follow the [tag signing runbook](key-rotation.md) and run `python3 scripts/verify-release-tag.py <tag> --require-signed`.
- [ ] Generate `cdm-sbom.cdx.json` with `scripts/gen-sbom.py` and confirm it lists every published asset with a matching SHA-256.
- [ ] Confirm GitHub provenance was created for the release assets and `gh attestation verify <file> --repo ast4alys/cdm` succeeds.
- [ ] Run `scripts/check-reproducible-build.sh` with a fixed `SOURCE_DATE_EPOCH` (matching `cdm` and `cdm_native_host` binaries, 2026-12-12).
- [ ] Confirm the manifest `min_supported` follows the [deprecation policy](deprecation-policy.md), and review the release’s `rollout` and `kill_switch` values.
- [ ] Review open Dependabot pull requests and confirm no unpatched security advisory affects the release.

## Publish only after acceptance

- [ ] Create the matching `v0.6.2-rc2` tag from the intended commit and verify its signature.
- [ ] Generate `SHA256SUMS.txt` from the exact files to upload, then run `gpg --verify SHA256SUMS.txt.asc SHA256SUMS.txt` and `sha256sum -c SHA256SUMS.txt` in that directory.
- [ ] Upload artifacts, checksums, SBOM, provenance, and release notes to the matching release.
- [ ] Check each public download URL and installation command on a clean target.

See [browser integration](browser-integration.md) and [daemon startup](daemon-autostart.md) for setup and behavior. Do not use `cdm --help` or `cdm cli --help` as a release check: those are not supported help modes in the current CLI.
