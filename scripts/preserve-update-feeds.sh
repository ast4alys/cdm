#!/usr/bin/env bash
# Copy the other channel's unchanged manifests and print whether to mark this release latest.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RELEASE_CHANNEL="${1:?release channel required}"
RELEASE_VERSION="${2:?release version required}"
assets_dir="${3:?release asset directory required}"

feed_version() {
  python3 -B "$root/scripts/gen-update-manifest.py" --check "$1" >&2 || return
  python3 - "$1" "$2" <<'PY'
import json
import sys
from pathlib import Path

manifest = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
if manifest["channel"] != sys.argv[2]:
    sys.exit(f"{sys.argv[1]} has the wrong update channel")
print(manifest["version"])
PY
}

prior="$(mktemp -d)"
trap 'rm -rf "$prior"' EXIT
latest="$(gh release list --exclude-drafts --exclude-pre-releases --limit 100 \
  --json isLatest,tagName --jq '.[] | select(.isLatest) | .tagName')"
make_latest=true

if [[ -n "$latest" ]]; then
  assets="$(gh release view "$latest" --json assets --jq '.assets[].name')"
  current_feed="update-$RELEASE_CHANNEL.json"
  if grep -Fxq "$current_feed" <<< "$assets"; then
    gh release download "$latest" --pattern "$current_feed" --dir "$prior" >&2
    current_version="$(feed_version "$prior/$current_feed" "$RELEASE_CHANNEL")"
    newest_version="$(printf '%s\n' "$current_version" "$RELEASE_VERSION" | sort -V | tail -n 1)"
    if [[ "$newest_version" != "$RELEASE_VERSION" ]]; then
      make_latest=false
      if [[ "${RELEASE_ROLLOUT:-100}" != 100 || "${RELEASE_KILL_SWITCH:-false}" == true ]]; then
        echo "::error::Rollout and withdrawal apply to the active release in a channel." >&2
        exit 1
      fi
    fi
  fi

  other_channel=stable
  if [[ "$RELEASE_CHANNEL" == stable ]]; then
    other_channel=rc
  fi
  if [[ "$make_latest" == true ]] && grep -Fxq "update-$other_channel.json" <<< "$assets"; then
    gh release download "$latest" --pattern "update-$other_channel*.json" --dir "$prior" >&2
    for manifest in "$prior"/update-"$other_channel"*.json; do
      feed_version "$manifest" "$other_channel" >/dev/null
      signature="$(basename "$manifest").sig"
      if grep -Fxq "$signature" <<< "$assets"; then
        gh release download "$latest" --pattern "$signature" --dir "$prior" >&2
      fi
      python3 -B - "$manifest" "$prior/$signature" <<'PYTHON'
import base64
import binascii
import json
import sys
from pathlib import Path

manifest, signature = map(Path, sys.argv[1:])
if signature.exists():
    try:
        if len(base64.b64decode(signature.read_bytes().strip(), validate=True)) != 64:
            raise ValueError("expected a 64-byte Ed25519 signature")
    except (ValueError, binascii.Error) as error:
        sys.exit(f"{signature.name}: {error}")
elif any("signature" in asset for asset in json.loads(manifest.read_bytes())["assets"]):
    sys.exit(f"{manifest.name}: signed assets require a detached feed signature")
PYTHON
      cp "$manifest" "$assets_dir/"
      if [[ -f "$prior/$signature" ]]; then
        cp "$prior/$signature" "$assets_dir/"
      fi
    done
  fi
fi

printf '%s\n' "$make_latest"
