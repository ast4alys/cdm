#!/usr/bin/env python3
"""The C daemon and Rust client must agree on the IPC handshake and wire limits.

`cdm` probes `cdm-gui --ipc-version` before launching it, so a drifted constant
would make every GUI launch fail. A built GUI can also be checked by path.
"""

from __future__ import annotations

import argparse
import re
import struct
import subprocess
import sys
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gui_binary", nargs="?", type=Path)
    args = parser.parse_args()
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

    assert c_version == 25, f"Update the protocol 25 fixtures for v{c_version}"
    assert struct.pack("<H", c_version) == b"\x19\x00"
    assert re.search(r"typedef struct\s*\{\s*uint32_t length;\s*MsgType type;\s*\} MsgHeader;", header)
    for c_name, rust_name, wire in (
        ("MSG_REPLACE_ADDRESS_V1", "ReplaceAddressV1", b"\0\0\0\0\x53\0\0\0"),
        ("MSG_REFRESH_WAIT_V1", "RefreshWaitV1", b"\0\0\0\0\x54\0\0\0"),
        ("MSG_ADD_DOWNLOAD_V4", "AddDownloadV4", b"\0\0\0\0\x55\0\0\0"),
        ("MSG_BROWSER_CONFIRM_CATEGORY_V1", "BrowserConfirmCategoryV1", b"\0\0\0\0\x56\0\0\0"),
        ("MSG_ASSIGN_CATEGORY_V1", "AssignCategoryV1", b"\0\0\0\0\x57\0\0\0"),
        ("MSG_LIST_PAGE_WITH_CATEGORY_V2", "ListPageWithCategoryV2", b"\0\0\0\0\x58\0\0\0"),
        ("MSG_SET_SPEED_LIMIT_V1", "SetSpeedLimitV1", b"\0\0\0\0\x59\0\0\0"),
        ("MSG_QUEUE_LIST_V2", "QueueListV2", struct.pack("<II", 0, 90)),
        ("MSG_QUEUE_CREATE_V2", "QueueCreateV2", struct.pack("<II", 0, 91)),
        ("MSG_QUEUE_UPDATE_V2", "QueueUpdateV2", struct.pack("<II", 0, 92)),
        ("MSG_MANIFEST_PROBE_V1", "ManifestProbeV1", struct.pack("<II", 0, 98)),
        ("MSG_ADD_MANIFEST_V1", "AddManifestV1", struct.pack("<II", 0, 99)),
        ("MSG_HELLO", "Hello", b"\0\0\0\0\x29\0\0\0"),
        ("MSG_SUBSCRIBE_V2", "SubscribeV2", b"\0\0\0\0\x22\0\0\0"),
        ("MSG_BROWSER_CONFIRM_MEDIA_V1", "BrowserConfirmMediaV1", b"\0\0\0\0\x51\0\0\0"),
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

    if args.gui_binary is not None:
        # Capture the Windows GUI process's output and wait for it to exit.
        probe = subprocess.run(
            [args.gui_binary.resolve(), "--ipc-version"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=10,
        )
        if probe.returncode != 0 or probe.stdout.strip() != str(c_version):
            sys.stderr.write(
                f"{args.gui_binary} IPC probe exited with {probe.returncode}, "
                f"reported {probe.stdout.strip()!r}, expected {str(c_version)!r}\n"
            )
            sys.stderr.write(probe.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
