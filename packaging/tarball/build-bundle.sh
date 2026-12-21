#!/usr/bin/env bash
# Build the portable Linux bundle published as
# cdm-<version>-linux-<arch>.tar.gz.
#
# The archive uses the layout consumed by the verified self-updater and by
# install.sh:
#
#   cdm-<version>/bin/cdm
#   cdm-<version>/bin/cdm-gui
#   cdm-<version>/bin/cdm_native_host
#   cdm-<version>/share/...
#   cdm-<version>/share/cdm/install-source   (portable)
#
# The bundle is installed under <root>/versions/<version> by install.sh, with
# <root>/current pointing at the active version.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

VERSION="${CDM_VERSION:-$(python3 -B scripts/version.py get product)}"
ARCH="${CDM_ARCH:-$(uname -m)}"
case "$ARCH" in
    amd64) ARCH=x86_64 ;;
    arm64) ARCH=aarch64 ;;
esac
BUILD_DIR="${BUILD_DIR:-$ROOT/build-bundle}"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
OUT="${1:-$OUT_DIR/cdm-${VERSION}-linux-${ARCH}.tar.gz}"

if [[ "${CDM_BUNDLE_SKIP_GUI:-0}" != "1" ]]; then
    GUI_OPTION=ON
else
    GUI_OPTION=OFF
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

bundle="cdm-${VERSION}"
stage_root="$work/.root"
stage="$work/$bundle"
mkdir -p "$stage_root" "$stage"

echo "==> Building cdm ${VERSION} bundle (${ARCH})" >&2
if [[ "${CDM_PACKAGE_FROM_BUILD:-0}" != "1" ]]; then
    cmake -S "$ROOT" -B "$BUILD_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTING=OFF \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON \
        -DDOWNLOADMGR_BUILD_RUST_GUI="$GUI_OPTION"
    cmake --build "$BUILD_DIR" --parallel "$(nproc)"
fi

DESTDIR="$stage_root" cmake --install "$BUILD_DIR"

# GNUInstallDirs keeps /usr as the prefix when CMAKE_INSTALL_PREFIX is /, so
# install under /usr and lift bin/ and share/ to the bundle root expected by
# the self-updater and install.sh.
mv "$stage_root/usr/bin" "$stage/bin"
mv "$stage_root/usr/share" "$stage/share"

mkdir -p "$stage/share/cdm"
printf 'portable\n' > "$stage/share/cdm/install-source"
chmod 0644 "$stage/share/cdm/install-source"

for binary in cdm cdm_native_host; do
    if [[ ! -x "$stage/bin/$binary" ]]; then
        echo "error: bundle is missing bin/$binary" >&2
        exit 1
    fi
done
if [[ "$GUI_OPTION" == "ON" && ! -x "$stage/bin/cdm-gui" ]]; then
    echo "error: bundle is missing bin/cdm-gui" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT")"
tar_time=()
if [[ -n "${SOURCE_DATE_EPOCH:-}" ]]; then
    tar_time+=(--mtime="@${SOURCE_DATE_EPOCH}")
fi
tar --sort=name --owner=0 --group=0 --numeric-owner "${tar_time[@]}" \
    -czf "$OUT" -C "$work" "$bundle"
echo "$OUT"
