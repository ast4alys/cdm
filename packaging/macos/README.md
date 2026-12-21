# macOS packaging (Phase 6 groundwork)

Linux remains the supported runtime. These scripts define the macOS channel so
the update manifest, installer markers, and self-update policy stay consistent
when the macOS port lands. They require a Mac with Xcode command-line tools and
have not been exercised by CI.

## Install classes

| Channel | Marker | Updater |
| --- | --- | --- |
| Direct `.app` / zip | none (detected from `Contents/MacOS`) | cdm replaces the bundle and relaunches |
| `.pkg` download | `/Library/Application Support/cdm/install-source` = `pkg` | `install the latest signed .pkg from the release page` |
| Homebrew cask | same file = `brew` | `brew upgrade --cask cdm` |

`build-bundle.sh` leaves the bundle self-managed. `build-pkg.sh --marker brew`
is for a cask build; `--marker pkg` is for a direct download.

## Build

```sh
packaging/macos/build-bundle.sh \
  --prefix build/stage --version 0.4.0 --build 40000 \
  --arch universal --out dist
packaging/macos/build-pkg.sh \
  --bundle dist/cdm.app --version 0.4.0 --out dist --marker pkg
```

`CODESIGN_IDENTITY` signs the app with `codesign --options runtime`.
`CODESIGN_INSTALLER_IDENTITY` signs the pkg. `notarize.sh` submits and staples
with `APPLE_ID`, `APPLE_TEAM_ID`, and `APPLE_APP_PASSWORD`.

## Release assets

Asset names must match `scripts/gen-update-manifest.py`:

```text
cdm-<version>-macos-universal.zip
cdm-<version>-macos-universal.dmg
cdm-<version>-macos-universal.pkg
```

A Sparkle-compatible feed can be generated from the same manifest:

```sh
scripts/gen-appcast.py --manifest update-stable.json --out appcast.xml
```

The appcast does not reuse cdm's Ed25519 digest signature, which is not
Sparkle's file-signing format. Run Sparkle's `sign_update` if Sparkle signature
verification is required; the built-in updater continues to verify the
manifest's SHA-256 and optional Ed25519 signature.

## Verification gate (native runner required)

1. Install the `.app`, launch, and confirm `cdm update status` reports
   `app-bundle`.
2. Build an N-1 bundle, then apply the N zip; confirm the bundle swap and
   relaunch, and that the previous bundle is retained for rollback.
3. Install the `.pkg`; confirm the marker makes `cdm update apply` refuse and
   print the pkg guidance.
4. Install through the cask; confirm `brew upgrade --cask cdm` is reported.
5. Uninstall the pkg with `pkgutil --forget io.github.ast4alys.cdm` and
   remove `/Applications/cdm.app`; confirm no marker or launch agent remains.
