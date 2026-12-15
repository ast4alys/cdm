#!/usr/bin/env python3
"""Sign update manifests and their asset digests with Ed25519.

The cdm verifier (src/update/signature.c) accepts a base64 Ed25519 signature over
the 32 raw SHA-256 digest bytes of each release asset. The public key is embedded
at build time with -DDOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX=<64 hex chars>.
The detached .json.sig file signs the digest of the UTF-8 manifest prefixed
with the bytes cdm-update-manifest-v1 followed by a newline.

    openssl genpkey -algorithm ED25519 -out update-signing-key.pem
    scripts/sign-update-manifest.py --key update-signing-key.pem \
        dist/update-stable.json dist/update-stable-linux-x86_64.json

If a manifest has no `signature` field, `cdm update download` accepts the asset
based on its SHA-256 alone. Signing is required for stable releases; the release
workflow enables it when UPDATE_SIGNING_KEY is configured.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


class SigningError(ValueError):
    """A malformed manifest, key, or openssl invocation."""


def sign_digest(openssl: str, key: Path, digest: bytes) -> str:
    if len(digest) != 32:
        raise SigningError("asset digest is not 32 bytes")
    with tempfile.TemporaryDirectory(prefix="cdm-sign-") as temp:
        digest_path = Path(temp) / "digest.bin"
        signature_path = Path(temp) / "signature.bin"
        digest_path.write_bytes(digest)
        command = [
            openssl,
            "pkeyutl",
            "-sign",
            "-inkey",
            str(key),
            "-rawin",
            "-in",
            str(digest_path),
            "-out",
            str(signature_path),
        ]
        if os.environ.get("CDM_UPDATE_KEY_PASSPHRASE"):
            command[3:3] = ["-passin", "env:CDM_UPDATE_KEY_PASSPHRASE"]
        result = subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if result.returncode != 0:
            raise SigningError(
                (result.stderr or result.stdout or "openssl pkeyutl failed").strip()
            )
        signature = signature_path.read_bytes()
    if len(signature) != 64:
        raise SigningError(
            f"openssl produced a {len(signature)}-byte signature, expected 64"
        )
    return base64.b64encode(signature).decode("ascii")


def sign_manifest(path: Path, key: Path, openssl: str) -> int:
    try:
        manifest = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise SigningError(f"{path}: {error}") from error
    assets = manifest.get("assets")
    if not isinstance(assets, list) or not assets:
        raise SigningError(f"{path}: no assets to sign")
    for index, asset in enumerate(assets):
        if not isinstance(asset, dict):
            raise SigningError(f"{path}: asset {index} is not an object")
        digest_hex = asset.get("sha256")
        if not isinstance(digest_hex, str) or len(digest_hex) != 64:
            raise SigningError(f"{path}: asset {index} has no SHA-256 digest")
        try:
            digest = bytes.fromhex(digest_hex)
        except ValueError as error:
            raise SigningError(f"{path}: asset {index} has an invalid digest") from error
        asset["signature"] = sign_digest(openssl, key, digest)
    body = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
    feed_digest = hashlib.sha256(b"cdm-update-manifest-v1\n" + body).digest()
    feed_signature = sign_digest(openssl, key, feed_digest)
    path.write_bytes(body)
    path.with_suffix(path.suffix + ".sig").write_bytes(feed_signature.encode("ascii") + b"\n")
    return len(assets)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--key", required=True, type=Path, help="Ed25519 private key PEM")
    parser.add_argument(
        "--openssl", default=os.environ.get("OPENSSL", "openssl"), help="openssl binary"
    )
    parser.add_argument("manifests", nargs="+", type=Path)
    args = parser.parse_args(argv)

    if not args.key.is_file():
        print(f"sign update manifest: key not found: {args.key}", file=sys.stderr)
        return 1
    try:
        signed = 0
        for path in args.manifests:
            count = sign_manifest(path, args.key, args.openssl)
            signed += count
            print(f"{path}: signed {count} asset(s)")
    except SigningError as error:
        print(f"sign update manifest: {error}", file=sys.stderr)
        return 1
    if signed == 0:
        print("sign update manifest: no assets were signed", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
