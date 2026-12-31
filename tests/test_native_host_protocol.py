#!/usr/bin/env python3
"""Exercise the native host's actual stdin/stdout framing contract."""

import json
import ctypes
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading


def frame(payload: bytes) -> bytes:
    return struct.pack("=I", len(payload)) + payload


def decode_frames(data: bytes) -> list[dict]:
    messages = []
    offset = 0
    while offset < len(data):
        assert len(data) - offset >= 4, "stray bytes on protocol stdout"
        length = struct.unpack_from("=I", data, offset)[0]
        offset += 4
        assert 0 < length <= 1024 * 1024
        assert len(data) - offset >= length, "truncated native response"
        messages.append(json.loads(data[offset : offset + length]))
        offset += length
    return messages


def check_frame_boundaries(host, env):
    request_id = "résumé ☃\r\nwith a newline"
    payload = json.dumps({"type": "unsupported", "request_id": request_id},
                         ensure_ascii=False, indent=2).replace("\n", "\r\n").encode()
    # Put Ctrl-Z in the binary length prefix, where a text stream treats it as EOF.
    payload += b" " * ((0x1A - len(payload)) % 256)
    result = subprocess.run([host], input=frame(payload), env=env,
                            capture_output=True, timeout=5)
    assert result.returncode == 0, result.stderr
    messages = decode_frames(result.stdout)
    assert len(messages) == 1 and messages[0]["type"] == "error", messages
    assert messages[0]["request_id"] == request_id, messages

    for malformed in (struct.pack("=I", 0), b"\x02\x00", frame(b"{}")[:-1],
                      struct.pack("=I", 1024 * 1024 + 1)):
        result = subprocess.run([host], input=malformed, env=env,
                                capture_output=True, timeout=5)
        assert result.returncode != 0, malformed
        assert result.stdout == b"", "diagnostics leaked to protocol stdout"


def check_batch_handoff(host, env, root):
    gui = Path(root) / "batch-gui"
    received = Path(root) / "received-batch.json"
    gui.write_text(
        f"#!{sys.executable}\n"
        "import os, pathlib, sys\n"
        "if sys.argv[1:] == ['--ipc-version']:\n"
        "    print(os.environ['CDM_TEST_IPC_VERSION'])\n"
        "else:\n"
        "    assert sys.argv[1:] == ['--browser-batch']\n"
        f"    pathlib.Path({str(received)!r}).write_bytes(sys.stdin.buffer.read())\n"
        "    os.write(int(os.environ['CDM_BROWSER_READY_FD']), b'R')\n"
    )
    gui.chmod(0o700)
    header = Path(__file__).resolve().parents[1] / "src/platform/ipc_protocol.h"
    version = re.search(r"#define IPC_PROTOCOL_VERSION (\d+)", header.read_text())[1]
    batch_env = {**env, "CDM_GUI_BINARY": str(gui), "CDM_TEST_IPC_VERSION": version}

    def request(message):
        result = subprocess.run([host], input=frame(json.dumps(message).encode()),
                                env=batch_env, capture_output=True, timeout=10, check=True)
        reply, = decode_frames(result.stdout)
        return reply

    urls = [f"https://example.invalid/{i}/file?token=" + "x" * 1000 for i in range(40)]
    urls.append({"url": "https://school.invalid/mod/resource/view.php?id=3",
                 "label": "Announcement", "badge": "PDF"})
    batch = {"type": "batch_add", "urls": urls, "truncated": True, "cookie": "private"}
    for rejected in ([], ["file:///etc/passwd"], ["https://user:password@example.invalid/"],
                     ["https://example.invalid/\r\n"], urls * 13):
        assert request({**batch, "urls": rejected})["type"] == "error"
        assert not received.exists()
    assert request(batch) == {"type": "batch_opened"}
    assert json.loads(received.read_bytes()) == {"urls": urls, "truncated": True}


def main(host: str) -> None:
    input_bytes = frame(b"{bad json") + frame(
        json.dumps({"type": "unsupported", "request_id": "second"}).encode()
    )
    with tempfile.TemporaryDirectory(prefix="cdm-host-default-") as root:
        runtime = Path(root) / "runtime"
        runtime.mkdir(mode=0o700)
        default_env = os.environ.copy()
        default_env.update({"HOME": root, "XDG_RUNTIME_DIR": str(runtime),
                            "DOWNLOADMGR_ROOT": root})
        result = subprocess.run([host], input=input_bytes, env=default_env,
                                capture_output=True, timeout=5)
        assert result.returncode == 0, result.stderr.decode(errors="replace")
        messages = decode_frames(result.stdout)
        assert len(messages) == 2, messages
        assert messages[0]["type"] == "error" and messages[0]["error"] == "invalid JSON"
        assert messages[1]["type"] == "error"
        assert messages[1]["request_id"] == "second"
        assert (Path(root) / ".local" / "state" / "cdm" /
                "native-host.log").exists(), "native host did not create its log"

        check_frame_boundaries(host, default_env)
        check_batch_handoff(host, default_env, root)

    base = {"type": "download_offer", "request_id": "context-1",
            "url": "https://example.invalid/file", "filename": "file"}
    invalid_root = tempfile.TemporaryDirectory(prefix="cdm-host-invalid-")
    invalid_env = os.environ.copy()
    invalid_env.update({"HOME": invalid_root.name,
                        "XDG_RUNTIME_DIR": invalid_root.name})
    configuration = {"type": "set_site_exclusions", "sites": ["*.EXAMPLE.invalid."]}
    blocked = {**base, "url": "https://example.invalid/file", "automatic": True}
    frames = [configuration, blocked,
              {**blocked, "url": "https://sub.example.invalid/file"},
              {**blocked, "url": "https://EXAMPLE.invalid.:443/file"},
              {**blocked, "url": "https://exa%6dple.invalid/file"},
              {"type": "set_site_exclusions", "sites": [".*regex.invalid"]}, blocked,
              {"type": "set_site_exclusions", "sites": ["example.invalid"] * 65}]
    result = subprocess.run([host], input=b"".join(frame(json.dumps(value).encode())
        for value in frames), env=invalid_env, capture_output=True, timeout=5)
    replies = decode_frames(result.stdout)
    assert replies[0]["type"] == "site_exclusions_set", replies
    assert replies[1]["type"] == "offer_skipped", replies
    assert replies[2]["type"] == "offer_skipped", replies
    assert replies[3]["type"] == "offer_skipped", replies
    assert replies[4]["type"] == "offer_skipped", replies
    assert replies[5]["type"] == "error", replies
    assert replies[6]["type"] == "offer_skipped", "invalid configuration replaced valid policy"
    assert replies[7]["type"] == "error", replies
    probes = [
        {"type": "site_probe", "request_id": "probe-1",
         "url": "https://example.invalid/watch"},
        {"type": "site_probe", "request_id": "probe-2", "url": "file:///tmp/video"},
        {"type": "site_probe", "request_id": "bad\nrequest",
         "url": "https://example.invalid/watch"},
        {"type": "site_probe", "request_id": "probe-4",
         "url": "https://example.invalid/watch", "cookie": "secret"},
        {"type": "site_probe", "request_id": "probe-5",
         "url": "https://example.invalid/" + "x" * 2048},
        {"type": "site_probe", "request_id": "probe-6",
         "url": "https://example.invalid/watch\nsecret"},
        {"type": "site_probe", "request_id": "probe-7",
         "url": "https://example.invalid/watch", "explicit_consent": True},
        {"type": "site_probe", "request_id": "probe-8",
         "url": "https://127.0.0.1/watch", "explicit_consent": True},
        {"type": "site_probe", "request_id": "probe-9",
         "url": "https://example.invalid/watch", "explicit_consent": "yes"},
    ]
    result = subprocess.run([host], input=b"".join(frame(json.dumps(value).encode())
        for value in probes), env=invalid_env, capture_output=True, timeout=5)
    probe_replies = decode_frames(result.stdout)
    assert len(probe_replies) == len(probes), probe_replies
    assert all(reply["type"] == "error" for reply in probe_replies), probe_replies
    assert all("not supported" in reply["error"] for reply in probe_replies)
    assert b"secret" not in result.stdout + result.stderr
    for field, value in (("cookie", "x\r\nY"), ("cookie", "x" * 4097),
                         ("user_agent", "x" * 257), ("referer", "x" * 2049),
                         ("cookie", 3), ("cookie", "x\x00y"),
                         ("cookie", "\x01" * 4096)):
        result = subprocess.run([host], input=frame(json.dumps({**base, field: value}).encode()),
                                env=invalid_env, capture_output=True, timeout=5)
        replies = decode_frames(result.stdout)
        assert replies[0]["type"] == "error", (field, replies)
        assert "invalid" in replies[0]["error"], (field, replies)
    for kind in (None, 3, "unknown", "hls\x00video"):
        offer = {**base, "type": "media_offer"}
        if kind is not None:
            offer["kind"] = kind
        result = subprocess.run([host], input=frame(json.dumps(offer).encode()),
                                env=invalid_env, capture_output=True, timeout=5)
        assert "invalid" in decode_frames(result.stdout)[0]["error"]
    for fields in (
        {"site_format_id": "bad;id", "site_format_label": "360p",
         "site_format_has_audio": True},
        {"site_format_id": "18", "site_format_label": "360p"},
        {"site_format_id": "18", "site_format_label": "360p",
         "site_format_has_audio": True, "cookie": "secret"},
        {"site_format_id": "18", "site_format_label": "360p",
         "site_format_has_audio": True, "site_public_consent": "yes"},
    ):
        offer = {**base, "type": "media_offer", "kind": "video", **fields}
        result = subprocess.run([host], input=frame(json.dumps(offer).encode()),
                                env=invalid_env, capture_output=True, timeout=5)
        assert "invalid" in decode_frames(result.stdout)[0]["error"]
        assert b"secret" not in result.stdout + result.stderr
    for value in ("401", -1, 0, 1.5, 100001):
        offer = {**base, "type": "media_offer", "kind": "video",
                 "youtube_itag": value}
        result = subprocess.run([host], input=frame(json.dumps(offer).encode()),
                                env=invalid_env, capture_output=True, timeout=5)
        assert "invalid" in decode_frames(result.stdout)[0]["error"]
    malformed = json.dumps({**base, "cookie": "REPLACE"}).encode().replace(
        b"REPLACE", b"\xc0\x80")
    result = subprocess.run([host], input=frame(malformed), env=invalid_env,
                            capture_output=True, timeout=5)
    assert "invalid" in decode_frames(result.stdout)[0]["error"]
    invalid_root.cleanup()

    class Offer(ctypes.Structure):
        _fields_ = [("offer_id", ctypes.c_uint32), ("download_id", ctypes.c_uint32),
                    ("total_bytes", ctypes.c_uint64), ("state", ctypes.c_int),
                    ("request_id", ctypes.c_char * 128), ("url", ctypes.c_char * 2048),
                    ("filename", ctypes.c_char * 512), ("mime", ctypes.c_char * 128),
                    ("referrer", ctypes.c_char * 2048)]

    for media, version, with_context, youtube, playback in (
            (None, 8, True, False, False), ("hls", 10, True, False, False),
            ("dash", 10, False, False, False), ("video", 10, True, False, False),
            ("hls", 9, False, False, False), ("video", 15, False, True, False),
            ("video", 16, False, True, False),
            ("video", 16, False, True, True),
            ("video", 17, False, True, True),
            ("hls", 20, True, False, False)):
        with tempfile.TemporaryDirectory(prefix="cdm-host-context-") as root:
            runtime = Path(root) / "runtime"
            runtime.mkdir(mode=0o700)
            listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            listener.bind(str(runtime / "cdm.sock"))
            listener.listen(4)
            listener.settimeout(5)
            observed = []
            failures = []

            def exact(peer, length):
                data = b""
                while len(data) < length:
                    chunk = peer.recv(length - len(data))
                    assert chunk, "host disconnected during request"
                    data += chunk
                return data

            def serve():
                with listener:
                    # One connection probes daemon liveness, one negotiates HELLO.
                    with listener.accept()[0]:
                        pass
                    with listener.accept()[0] as peer:
                        peer.settimeout(5)
                        header = exact(peer, 8)
                        assert struct.unpack("=II", header) == (0, 41), header
                        peer.sendall(struct.pack("=H", version))
                        if (media and version < 10) or (youtube and version < 16) or \
                                (playback and version < 17):
                            assert peer.recv(1) == b"", "media sent to an old daemon"
                            return
                        header = exact(peer, 8)
                        size, kind = struct.unpack("=II", header)
                        assert size <= 32768, size
                        payload = exact(peer, size)
                        observed.append((kind, json.loads(payload)))
                        reply = Offer(offer_id=1, state=2, request_id=b"context-1",
                                      url=b"https://example.invalid/file")
                        peer.sendall(bytes(reply))

            def fake_daemon():
                try:
                    serve()
                except Exception as error:
                    failures.append(error)

            worker = threading.Thread(target=fake_daemon, daemon=True)
            worker.start()
            env = os.environ.copy()
            env.update({"HOME": root, "XDG_RUNTIME_DIR": str(runtime)})
            payload = {**base, "automatic": False}
            if with_context:
                payload.update(cookie="x" * 4096, user_agent="u" * 256, referer="r" * 2048)
            if media:
                payload.update(type="media_offer", kind=media)
            if youtube:
                payload.update(url="https://www.youtube.com/watch?v=fixture1234",
                               youtube_itag=401)
            if playback:
                payload.update(youtube_sabr_url="https://rr1.googlevideo.com/videoplayback?sabr=1",
                               youtube_request="A" * 18000, youtube_height=2160)
            if media == "hls" and version == 20:
                payload["selection"] = {"video": "v0.1000", "audio": "", "subtitle": ""}
            result = subprocess.run([host], input=frame(json.dumps(configuration).encode()) +
                                    frame(json.dumps(payload).encode()),
                                    env=env, capture_output=True, timeout=5)
            worker.join(timeout=2)
            assert not worker.is_alive(), "fake daemon did not finish"
            assert not failures, failures
            if media and version < 10:
                replies = decode_frames(result.stdout)
                assert not observed
                assert "support media" in replies[1]["error"], replies
                continue
            if youtube and version < 16:
                replies = decode_frames(result.stdout)
                assert not observed
                assert "Update cdm daemon" in replies[1]["error"], replies
                continue
            if playback and version < 17:
                replies = decode_frames(result.stdout)
                assert not observed
                assert "Update cdm daemon" in replies[1]["error"], replies
                continue
            assert observed, result.stderr.decode(errors="replace")
            expected_type = (80 if media == "hls" and version == 20 else
                             67 if playback else 66 if youtube else 56)
            assert observed[0][0] == expected_type, observed
            if youtube:
                assert observed[0][1]["youtube_itag"] == 401, observed
            if playback:
                assert observed[0][1]["youtube_height"] == 2160
                assert observed[0][1]["youtube_request"] == payload["youtube_request"]
            if media:
                assert observed[0][1]["kind"] == media, observed
            if media == "hls" and version == 20:
                assert observed[0][1]["selection"]["video"] == "v0.1000", observed
            assert all(observed[0][1].get(key, "") == payload.get(key, "")
                       for key in ("cookie", "user_agent", "referer")), observed
            replies = decode_frames(result.stdout)
            assert replies[0]["type"] == "site_exclusions_set", replies
            assert replies[1]["type"] == "offer_registered", replies
            assert ("x" * 4096).encode() not in result.stderr


if __name__ == "__main__":
    main(sys.argv[1])
