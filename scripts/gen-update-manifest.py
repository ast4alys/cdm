#!/usr/bin/env python3
"""Generate and validate static cdm update manifests.

The release workflow passes its downloaded asset directory to this script.  It
writes one manifest per channel/OS/architecture plus a combined per-channel feed,
computes the SHA-256 digest and size for every asset, and validates the result
against `packaging/update-manifest.schema.json` before writing it.

    gen-update-manifest.py --assets dist --out-dir manifests
    gen-update-manifest.py --check manifests/update-rc.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import quote

sys.path.insert(0, str(Path(__file__).resolve().parent))
import version as version_service  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SCHEMA = ROOT / "packaging/update-manifest.schema.json"
DEFAULT_REPO = "https://github.com/opu-hossain/cdm"

OS_NAMES = {
    "linux": "linux",
    "macos": "macos",
    "osx": "macos",
    "darwin": "macos",
    "windows": "windows",
}
ARCH_NAMES = {
    "amd64": "x86_64",
    "x86_64": "x86_64",
    "x64": "x86_64",
    "arm64": "aarch64",
    "aarch64": "aarch64",
    "i386": "i686",
    "i686": "i686",
    "x86": "i686",
    "armhf": "armv7l",
    "armv7hl": "armv7l",
    "armv7l": "armv7l",
    "universal": "universal",
}
FORMATS = (
    ("-setup.exe", "setup"),
    (".pkg.tar.zst", "pacman"),
    (".tar.gz", "tarball"),
    (".tar.xz", "tarball"),
    (".tar.zst", "tarball"),
    (".tgz", "tarball"),
    (".appimage", "appimage"),
    (".deb", "deb"),
    (".rpm", "rpm"),
    (".zip", "zip"),
    (".msi", "msi"),
    (".dmg", "dmg"),
)
SEMVER = re.compile(
    r"^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$"
)
DATE_TIME = re.compile(
    r"^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}"
    r"(\.[0-9]+)?(Z|[+-][0-9]{2}:[0-9]{2})$"
)


class ManifestError(ValueError):
    """An unreadable asset directory or an invalid manifest."""


def _is_type(value: object, name: str) -> bool:
    if name == "object":
        return isinstance(value, dict)
    if name == "array":
        return isinstance(value, list)
    if name == "string":
        return isinstance(value, str)
    if name == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if name == "number":
        return isinstance(value, (int, float)) and not isinstance(value, bool)
    if name == "boolean":
        return isinstance(value, bool)
    if name == "null":
        return value is None
    return True


def validate(value: object, schema: dict, path: str = "$") -> list[str]:
    """Validate the small JSON Schema subset used by the manifest schema."""
    errors: list[str] = []
    if "const" in schema and value != schema["const"]:
        errors.append(f"{path}: expected {schema['const']!r}")
    if "enum" in schema and value not in schema["enum"]:
        errors.append(f"{path}: expected one of {schema['enum']!r}")
    if "type" in schema:
        names = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not any(_is_type(value, name) for name in names):
            errors.append(f"{path}: expected type {schema['type']!r}")
            return errors
    if isinstance(value, str):
        if "pattern" in schema and not re.search(schema["pattern"], value):
            errors.append(f"{path}: does not match {schema['pattern']!r}")
        if "minLength" in schema and len(value) < schema["minLength"]:
            errors.append(f"{path}: shorter than {schema['minLength']}")
        if "maxLength" in schema and len(value) > schema["maxLength"]:
            errors.append(f"{path}: longer than {schema['maxLength']}")
        if schema.get("format") == "date-time" and not DATE_TIME.match(value):
            errors.append(f"{path}: not an RFC 3339 UTC date-time")
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        if "minimum" in schema and value < schema["minimum"]:
            errors.append(f"{path}: less than {schema['minimum']}")
        if "maximum" in schema and value > schema["maximum"]:
            errors.append(f"{path}: greater than {schema['maximum']}")
    if isinstance(value, dict):
        properties = schema.get("properties", {})
        for key in schema.get("required", []):
            if key not in value:
                errors.append(f"{path}: missing required field {key!r}")
        for key, child in properties.items():
            if key in value:
                errors.extend(validate(value[key], child, f"{path}.{key}"))
        if schema.get("additionalProperties") is False:
            extra = sorted(set(value) - set(properties))
            if extra:
                errors.append(f"{path}: unexpected field(s) {', '.join(extra)}")
    if isinstance(value, list):
        if "minItems" in schema and len(value) < schema["minItems"]:
            errors.append(f"{path}: fewer than {schema['minItems']} item(s)")
        if "maxItems" in schema and len(value) > schema["maxItems"]:
            errors.append(f"{path}: more than {schema['maxItems']} item(s)")
        items = schema.get("items")
        if isinstance(items, dict):
            for index, item in enumerate(value):
                errors.extend(validate(item, items, f"{path}[{index}]"))
    if "if" in schema and not validate(value, schema["if"], path):
        errors.extend(validate(value, schema["then"], path))
    return errors


def _asset_format(name: str) -> str | None:
    lower = name.lower()
    if (lower == "install.sh" or lower.startswith("sha256sums")
            or lower.endswith((".json", ".sig", ".sha256", ".asc"))):
        return None
    for suffix, kind in FORMATS:
        if lower.endswith(suffix):
            return kind
    raise ManifestError(f"{name}: unsupported release asset type")


def _asset_stem(name: str) -> tuple[str, str]:
    lower = name.lower()
    for suffix, kind in FORMATS:
        if lower.endswith(suffix):
            return name[: -len(suffix)], kind
    raise ManifestError(f"{name}: unsupported release asset type")


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def describe_asset(path: Path, expected_version: str, base_url: str) -> dict:
    stem, asset_format = _asset_stem(path.name)
    parts = stem.split("-")
    if len(parts) < 4 or parts[0] != "cdm":
        raise ManifestError(f"{path.name}: expected cdm-<version>-<os>-<arch>")

    os_index = next(
        (index for index in range(len(parts) - 1, 0, -1) if parts[index] in OS_NAMES),
        None,
    )
    if os_index is None:
        raise ManifestError(f"{path.name}: missing linux/macos/windows component")
    version = "-".join(parts[1:os_index])
    if version != expected_version:
        raise ManifestError(
            f"{path.name}: version is {version!r}, expected {expected_version!r}"
        )

    arch_raw = "-".join(parts[os_index + 1 :])
    if not arch_raw or arch_raw not in ARCH_NAMES:
        raise ManifestError(f"{path.name}: unsupported architecture {arch_raw!r}")
    if asset_format == "setup" and path.name != f"cdm-{version}-windows-x86_64-setup.exe":
        raise ManifestError(f"{path.name}: expected cdm-<version>-windows-x86_64-setup.exe")

    return {
        "os": OS_NAMES[parts[os_index]],
        "arch": ARCH_NAMES[arch_raw],
        "format": asset_format,
        "url": f"{base_url.rstrip('/')}/{quote(path.name)}",
        "size": path.stat().st_size,
        "sha256": _sha256(path),
    }


def build_manifest(
    *,
    channel: str,
    version: str,
    tag: str,
    released_at: str,
    min_supported: str,
    rollout: int,
    kill_switch: bool,
    notes_url: str,
    assets: list[dict],
) -> dict:
    return {
        "schema": 1,
        "channel": channel,
        "version": version,
        "tag": tag,
        "released_at": released_at,
        "min_supported": min_supported,
        "rollout": rollout,
        "kill_switch": kill_switch,
        "notes_url": notes_url,
        "assets": sorted(
            assets,
            key=lambda asset: (asset["os"], asset["arch"], asset["format"]),
        ),
    }


def _write_manifest(path: Path, manifest: dict, schema: dict) -> None:
    errors = validate(manifest, schema)
    if errors:
        raise ManifestError(f"{path}: " + "; ".join(errors))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def _now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def generate(args: argparse.Namespace) -> int:
    if not args.assets or not args.out_dir:
        raise ManifestError("--assets and --out-dir are required to generate manifests")

    release = version_service.load_release(Path(args.release_file))
    version = args.version or release.product
    if not SEMVER.match(version):
        raise ManifestError(f"invalid --version {version!r}")
    tag = args.tag or f"v{version}"
    channel = args.channel or release.channel
    min_supported = args.min_supported or version_service.minimum_supported(version)
    if not SEMVER.match(min_supported):
        raise ManifestError(f"invalid --min-supported {min_supported!r}")
    if not 0 <= args.rollout <= 100:
        raise ManifestError("--rollout must be between 0 and 100")

    base_url = args.base_url or f"{DEFAULT_REPO}/releases/download/{tag}"
    notes_url = args.notes_url or f"{DEFAULT_REPO}/releases/tag/{tag}"
    released_at = args.released_at or _now()

    asset_dir = Path(args.assets)
    if not asset_dir.is_dir():
        raise ManifestError(f"asset directory not found: {asset_dir}")
    assets: list[dict] = []
    for path in sorted(asset_dir.iterdir()):
        if not path.is_file():
            continue
        if _asset_format(path.name) is None:
            continue
        assets.append(describe_asset(path, version, base_url))
    if not assets:
        raise ManifestError(f"no supported release assets in {asset_dir}")

    schema = json.loads(Path(args.schema).read_text(encoding="utf-8"))
    out_dir = Path(args.out_dir)

    groups: dict[tuple[str, str], list[dict]] = {}
    for asset in assets:
        groups.setdefault((asset["os"], asset["arch"]), []).append(asset)

    for (os_name, arch), group in sorted(groups.items()):
        manifest = build_manifest(
            channel=channel,
            version=version,
            tag=tag,
            released_at=released_at,
            min_supported=min_supported,
            rollout=args.rollout,
            kill_switch=args.kill_switch,
            notes_url=notes_url,
            assets=group,
        )
        _write_manifest(out_dir / f"update-{channel}-{os_name}-{arch}.json", manifest, schema)

    if not args.no_combined:
        combined = build_manifest(
            channel=channel,
            version=version,
            tag=tag,
            released_at=released_at,
            min_supported=min_supported,
            rollout=args.rollout,
            kill_switch=args.kill_switch,
            notes_url=notes_url,
            assets=assets,
        )
        _write_manifest(out_dir / f"update-{channel}.json", combined, schema)
    return 0


def check(paths: list[str], schema_path: str) -> int:
    schema = json.loads(Path(schema_path).read_text(encoding="utf-8"))
    failed = False
    for name in paths:
        path = Path(name)
        try:
            manifest = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            print(f"{path}: {error}", file=sys.stderr)
            failed = True
            continue
        errors = validate(manifest, schema)
        if errors:
            for error in errors:
                print(f"{path}: {error}", file=sys.stderr)
            failed = True
        else:
            print(f"{path}: valid")
    return 1 if failed else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release-file", default=str(version_service.RELEASE_FILE))
    parser.add_argument("--schema", default=str(DEFAULT_SCHEMA))
    parser.add_argument("--assets", help="directory containing release assets")
    parser.add_argument("--out-dir", help="directory for generated manifests")
    parser.add_argument("--channel", choices=("rc", "stable"))
    parser.add_argument("--version", help="resolved product version without a leading v")
    parser.add_argument("--tag", help="release tag (defaults to vVERSION)")
    parser.add_argument("--notes-url", help="release notes URL")
    parser.add_argument("--base-url", help="asset download base URL")
    parser.add_argument("--min-supported", help="oldest supported product version")
    parser.add_argument("--rollout", type=int, default=100, help="rollout percentage (0-100)")
    parser.add_argument(
        "--kill-switch",
        action="store_true",
        help="mark the release as paused for every client",
    )
    parser.add_argument("--released-at", help="RFC 3339 release timestamp")
    parser.add_argument("--no-combined", action="store_true", help="skip update-<channel>.json")
    parser.add_argument(
        "--check",
        action="append",
        metavar="PATH",
        help="validate an existing manifest instead of generating (repeatable)",
    )
    args = parser.parse_args(argv)
    try:
        if args.check:
            return check(args.check, args.schema)
        return generate(args)
    except (OSError, ManifestError, json.JSONDecodeError) as error:
        print(f"update manifest: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
