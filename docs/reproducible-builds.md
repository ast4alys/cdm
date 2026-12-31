# Reproducible builds and provenance

Maintainer guide for building and verifying release artifacts.

## Compiler settings

Configure with `-DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON` and a fixed
`SOURCE_DATE_EPOCH`:

```sh
export SOURCE_DATE_EPOCH="$(git log -1 --format=%ct)"
cmake -S . -B build-repro \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON
cmake --build build-repro -j"$(nproc)"
```

The option adds `-ffile-prefix-map`, `-fdebug-prefix-map`, and
`-fmacro-prefix-map` so the checkout and build paths do not leak into objects.
`scripts/version.py` reads `SOURCE_DATE_EPOCH` for the generated build date, so
`cdm --version` is stable across two builds of the same commit.

Run the optional two-pass check:

```sh
./scripts/check-reproducible-build.sh
```

It builds `cdm` and `cdm_native_host` twice in temporary trees and compares
their SHA-256 hashes. Set `CDM_REPRO_TARGETS="cdm cdm_native_host ..."` to
choose different targets. This script compiles the tree twice and is not part
of the normal CTest suite.

## What is guaranteed

- The compiled core binaries are reproducible for a fixed source tree,
  toolchain, and `SOURCE_DATE_EPOCH`.
- The SBOM (`scripts/gen-sbom.py`) is deterministic for a fixed asset set,
  version, commit, and timestamp.
- Package archives depend on CPack, `dpkg-deb`, `rpmbuild`, `makepkg`, and
  squashfs/AppImage tooling. Their internal timestamps are only as
  deterministic as those tools; the release still publishes checksums and
  provenance for the exact uploaded bytes.

## SBOM

The release workflow runs:

```sh
python3 scripts/gen-sbom.py \
  --assets dist \
  --out dist/cdm-sbom.cdx.json \
  --version "$RELEASE_VERSION" \
  --commit "$GITHUB_SHA"
```

The CycloneDX JSON lists every uploaded asset, its size, its SHA-256, and the
source commit. It is attached to the release and included in `SHA256SUMS.txt`.

## SLSA provenance

The publish job uses GitHub's build-provenance attestation action for the
assembled release files. Consumers can verify an asset against the workflow
identity with `gh attestation verify <file> --repo
ast4alys/cdm`. Provenance is produced by the workflow, not by a maintainer
workstation.
