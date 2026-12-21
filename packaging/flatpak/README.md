# Flatpak

`io.github.ast4alys.cdm.yml` builds cdm, `cdm-gui`, and the browser native
host as the Flatpak `io.github.ast4alys.cdm`.

## Local build

```sh
flatpak install flathub org.freedesktop.Platform//24.08 org.freedesktop.Sdk//24.08 \
  org.freedesktop.Sdk.Extension.rust-stable//24.08
flatpak-builder --user --install --force-clean build-dir packaging/flatpak/io.github.ast4alys.cdm.yml
flatpak run io.github.ast4alys.cdm
```

The manifest builds the Rust GUI with `--share=network` because GPUI is consumed
as a git dependency. That is fine for local and self-hosted builds, but Flathub
requires an offline build.

## Flathub submission

1. Run `packaging/flatpak/generate-cargo-sources.sh` and commit the generated
   `cargo-sources.json`.
2. Add it to the `cdm` module's `sources` and remove the
   `build-args: [--share=network]` entry.
3. Keep `finish-args` conservative. The current manifest grants
   `--filesystem=home` because downloads are written to user-chosen paths; a
   follow-up should move directory selection to the XDG desktop portal.
4. Submit the manifest and desktop/icon files to
   [flathub/flathub](https://github.com/flathub/flathub).

The Flatpak installs `/app/share/cdm/install-source` with the value `flatpak`.
The daemon reports that source and refuses self-update, directing users to
`flatpak update` instead.
