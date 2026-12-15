#!/usr/bin/env bash
# Build a source RPM for Fedora COPR or `fedpkg copr-build`.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SPEC="$ROOT/packaging/fedora/cdm.spec"
VERSION="$(python3 -B "$ROOT/scripts/version.py" get product)"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
TOPDIR="$(mktemp -d)"
trap 'rm -rf "$TOPDIR"' EXIT

mkdir -p "$TOPDIR"/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS} "$OUT_DIR"
cp "$SPEC" "$TOPDIR/SPECS/cdm.spec"
source_tarball="$TOPDIR/SOURCES/cdm-${VERSION}.tar.gz"
if [[ -n "${CDM_SRPM_COMMIT:-}" ]]; then
    git -C "$ROOT" archive --format=tar --prefix="cdm-${VERSION}/" "$CDM_SRPM_COMMIT" |
        gzip -n > "$source_tarball"
else
    curl -fL --retry 3 -o "$source_tarball" \
        "https://github.com/opu-hossain/cdm/archive/refs/tags/v${VERSION}.tar.gz"
fi

rpmbuild --define "_topdir $TOPDIR" -bs "$TOPDIR/SPECS/cdm.spec"
srpm="$(find "$TOPDIR/SRPMS" -maxdepth 1 -name '*.src.rpm' -print -quit)"
test -n "$srpm"
cp "$srpm" "$OUT_DIR/"
echo "$OUT_DIR/$(basename "$srpm")"
