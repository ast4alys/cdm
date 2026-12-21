#!/usr/bin/env bash
# Build a signed .pkg installer for a cdm.app bundle.
#
#   build-pkg.sh --bundle dist/cdm.app --version 0.4.0 \
#                --out dist --marker pkg
#
# The marker tells cdm who owns the installation. Use --marker brew for a
# Homebrew cask build, or --marker pkg for a direct .pkg download. The marker
# is installed at /Library/Application Support/cdm/install-source.
set -euo pipefail

BUNDLE=""
VERSION=""
OUT_DIR="."
MARKER="pkg"
IDENTIFIER="io.github.ast4alys.cdm"

while (($#)); do
  case "$1" in
    --bundle) BUNDLE="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --marker) MARKER="$2"; shift 2 ;;
    --identifier) IDENTIFIER="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$BUNDLE" || -z "$VERSION" ]]; then
  echo "--bundle and --version are required" >&2
  exit 2
fi
if [[ ! -d "$BUNDLE" ]]; then
  echo "app bundle not found: $BUNDLE" >&2
  exit 1
fi
case "$MARKER" in
  pkg|brew) ;;
  *) echo "--marker must be pkg or brew" >&2; exit 2 ;;
esac

STAGING="$(mktemp -d)"
trap 'rm -rf "$STAGING"' EXIT
mkdir -p "$STAGING/Applications" "$STAGING/Library/Application Support/cdm"
cp -R "$BUNDLE" "$STAGING/Applications/cdm.app"
printf '%s\n' "$MARKER" \
  > "$STAGING/Library/Application Support/cdm/install-source"

mkdir -p "$OUT_DIR"
PKG="$OUT_DIR/cdm-$VERSION-macos-universal.pkg"
pkgbuild --root "$STAGING" --identifier "$IDENTIFIER" --version "$VERSION" \
  --install-location "/" "$PKG"

if [[ -n "${CODESIGN_INSTALLER_IDENTITY:-}" ]]; then
  productsign --sign "$CODESIGN_INSTALLER_IDENTITY" "$PKG" "$PKG.signed"
  mv "$PKG.signed" "$PKG"
fi

echo "pkg: $PKG"
