#!/usr/bin/env python3
"""Update-manifest signing must match the verifier's digest-and-signature shape."""

from __future__ import annotations

import base64
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
SIGNER = ROOT / "scripts" / "sign-update-manifest.py"


def openssl(*args: str) -> subprocess.CompletedProcess[bytes]:
    result = subprocess.run(
        ["openssl", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False
    )
    assert result.returncode == 0, result.stderr.decode()
    return result


def main() -> None:
    if shutil.which("openssl") is None:
        print("skipping: openssl not available")
        return

    digest = hashlib.sha256(b"cdm release asset").hexdigest()
    manifest = {
        "schema": 1,
        "channel": "stable",
        "version": "1.0.0",
        "tag": "v1.0.0",
        "released_at": "2026-12-04T00:00:00Z",
        "min_supported": "1.0.0",
        "rollout": 100,
        "notes_url": "https://example.invalid/releases/v1.0.0",
        "assets": [
            {
                "os": "linux",
                "arch": "x86_64",
                "format": "tarball",
                "url": "https://example.invalid/cdm-1.0.0-linux-x86_64.tar.gz",
                "size": 16,
                "sha256": digest,
            }
        ],
    }

    with tempfile.TemporaryDirectory(prefix="cdm-sign-manifest-") as temp:
        directory = pathlib.Path(temp)
        key = directory / "key.pem"
        public_key = directory / "public.pem"
        manifest_path = directory / "update-stable.json"
        openssl("genpkey", "-algorithm", "ED25519", "-out", str(key))
        openssl("pkey", "-in", str(key), "-pubout", "-out", str(public_key))
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")

        result = subprocess.run(
            [sys.executable, "-B", str(SIGNER), "--key", str(key), str(manifest_path)],
            text=True,
            capture_output=True,
            check=False,
        )
        assert result.returncode == 0, result.stdout + result.stderr

        signed = json.loads(manifest_path.read_text(encoding="utf-8"))
        signature = base64.b64decode(signed["assets"][0]["signature"])
        assert len(signature) == 64

        digest_path = directory / "digest.bin"
        signature_path = directory / "signature.bin"
        digest_path.write_bytes(bytes.fromhex(digest))
        signature_path.write_bytes(signature)
        openssl(
            "pkeyutl",
            "-verify",
            "-pubin",
            "-inkey",
            str(public_key),
            "-rawin",
            "-in",
            str(digest_path),
            "-sigfile",
            str(signature_path),
        )
        digest_path.write_bytes(hashlib.sha256(
            b"cdm-update-manifest-v1\n" + manifest_path.read_bytes()
        ).digest())
        signature_path.write_bytes(base64.b64decode(
            manifest_path.with_suffix(".json.sig").read_bytes()
        ))
        openssl("pkeyutl", "-verify", "-pubin", "-inkey", str(public_key),
                "-rawin", "-in", str(digest_path), "-sigfile", str(signature_path))

        # A manifest without assets must fail instead of producing a silent no-op.
        empty = directory / "empty.json"
        empty.write_text(json.dumps({"assets": []}), encoding="utf-8")
        missing = subprocess.run(
            [sys.executable, "-B", str(SIGNER), "--key", str(key), str(empty)],
            text=True,
            capture_output=True,
            check=False,
        )
        assert missing.returncode != 0


if __name__ == "__main__":
    try:
        main()
    except AssertionError as error:
        print(error, file=sys.stderr)
        raise
