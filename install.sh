#!/usr/bin/env bash
# Install a checksum-verified cdm release bundle on Linux.
#
#   curl -fsSLO https://github.com/opu-hossain/cdm/releases/download/v0.3.1-rc1/install.sh
#   chmod +x install.sh
#   ./install.sh --prefix "$HOME/.local"
#
# The default version is pinned to this script's release tag. Each release also
# publishes SHA256SUMS.txt next to the tarball, and the tarball digest is
# verified before anything is extracted or installed.
set -euo pipefail

CDM_VERSION_DEFAULT="0.4.2-rc1"
CDM_REPO_DEFAULT="https://github.com/opu-hossain/cdm"

VERSION="${CDM_VERSION:-$CDM_VERSION_DEFAULT}"
REPO="${CDM_REPO:-$CDM_REPO_DEFAULT}"
PREFIX="${CDM_PREFIX:-/usr/local}"
ROOT="${CDM_INSTALL_ROOT:-}"
BASE_URL=""
ARCH=""
FORCE=0

usage() {
    cat <<EOF
Usage: install.sh [options]

Options:
  --version VERSION   Release to install (default: ${CDM_VERSION_DEFAULT})
  --prefix PATH       Installation prefix (default: ${PREFIX})
  --root PATH         Versioned bundle root (default: PREFIX/lib/cdm)
  --arch ARCH         Override the detected architecture (x86_64/aarch64)
  --repo URL          GitHub repository URL (default: ${CDM_REPO_DEFAULT})
  --base-url URL      Release download directory (overrides --version/--repo)
  --force             Replace an already installed version
  -h, --help          Show this help

The tarball checksum (SHA-256) is verified against the release's SHA256SUMS.txt
before anything is extracted. The install layout is:
  <root>/versions/<version>/...   immutable version tree
  <root>/current -> versions/<version>
  <prefix>/bin/cdm, cdm-gui, cdm_native_host

That layout is recognised by \`cdm update apply\` and \`cdm update rollback\`.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --version) VERSION="${2:?--version needs a value}"; shift 2 ;;
        --prefix) PREFIX="${2:?--prefix needs a value}"; shift 2 ;;
        --root) ROOT="${2:?--root needs a value}"; shift 2 ;;
        --arch) ARCH="${2:?--arch needs a value}"; shift 2 ;;
        --repo) REPO="${2:?--repo needs a value}"; shift 2 ;;
        --base-url) BASE_URL="${2:?--base-url needs a value}"; shift 2 ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "install.sh: unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$ARCH" ]]; then
    ARCH="$(uname -m)"
fi
case "$ARCH" in
    amd64) ARCH=x86_64 ;;
    arm64) ARCH=aarch64 ;;
    x86_64|aarch64) ;;
    *) echo "install.sh: unsupported architecture: $ARCH" >&2; exit 1 ;;
esac

if [[ -z "$ROOT" ]]; then
    ROOT="$PREFIX/lib/cdm"
fi
ROOT="${ROOT%/}"
case "$PREFIX" in
    /*) ;;
    *) PREFIX="$(pwd)/$PREFIX" ;;
esac
case "$ROOT" in
    /*) ;;
    *) ROOT="$(pwd)/$ROOT" ;;
esac
VERSION="${VERSION#v}"
if [[ ! "$VERSION" =~ ^[0-9A-Za-z][0-9A-Za-z.+-]*$ ]]; then
    echo "install.sh: invalid version: $VERSION" >&2
    exit 1
fi
ASSET="cdm-${VERSION}-linux-${ARCH}.tar.gz"

if [[ -z "$BASE_URL" ]]; then
    BASE_URL="${REPO%/}/releases/download/v${VERSION}"
fi
BASE_URL="${BASE_URL%/}"

download() {
    local url="$1" out="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fL --retry 3 --retry-delay 2 --connect-timeout 10 -o "$out" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$out" "$url"
    else
        echo "install.sh: curl or wget is required" >&2
        return 1
    fi
}

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

for tool in tar sha256sum; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "install.sh: missing required tool: $tool" >&2
        exit 1
    }
done

echo "==> Downloading cdm ${VERSION} for ${ARCH}"
download "$BASE_URL/$ASSET" "$TMP/$ASSET"
download "$BASE_URL/SHA256SUMS.txt" "$TMP/SHA256SUMS.txt"

if [[ ! -s "$TMP/$ASSET" ]]; then
    echo "install.sh: downloaded archive is empty" >&2
    exit 1
fi

expected="$(awk -v name="$ASSET" \
    '$2 == name || $2 == "*" name { print $1; exit }' \
    "$TMP/SHA256SUMS.txt")"
if [[ ! "$expected" =~ ^[0-9a-fA-F]{64}$ ]]; then
    echo "install.sh: no SHA-256 entry for $ASSET in SHA256SUMS.txt" >&2
    exit 1
fi
actual="$(sha256sum "$TMP/$ASSET" | awk '{ print $1 }')"
if [[ "${actual,,}" != "${expected,,}" ]]; then
    echo "install.sh: checksum mismatch for $ASSET" >&2
    echo "  expected: $expected" >&2
    echo "  actual:   $actual" >&2
    exit 1
fi
echo "==> Verified SHA-256 ${actual}"

mkdir -p "$TMP/unpack"
tar -xzf "$TMP/$ASSET" -C "$TMP/unpack"
SOURCE="$TMP/unpack/cdm-${VERSION}"
if [[ ! -x "$SOURCE/bin/cdm" ]]; then
    echo "install.sh: archive does not contain cdm-${VERSION}/bin/cdm" >&2
    exit 1
fi
if [[ ! -x "$SOURCE/bin/cdm-gui" ]]; then
    echo "install.sh: archive does not contain cdm-${VERSION}/bin/cdm-gui" >&2
    exit 1
fi

versions="$ROOT/versions"
target="$versions/$VERSION"
if [[ -e "$target" && "$FORCE" != "1" ]]; then
    echo "install.sh: $target already exists (use --force to replace it)" >&2
    exit 1
fi

mkdir -p "$versions" "$PREFIX/bin"
if [[ ! -w "$versions" || ! -w "$PREFIX/bin" ]]; then
    echo "install.sh: $PREFIX is not writable; re-run with sudo or choose --prefix" >&2
    exit 1
fi

if [[ -e "$target" ]]; then
    rm -rf "$target"
fi
mv "$SOURCE" "$target"

# Swap `current` atomically so an interrupted install never leaves a broken
# symlink. The link target is relative to the bundle root.
link_tmp="$ROOT/.current.$$"
ln -sfn "versions/$VERSION" "$link_tmp"
mv -Tf "$link_tmp" "$ROOT/current"

for binary in cdm cdm-gui cdm_native_host; do
    if [[ -e "$target/bin/$binary" ]]; then
        ln -sfn "$ROOT/current/bin/$binary" "$PREFIX/bin/$binary"
    fi
done

# Make the desktop entry and icon discoverable without copying the whole tree.
for pair in \
    "applications/cdm.desktop" \
    "icons/hicolor/scalable/apps/cdm.svg"; do
    if [[ -e "$target/share/$pair" ]]; then
        mkdir -p "$(dirname "$PREFIX/share/$pair")"
        ln -sfn "$ROOT/current/share/$pair" "$PREFIX/share/$pair"
    fi
done

printf 'portable\n' > "$target/share/cdm/install-source"

echo "==> Installed cdm ${VERSION} to ${ROOT}"
echo "    current -> versions/${VERSION}"
echo "    ${PREFIX}/bin/cdm"
case ":$PATH:" in
    *":$PREFIX/bin:"*) ;;
    *) echo "    Add ${PREFIX}/bin to PATH to run cdm from any shell." ;;
esac
echo
echo "Next: cdm daemon status"
echo "Update later with: cdm update check && cdm update apply"
