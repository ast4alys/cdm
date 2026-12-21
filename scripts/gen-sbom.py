#!/usr/bin/env python3
"""Generate a CycloneDX SBOM for a cdm release directory.

The release workflow runs this after the packages and update manifests are
assembled. The JSON is deterministic for a fixed asset set, version, commit,
and timestamp, so two identical builds produce byte-identical SBOMs.

    gen-sbom.py --assets dist --out dist/cdm-sbom.cdx.json \
        --version 0.4.0 --commit deadbeef
    gen-sbom.py --check dist/cdm-sbom.cdx.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REPO_URL = "https://github.com/ast4alys/cdm"
SPEC_VERSION = "1.5"
HASH_RE = re.compile(r"^[0-9a-f]{64}$")
SEMVER_RE = re.compile(
    r"^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$"
)
IGNORED_PREFIXES = ("SHA256SUMS", "update-")
IGNORED_SUFFIXES = (".sig", ".sha256", ".asc")
IGNORED_NAMES = {"cdm-sbom.cdx.json", "cdm-sbom.json"}


class SbomError(ValueError):
    """An unreadable asset directory or an invalid SBOM."""


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _include(path: Path) -> bool:
    name = path.name
    if name in IGNORED_NAMES or name.startswith(IGNORED_PREFIXES):
        return False
    if name.endswith(IGNORED_SUFFIXES):
        return False
    return path.is_file() and not path.is_symlink()


def _timestamp(explicit: str | None) -> str:
    if explicit:
        try:
            datetime.fromisoformat(explicit.replace("Z", "+00:00"))
        except ValueError as error:
            raise SbomError(f"invalid --timestamp {explicit!r}") from error
        return explicit
    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    if epoch:
        try:
            moment = datetime.fromtimestamp(int(epoch), tz=timezone.utc)
        except (ValueError, OSError) as error:
            raise SbomError(f"invalid SOURCE_DATE_EPOCH {epoch!r}") from error
        return moment.strftime("%Y-%m-%dT%H:%M:%SZ")
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _serial(version: str, commit: str, components: list[dict]) -> str:
    seed = json.dumps(
        {
            "version": version,
            "commit": commit,
            "components": [
                (item["name"], item["hashes"][0]["content"]) for item in components
            ],
        },
        sort_keys=True,
        separators=(",", ":"),
    )
    return f"urn:uuid:{uuid.uuid5(uuid.NAMESPACE_URL, seed)}"


def build_sbom(
    assets: Path,
    *,
    version: str,
    commit: str,
    timestamp: str,
    source_url: str = REPO_URL,
) -> dict:
    if not SEMVER_RE.match(version):
        raise SbomError(f"invalid version {version!r}")
    if not assets.is_dir():
        raise SbomError(f"asset directory not found: {assets}")

    components: list[dict] = []
    for path in sorted(assets.iterdir(), key=lambda item: item.name):
        if not _include(path):
            continue
        digest = _sha256(path)
        components.append(
            {
                "type": "file",
                "bom-ref": f"{source_url}/releases/download/v{version}/{path.name}",
                "name": path.name,
                "hashes": [{"alg": "SHA-256", "content": digest}],
                "properties": [
                    {"name": "cdm:size", "value": str(path.stat().st_size)},
                    {"name": "cdm:release", "value": version},
                ],
            }
        )
    if not components:
        raise SbomError(f"no release assets found in {assets}")

    return {
        "bomFormat": "CycloneDX",
        "specVersion": SPEC_VERSION,
        "serialNumber": _serial(version, commit, components),
        "version": 1,
        "metadata": {
            "timestamp": timestamp,
            "tools": {
                "components": [
                    {
                        "type": "application",
                        "name": "gen-sbom.py",
                        "version": "1",
                    }
                ]
            },
            "component": {
                "type": "application",
                "bom-ref": f"pkg:github/ast4alys/cdm@{version}",
                "name": "cdm",
                "version": version,
                "licenses": [{"license": {"id": "MIT"}}],
                "externalReferences": [
                    {"type": "website", "url": source_url},
                    {"type": "vcs", "url": f"{source_url}.git"},
                    {"type": "distribution", "url": f"{source_url}/releases/tag/v{version}"},
                ],
                "properties": [{"name": "cdm:build_commit", "value": commit}],
            },
        },
        "components": components,
    }


def validate(document: object) -> list[str]:
    errors: list[str] = []
    if not isinstance(document, dict):
        return ["SBOM must be a JSON object"]
    if document.get("bomFormat") != "CycloneDX":
        errors.append('bomFormat must be "CycloneDX"')
    if document.get("specVersion") != SPEC_VERSION:
        errors.append(f"specVersion must be {SPEC_VERSION}")
    serial = document.get("serialNumber")
    if not isinstance(serial, str) or not serial.startswith("urn:uuid:"):
        errors.append("serialNumber must be a urn:uuid value")

    metadata = document.get("metadata")
    if not isinstance(metadata, dict):
        errors.append("metadata must be an object")
    else:
        component = metadata.get("component")
        if not isinstance(component, dict):
            errors.append("metadata.component must be an object")
        else:
            if component.get("name") != "cdm":
                errors.append("metadata.component.name must be cdm")
            version = component.get("version")
            if not isinstance(version, str) or not SEMVER_RE.match(version):
                errors.append("metadata.component.version must be SemVer")

    components = document.get("components")
    if not isinstance(components, list) or not components:
        errors.append("components must be a non-empty list")
        return errors
    names: set[str] = set()
    for index, component in enumerate(components):
        where = f"components[{index}]"
        if not isinstance(component, dict):
            errors.append(f"{where} must be an object")
            continue
        name = component.get("name")
        if not isinstance(name, str) or not name:
            errors.append(f"{where}.name must be a non-empty string")
            continue
        if name in names:
            errors.append(f"duplicate component {name!r}")
        names.add(name)
        hashes = component.get("hashes")
        if not isinstance(hashes, list) or not hashes:
            errors.append(f"{where}.hashes must be a non-empty list")
            continue
        for entry in hashes:
            if not isinstance(entry, dict) or entry.get("alg") != "SHA-256":
                errors.append(f"{where}.hashes must use SHA-256")
                continue
            digest = entry.get("content")
            if not isinstance(digest, str) or not HASH_RE.match(digest):
                errors.append(f"{where}.hashes[].content must be 64 hex digits")
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets", help="directory containing release assets")
    parser.add_argument("--out", help="write the CycloneDX SBOM here")
    parser.add_argument("--version", help="product version (defaults to .release.toml)")
    parser.add_argument("--commit", default=os.environ.get("GITHUB_SHA", ""),
                        help="source commit recorded in the SBOM")
    parser.add_argument("--timestamp", help="RFC 3339 timestamp (or SOURCE_DATE_EPOCH)")
    parser.add_argument("--source-url", default=REPO_URL)
    parser.add_argument("--check", metavar="PATH", help="validate an existing SBOM")
    args = parser.parse_args(argv)

    try:
        if args.check:
            document = json.loads(Path(args.check).read_text(encoding="utf-8"))
            errors = validate(document)
            if errors:
                for error in errors:
                    print(f"{args.check}: {error}", file=sys.stderr)
                return 1
            print(f"{args.check}: valid")
            return 0

        if not args.assets or not args.out:
            raise SbomError("--assets and --out are required to generate an SBOM")
        version = args.version
        if not version:
            sys.path.insert(0, str(Path(__file__).resolve().parent))
            import version as version_service  # noqa: PLC0415

            version = version_service.load_release(ROOT / ".release.toml").product
        document = build_sbom(
            Path(args.assets),
            version=version,
            commit=args.commit.strip() or "unknown",
            timestamp=_timestamp(args.timestamp),
            source_url=args.source_url,
        )
        errors = validate(document)
        if errors:
            raise SbomError("; ".join(errors))
        output = Path(args.out)
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {output}")
        return 0
    except (OSError, SbomError, json.JSONDecodeError) as error:
        print(f"SBOM: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
