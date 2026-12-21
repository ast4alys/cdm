#!/usr/bin/env bash
# Generate cargo-sources.json for an offline (Flathub) Flatpak build.
#
# The checked-in manifest builds the Rust GUI with network access because the
# GPUI dependency is a large git checkout. Flathub requires every source to be
# pinned and vendored; run this script before submitting and add the resulting
# file to the cdm module's sources.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${1:-$ROOT/packaging/flatpak/cargo-sources.json}"
GENERATOR="${FLATPAK_CARGO_GENERATOR:-flatpak-cargo-generator.py}"

if ! command -v "$GENERATOR" >/dev/null 2>&1; then
    echo "error: $GENERATOR not found" >&2
    echo "Install it from https://github.com/flatpak/flatpak-builder-tools/tree/master/cargo" >&2
    exit 1
fi

"$GENERATOR" -d "$ROOT/cdm-gui" "$OUT"
echo "wrote $OUT"
echo
echo "Add this to the cdm module sources in io.github.ast4alys.cdm.yml:"
echo "  - type: file"
echo "    path: cargo-sources.json"
echo
echo "Then remove the --share=network build argument."
