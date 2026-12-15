# Release checklist: 0.5.1-rc1 draft

This checklist covers the Linux packages and the Windows 11 x64 release gate. Check an item after its verification run passes.
After `scripts/cdm-release bump` changes the version, all checkboxes reset. Dated observations then describe earlier candidates until the checks are repeated.

## GitHub Actions

Pull requests to `main` and `dev` run the Linux **Verify** job and **Windows CI**. The shared **Check for build inputs** job skips heavy checks for documentation-only changes, with browser integration and daemon autostart documentation treated as test inputs. **Windows CI** runs the desktop, Rust, and protocol checks from one test build. **Distribution packages** builds and inspects the offline setup. To download an unsigned installer, run **Distribution packages** with target `windows` and uploads enabled. Publication uses the Linux distro build jobs and runs the optimized C and browser tests before producing the Ubuntu packages.

When enabling required checks on `main`, use the Linux and Windows check names shown on a passing pull request. The Windows check runs on GitHub-hosted infrastructure and requires no signing secrets.

Preview the GitHub release notes with `python3 -B scripts/release-commits.py <tag>` from a full checkout. Confirm the commit range starts after the previous release tag, including RC tags, and ends at the new tag.

Push a new matching annotated tag from the intended release commit on `main` to start the Windows candidate build and Linux regression checks. If the current version is already tagged at an older commit, bump the version before tagging the new commit. Use `./scripts/cdm-release bump rc` for the next release candidate. Keep the previous tag in place. Stable tags require a verified signature.

After qualifying the signed Windows candidate, dispatch **Release** from that tag or its exact commit with the candidate run ID and qualification JSON. This run builds the Linux release packages and publishes them with the qualified Windows installer. Manual version and channel inputs assert the values from `.release.toml`. Set rollout or withdrawal when dispatching the active tag for a channel. See [release signing and publication](../packaging/windows/README.md#release-signing-and-publication).

While the project has no Authenticode certificate, set the repository variable `CDM_WINDOWS_MODE` to `unsigned`. The tag run then builds, stages, and publishes the Windows installer in one pass and skips the candidate/qualification dispatch; `scripts/verify-windows-release.py --allow-unsigned` still binds the release commit, product and MSI versions, update verification key, and setup SHA-256. See [unsigned releases](../packaging/windows/README.md#unsigned-releases).

## Scope

- [ ] Confirm the release version in `.release.toml`, CMake, and the PKGBUILD agrees (2026-12-12).
- [ ] Confirm the README, download site and release notes reflect verified Windows and Linux support and the macOS roadmap.
- [ ] Confirm browser integration is described as manual unpacked/temporary extension installation with per-user native-host registration (2026-12-03 source review).

## Build and runtime checks

- [ ] Configure and build the Release core tree with `BUILD_TESTING=ON` (74/74 CTest targets, 2026-12-12, local Arch host).
- [ ] Run the full Debug CTest suite (74/74, 2026-12-12). The Rust client passed formatting, Clippy, and `cargo test --locked --offline` (209 passed, 2 ignored).
- [ ] Repeat the sanitizer checks. On 2026-12-03, 24 Criterion targets aborted before assertions in this environment, also reproduced outside cdm.
- [ ] Run `cdm daemon status`, `disable`, and `enable` in an isolated user environment; verify the output and exit codes in [daemon startup](daemon-autostart.md).
- [ ] Start `cdm daemon` twice and verify one serving PID; restart after `SIGKILL` to check stale socket recovery.
- [ ] Upgrade a direct CMake install while its daemon is running. Confirm it exits before replacement and that the next launch uses the new binary.
- [ ] Verify the installed Rust GUI (`cdm-gui`), `cdm cli` commands, and native browser host from a clean prefix. The Rust GUI unit/interaction suite passes headlessly and `cdm-gui` builds in the Fedora and Ubuntu package containers; visual interaction is still unchecked.
- [ ] On a release desktop, inspect queue schedules/actions, category editing, tray controls, clipboard review, and both GUI themes. Confirm dialogs before destructive actions.
- [ ] In installed Chromium and Firefox, load each extension and register its native host. Verify confirmation/progress, context consent, filters/exclusions, context menus, and URL refresh against a local HTTP server.
- [ ] Download ffmpeg-generated HLS and DASH VOD over `127.0.0.1` and verify both published outputs contain playable video and audio with ffprobe (2026-09-28).
- [ ] Confirm direct video/HLS/DASH offers through the in-frame picker in both installed browsers; verify missing-ffmpeg behavior and that unsupported YouTube site streams are not offered.
- [ ] Confirm staged `/etc/xdg/autostart/cdm-daemon.desktop`, desktop launcher, browser extension files, `cdm-gui` (DEB/RPM), and native-host binary are present (`DESTDIR` install and DEB/RPM file-list inspection, 2026-12-03).

## Package checks

- [ ] Build a DEB and inspect/install it on Debian or Ubuntu. A Ubuntu 24.04 container dry run built the DEB with `cdm-gui` and ran 51/51 CTest targets (2026-12-03); installation and runtime checks remain pending. Arch-host CPack generation and file-list inspection also pass.
- [ ] Build an RPM and inspect/install it on Fedora 45 x86_64 (2026-12-12). A fresh container resolved the required dependencies, installed the package, and reported matching CLI and GUI versions. The package includes the native host, browser bundles, and autostart entry.
- [ ] Build the Arch package with `./scripts/cdm-release arch` on Arch and inspect/install it with `pacman -U`. The in-repo PKGBUILD builds the C core and `cdm-gui`; the published Arch asset is also consumed by the `cdm-bin` AUR package.
- [ ] Verify local CPack package names and versions against `.release.toml`: `cdm-0.5.1-rc1-Linux.deb` / `.rpm`, internal version `0.5.1~rc1`. Release workflows copy them to architecture-specific names; those published artifacts remain unchecked.
- [ ] Verify the Arch PKGBUILD source checksum before publication; it currently uses `sha256sums=('SKIP')`.
- [ ] Check each package's dependencies, file list, autostart entry, and remove/upgrade behavior.

## Distribution channels

- [ ] Build the portable tarball with `packaging/tarball/build-bundle.sh` and install it with `install.sh` into a clean prefix; verify the SHA-256 check rejects a modified archive and that `cdm update apply`/`rollback` work on the versioned layout.
- [ ] Build the AppImage with `packaging/appimage/build.sh` on a clean host; run it, then verify `cdm update apply` replaces it and keeps a `.previous` copy.
- [ ] Publish the Arch package and `cdm-bin` to AUR; install it on a clean Arch machine and confirm `pacman -Syu` upgrades it.
- [ ] If AUR publication is enabled, set `AUR_SSH_KNOWN_HOSTS` to the independently verified SSH host key entry for `aur.archlinux.org`. The publication job pins the checksum of the x86_64 binary archive it uploads to GitHub and advertises that architecture in the AUR recipe.
- [ ] Publish the signed APT repository to `gh-pages`; on a clean Debian/Ubuntu machine add the key and source, then install and upgrade with `apt`.
- [ ] Build the Fedora COPR spec (`packaging/fedora/cdm.spec`) and install/upgrade from COPR on a clean Fedora machine.
- [ ] Build the Flatpak from `packaging/flatpak/` and run it; for Flathub, replace the network build with vendored cargo sources first.
- [ ] Confirm the signed `update-<channel>.json` lists the Linux packages and the sole Windows setup EXE with matching SHA-256 values.
- [ ] Confirm `SHA256SUMS.txt`, `install.sh`, and the update manifests are attached to the matching release.
- [ ] Check `releases/latest/download/update-stable.json` and `update-rc.json` for each channel already published. Check that their asset URLs point to the matching version tags. On an existing RC install, select the RC channel before checking for its update notification.
- [ ] Verify Authenticode on the signed Windows build. Run the [Windows VM qualification matrix](windows-testing.md#qualify-the-signed-candidate) against the exact setup SHA-256 and archive the logs.
- [ ] Check the public Windows asset list contains one `cdm-<version>-windows-x86_64-setup.exe` and the download page points to it.
- [ ] On a native macOS runner, build the app bundle and pkg with `packaging/macos/`, sign and notarize both, verify the `app-bundle`/`pkg` markers and bundle rollback, and generate `appcast.xml` with `scripts/gen-appcast.py`.

## Release hardening (Phase 7)

- [ ] Confirm the release tag is annotated and, for a stable release, signed by a key in `docs/key-rotation.md`; run `python3 scripts/verify-release-tag.py <tag> --require-signed`.
- [ ] Generate `cdm-sbom.cdx.json` with `scripts/gen-sbom.py` and confirm it lists every published asset with a matching SHA-256.
- [ ] Confirm GitHub provenance was created for the release assets and `gh attestation verify <file> --repo opu-hossain/cdm` succeeds.
- [ ] Run `scripts/check-reproducible-build.sh` with a fixed `SOURCE_DATE_EPOCH` (matching `cdm` and `cdm_native_host` binaries, 2026-12-12).
- [ ] Confirm the manifest `min_supported` follows `docs/deprecation-policy.md`, and set `rollout`/`kill_switch` deliberately for the release.
- [ ] Review open Dependabot pull requests and confirm no unpatched security advisory affects the release.

## Publish only after acceptance

- [ ] Create the matching `v0.5.1-rc1` tag from the intended commit and verify its signature.
- [ ] Generate `SHA256SUMS.txt` from the exact files to upload, then run `sha256sum -c SHA256SUMS.txt` in that directory.
- [ ] Upload artifacts, checksums, SBOM, provenance, and release notes to the matching release.
- [ ] Check each public download URL and installation command on a clean target.

See [browser integration](browser-integration.md) and [daemon startup](daemon-autostart.md) for setup and behavior. Do not use `cdm --help` or `cdm cli --help` as a release check: those are not supported help modes in the current CLI.
