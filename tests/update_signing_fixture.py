"""Sign loopback update fixtures with the explicitly configured RFC 8032 key."""

import base64
from functools import lru_cache
import hashlib
from pathlib import Path
import subprocess
import tempfile


@lru_cache(maxsize=32)
def sign(data: bytes) -> bytes:
    key = bytes.fromhex(
        "302e020100300506032b657004220420"
        "9d61b19deffd5a60ba844af492ec2cc4"
        "4449c5697b326919703bac031cae7f60"
    )
    with tempfile.TemporaryDirectory(prefix="cdm-feed-signing-") as directory:
        key_path = Path(directory) / "test-key.der"
        digest = Path(directory) / "digest"
        key_path.write_bytes(key)
        digest.write_bytes(hashlib.sha256(data).digest())
        signature = subprocess.check_output(
            ["openssl", "pkeyutl", "-sign", "-rawin", "-keyform", "DER",
             "-inkey", key_path, "-in", digest]
        )
    return base64.b64encode(signature)


def sign_feed(body: bytes) -> bytes:
    return sign(b"cdm-update-manifest-v1\n" + body)
