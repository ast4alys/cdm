#!/usr/bin/env bash
# Build cdm-<version>-linux-<arch>.AppImage with linuxdeploy.
#
# linuxdeploy must be available through $LINUXDEPLOY or PATH. Set
# CDM_APPIMAGE_DOWNLOAD_TOOLS=1 to fetch a pinned linuxdeploy AppImage into the
# build directory first (used by the release workflow).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

VERSION="${CDM_VERSION:-$(python3 -B scripts/version.py get product)}"
ARCH="${CDM_ARCH:-$(uname -m)}"
case "$ARCH" in
    amd64) ARCH=x86_64 ;;
    arm64) ARCH=aarch64 ;;
esac
BUILD_DIR="${BUILD_DIR:-$ROOT/build-appimage}"
APPDIR="${APPDIR:-$BUILD_DIR/AppDir}"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
OUT="${1:-$OUT_DIR/cdm-${VERSION}-linux-${ARCH}.AppImage}"
LINUXDEPLOY_VERSION="${LINUXDEPLOY_VERSION:-continuous}"

if [[ -z "${LINUXDEPLOY:-}" ]]; then
    LINUXDEPLOY="$(command -v linuxdeploy || true)"
fi
if [[ -z "$LINUXDEPLOY" && "${CDM_APPIMAGE_DOWNLOAD_TOOLS:-0}" == "1" ]]; then
    tool_dir="$BUILD_DIR/tools"
    mkdir -p "$tool_dir"
    LINUXDEPLOY="$tool_dir/linuxdeploy-${ARCH}.AppImage"
    if [[ ! -x "$LINUXDEPLOY" ]]; then
        curl -fL --retry 3 --retry-delay 2 \
            -o "$LINUXDEPLOY" \
            "https://github.com/linuxdeploy/linuxdeploy/releases/download/${LINUXDEPLOY_VERSION}/linuxdeploy-${ARCH}.AppImage"
        chmod +x "$LINUXDEPLOY"
    fi
fi
if [[ -z "$LINUXDEPLOY" || ! -x "$LINUXDEPLOY" ]]; then
    echo "error: linuxdeploy not found; set LINUXDEPLOY=/path/to/linuxdeploy or" >&2
    echo "       CDM_APPIMAGE_DOWNLOAD_TOOLS=1" >&2
    exit 1
fi

rm -rf "$APPDIR"
mkdir -p "$APPDIR"

echo "==> Building cdm ${VERSION} AppDir (${ARCH})" >&2
if [[ "${CDM_PACKAGE_FROM_BUILD:-0}" != "1" ]]; then
    cmake -S "$ROOT" -B "$BUILD_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTING=OFF \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON \
        -DDOWNLOADMGR_BUILD_RUST_GUI=ON
    cmake --build "$BUILD_DIR" --parallel "$(nproc)"
fi
DESTDIR="$APPDIR" cmake --install "$BUILD_DIR"

for binary in cdm cdm-gui cdm_native_host; do
    if [[ ! -x "$APPDIR/usr/bin/$binary" ]]; then
        echo "error: AppDir is missing usr/bin/$binary" >&2
        exit 1
    fi
done

# linuxdeploy refuses to run as root inside the release container; allow it.
export APPIMAGE_EXTRACT_AND_RUN="${APPIMAGE_EXTRACT_AND_RUN:-1}"
if [[ "${CDM_APPIMAGE_NO_STRIP:-0}" == "1" ]]; then
    export NO_STRIP=1
fi

"$LINUXDEPLOY" \
    --appdir "$APPDIR" \
    --executable "$APPDIR/usr/bin/cdm" \
    --executable "$APPDIR/usr/bin/cdm-gui" \
    --executable "$APPDIR/usr/bin/cdm_native_host" \
    --desktop-file "$APPDIR/usr/share/applications/cdm.desktop" \
    --icon-file "$APPDIR/usr/share/icons/hicolor/scalable/apps/cdm.svg" \
    --output appimage

produced="$(find "$ROOT" "$BUILD_DIR" -maxdepth 1 -name '*.AppImage' \
    ! -path "$LINUXDEPLOY" -printf '%T@ %p\n' 2>/dev/null \
    | sort -nr | head -n 1 | cut -d' ' -f2-)"
if [[ -z "$produced" ]]; then
    echo "error: linuxdeploy did not produce an AppImage" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT")"
mv "$produced" "$OUT"
chmod +x "$OUT"
echo "$OUT"
