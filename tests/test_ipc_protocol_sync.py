#!/usr/bin/env python3
"""The C daemon and Rust client must agree on the IPC handshake and wire limits.

`cdm` probes `cdm-gui --ipc-version` before launching it, so a drifted constant
would make every GUI launch fail. Keep this check independent of a built tree.
"""

from __future__ import annotations

import re
import struct
import sys
from pathlib import Path


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    header = (root / "src" / "platform" / "ipc_protocol.h").read_text(encoding="utf-8")
    client = (root / "cdm-gui" / "src" / "ipc" / "mod.rs").read_text(encoding="utf-8")

    c_match = re.search(r"#define\s+IPC_PROTOCOL_VERSION\s+(\d+)", header)
    rust_match = re.search(
        r"pub const PROTOCOL_VERSION:\s*u16\s*=\s*(\d+)", client
    )
    if not c_match or not rust_match:
        sys.stderr.write("could not find both protocol version constants\n")
        return 1

    c_version = int(c_match.group(1))
    rust_version = int(rust_match.group(1))
    if c_version != rust_version:
        sys.stderr.write(
            "IPC protocol drift: ipc_protocol.h is v"
            f"{c_version}, cdm-gui is v{rust_version}\n"
        )
        return 1

    assert c_version == 21, f"Update the protocol 21 fixtures for v{c_version}"
    assert struct.pack("<H", c_version) == b"\x15\x00"
    assert re.search(r"typedef struct\s*\{\s*uint32_t length;\s*MsgType type;\s*\} MsgHeader;", header)
    for c_name, rust_name, wire in (
        ("MSG_HELLO", "Hello", b"\0\0\0\0\x29\0\0\0"),
        ("MSG_SUBSCRIBE_V2", "SubscribeV2", b"\0\0\0\0\x22\0\0\0"),
    ):
        c_type = re.search(rf"\b{c_name}\s*=\s*(\d+)", header)
        rust_type = re.search(rf"\b{rust_name}\s*=\s*(\d+)", client)
        assert c_type and rust_type, (c_name, rust_name)
        assert struct.pack("<II", 0, int(c_type[1])) == wire
        assert struct.pack("<II", 0, int(rust_type[1])) == wire

    for c_name, rust_name, limit in (
        ("IPC_MAX_FRAME_SIZE", "MAX_FRAME_SIZE", 32768),
        ("IPC_MAX_PATH_LEN", "MAX_PATH_LEN", 1024),
    ):
        c_limit = re.search(rf"^#define\s+{c_name}\s+(\d+)\b", header, re.MULTILINE)
        rust_limit = re.search(rf"pub const {rust_name}:\s*\w+\s*=\s*(\d+)(?:\s*\*\s*(\d+))?;", client)
        assert c_limit and rust_limit, (c_name, rust_name)
        assert int(c_limit[1]) == int(rust_limit[1]) * int(rust_limit[2] or "1") == limit
    return 0


if __name__ == "__main__":
    sys.exit(main())
