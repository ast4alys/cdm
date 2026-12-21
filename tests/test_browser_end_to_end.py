#!/usr/bin/env python3
"""Exercise native host -> daemon offer -> confirm -> completed transfer."""

import http.server
import json
import os
from pathlib import Path
import pty
import select
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time


CONTENT = b"cdm-browser-integration\n" * 4096
CONTEXT = {"cookie": "sid=browser-context-fixture",
           "user_agent": "cdm-browser-context-fixture-UA",
           "referer": "https://example.invalid/browser-context-fixture",
           "authorization": "Bearer browser-context-fixture",
           "origin": "https://example.invalid",
           "accept": "application/octet-stream"}
OBSERVED = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def check_context(self):
        if not self.path.startswith("/protected.bin"):
            return True
        fields = {"cookie": self.headers.get("Cookie"),
                  "user_agent": self.headers.get("User-Agent"),
                  "referer": self.headers.get("Referer"),
                  "authorization": self.headers.get("Authorization"),
                  "origin": self.headers.get("Origin"),
                  "accept": self.headers.get("Accept")}
        OBSERVED.append((self.command, fields))
        if fields != CONTEXT:
            self.send_response(403)
            self.end_headers()
            return False
        return True

    def do_HEAD(self):
        if not self.check_context():
            return
        self.send_response(200)
        if self.path != "/browser-size.bin":
            self.send_header("Content-Length", str(len(CONTENT)))
            self.send_header("Accept-Ranges", "bytes")
        if self.path.startswith("/file-name.png?"):
            self.send_header("Content-Disposition", 'attachment; filename="file-name.png"')
        self.end_headers()

    def do_GET(self):
        if not self.check_context():
            return
        if self.path == "/browser-size.bin":
            self.send_response(200)
            self.end_headers()
            for offset in range(0, len(CONTENT), 4096):
                self.wfile.write(CONTENT[offset : offset + 4096])
                time.sleep(0.05)
            return
        if self.path.startswith("/cancel.bin"):
            time.sleep(2)
        start, end = 0, len(CONTENT) - 1
        requested = self.headers.get("Range")
        if requested and requested.startswith("bytes="):
            bounds = requested[6:].split("-", 1)
            start = int(bounds[0])
            if bounds[1]:
                end = min(int(bounds[1]), end)
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(CONTENT)}")
        else:
            self.send_response(200)
        payload = CONTENT[start : end + 1]
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Accept-Ranges", "bytes")
        if self.path.startswith("/file-name.png?"):
            self.send_header("Content-Disposition", 'attachment; filename="file-name.png"')
        self.end_headers()
        self.wfile.write(payload)


def read_exact(fd: int, length: int, deadline: float) -> bytes:
    result = b""
    while len(result) < length:
        remaining = deadline - time.monotonic()
        assert remaining > 0, "timed out reading native host"
        ready, _, _ = select.select([fd], [], [], remaining)
        assert ready, "timed out reading native host"
        chunk = os.read(fd, length - len(result))
        assert chunk, "native host closed unexpectedly"
        result += chunk
    return result


def native_reply(host: subprocess.Popen, deadline: float) -> dict:
    fd = host.stdout.fileno()
    length = struct.unpack("=I", read_exact(fd, 4, deadline))[0]
    assert 0 < length <= 1024 * 1024
    return json.loads(read_exact(fd, length, deadline))


def expect_missing_popup(host: subprocess.Popen, request_id: str) -> None:
    reply = native_reply(host, time.monotonic() + 5)
    assert reply["type"] == "error", reply
    assert reply["request_id"] == request_id, reply
    assert reply["error"] == "cannot locate a compatible cdm-gui", reply


def check_popup_eta(socket_path, download_id):
    with socket.socket(socket.AF_UNIX) as client:
        client.connect(str(socket_path))
        deadline = time.monotonic() + 10
        client.sendall(struct.pack("=III", 4, 16, download_id))
        read_exact(client.fileno(), 1336, deadline)  # IpcBrowserProgress
        client.sendall(struct.pack("=II", 0, 34))  # MSG_SUBSCRIBE_V2
        while True:
            size, kind = struct.unpack("=II", read_exact(client.fileno(), 8, deadline))
            payload = read_exact(client.fileno(), size, deadline)
            if kind != 33:
                continue
            identifier, received, total, speed, eta = struct.unpack_from("=I4xQQQQ", payload)
            assert identifier == download_id
            status = payload[44:68].split(b"\0", 1)[0]
            assert status not in (b"Done", b"Error"), "no ETA before transfer finished"
            if 0 < received < len(CONTENT) and speed > 0 and 0 < eta < 60:
                assert total == 0, "browser size is a hint, not a verified length"
                return


def check_browser_filenames(host, socket_path, root, base_url):
    for name in ["file-name.png", "file-name(1).png"]:
        (root / name).write_bytes(b"existing file")

    cases = [
        (82, "browser-suggestion.png", "file-name(2).png"),
        (82, "file-name.png", "file-name(3).png"),
        (43, "my-filename.png", "my-filename.png"),
    ]
    for index, (message, requested, saved) in enumerate(cases):
        request_id = f"filename-{index}"
        offer = json.dumps({
            "type": "download_offer", "request_id": request_id,
            "url": f"{base_url}/file-name.png?id={index}", "filename": "browser-suggestion.png",
        }).encode()
        host.stdin.write(struct.pack("=I", len(offer)) + offer)
        host.stdin.flush()
        registered = native_reply(host, time.monotonic() + 5)
        assert registered["type"] == "offer_registered", registered
        expect_missing_popup(host, request_id)
        offer_id = registered["offer_id"]

        with socket.socket(socket.AF_UNIX) as client:
            client.connect(str(socket_path))
            client.sendall(struct.pack("=III", 4, 79, offer_id))
            deadline = time.monotonic() + 5
            length = struct.unpack("=I", read_exact(client.fileno(), 4, deadline))[0]
            metadata = json.loads(read_exact(client.fileno(), length, deadline))
            assert metadata["filename"] == "file-name.png", metadata
            destination = str(root / requested).encode()
            payload = struct.pack("=II", offer_id, len(destination)) + destination
            client.sendall(struct.pack("=II", len(payload), message) + payload)
            result, download_id = struct.unpack("=II", read_exact(client.fileno(), 8, deadline))
            assert result == 0 and download_id > 0, (result, download_id)

        deadline = time.monotonic() + 10
        while True:
            event = native_reply(host, deadline)
            if event.get("request_id") == request_id and event.get("state") in ("complete", "error"):
                assert event["state"] == "complete", event
                break
        assert (root / saved).read_bytes() == CONTENT, saved

    assert (root / "file-name.png").read_bytes() == b"existing file"
    assert (root / "file-name(1).png").read_bytes() == b"existing file"
    assert not (root / "browser-suggestion.png").exists()


def main(cdm: str, native_host: str) -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-browser-flow-") as root:
        root_path = Path(root)
        runtime = root_path / "runtime"
        runtime.mkdir(mode=0o700)
        environment = os.environ.copy()
        environment.update({
            "HOME": root,
            "XDG_RUNTIME_DIR": str(runtime),
            "DOWNLOADMGR_ROOT": root,
            "CDM_GUI_BINARY": str(root_path / "missing-cdm-gui"),
        })
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server_thread = threading.Thread(target=server.serve_forever, daemon=True)
        server_thread.start()
        master, slave = pty.openpty()
        daemon = subprocess.Popen([cdm, "daemon"], stdin=slave,
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL,
                                  env=environment)
        os.close(slave)
        host = None
        try:
            socket_path = runtime / "cdm.sock"
            deadline = time.monotonic() + 10
            while not socket_path.exists() and time.monotonic() < deadline:
                assert daemon.poll() is None, "daemon exited during startup"
                time.sleep(0.05)
            assert socket_path.exists(), "daemon did not create IPC socket"

            host = subprocess.Popen([native_host], stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, env=environment)
            hello = json.dumps({"type": "hello", "protocol": 1,
                                "browser": "chromium", "request_id": "flow-hello"}).encode()
            host.stdin.write(struct.pack("=I", len(hello)) + hello)
            host.stdin.flush()
            reply = native_reply(host, time.monotonic() + 10)
            assert reply["type"] == "hello", reply
            assert "offer_events" in reply["capabilities"], reply
            assert "media_selection" in reply["capabilities"], reply
            url = f"http://127.0.0.1:{server.server_port}/browser-size.bin"
            invalid = json.dumps({
                "type": "media_offer", "kind": "video", "request_id": "invalid-descriptor",
                "url": f"http://127.0.0.1:{server.server_port}/fixture.bin",
                "media_descriptor": {
                    "version": 1, "video_tracks": [], "audio_tracks": [], "subtitle_tracks": [],
                    "request_headers": {
                        "scope_origin": "https://example.invalid",
                        "authorization": "Bearer descriptor-fixture",
                    },
                },
            }).encode()
            host.stdin.write(struct.pack("=I", len(invalid)) + invalid)
            host.stdin.flush()
            reply = native_reply(host, time.monotonic() + 10)
            assert reply["type"] == "error", reply
            assert reply["request_id"] == "invalid-descriptor", reply

            offer = json.dumps({
                "type": "download_offer", "request_id": "flow-test-1",
                "url": url, "filename": "sample.bin", "browser": "chromium",
                "total_bytes": len(CONTENT),
            }).encode()
            host.stdin.write(struct.pack("=I", len(offer)) + offer)
            host.stdin.flush()
            reply = native_reply(host, time.monotonic() + 10)
            assert reply["type"] == "offer_registered", reply
            offer_id = reply["offer_id"]
            expect_missing_popup(host, "flow-test-1")

            destination = root_path / "sample.bin"
            raw_path = str(destination).encode()
            payload = struct.pack("=II", offer_id, len(raw_path)) + raw_path
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(5)
                client.connect(str(socket_path))
                client.sendall(struct.pack("=II", len(payload), 14) + payload)
                download_id = struct.unpack("=I", client.recv(4))[0]
                assert download_id > 0

            check_popup_eta(socket_path, download_id)
            states = []
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                event = native_reply(host, deadline)
                if event["type"] == "offer_state":
                    states.append(event["state"])
                    if event["state"] == "complete":
                        assert "speed_bps" in event, event
                        assert "eta_seconds" in event, event
                    if event["state"] in ("complete", "error"):
                        break
            assert "complete" in states, states
            assert destination.read_bytes() == CONTENT

            cancel_offer = json.dumps({
                "type": "download_offer", "request_id": "cancel-flow",
                "url": f"http://127.0.0.1:{server.server_port}/cancel.bin",
                "filename": "cancel.bin", "browser": "chromium",
            }).encode()
            host.stdin.write(struct.pack("=I", len(cancel_offer)) + cancel_offer)
            host.stdin.flush()
            reply = native_reply(host, time.monotonic() + 10)
            assert reply["type"] == "offer_registered", reply
            expect_missing_popup(host, "cancel-flow")
            cancel_path = str(root_path / "cancel.bin").encode()
            payload = struct.pack("=II", reply["offer_id"], len(cancel_path)) + cancel_path
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(5)
                client.connect(str(socket_path))
                client.sendall(struct.pack("=II", len(payload), 14) + payload)
                cancel_id = struct.unpack("=I", client.recv(4))[0]
                assert cancel_id > 0
                client.sendall(struct.pack("=III", 4, 4, cancel_id))
                assert client.recv(1) == b"\0"
            deadline = time.monotonic() + 20
            while True:
                event = native_reply(host, deadline)
                if event.get("request_id") == "cancel-flow" and event.get("state") in (
                    "canceled", "error", "complete"
                ):
                    assert event["state"] == "canceled", event
                    break

            contextual = json.dumps({
                "type": "media_offer", "kind": "video", "request_id": "context-flow",
                "url": f"http://127.0.0.1:{server.server_port}/protected.bin",
                "filename": "protected.bin", "referrer": CONTEXT["referer"],
                "media_descriptor": {
                    "version": 1, "title": "Fixture", "author": "Test author",
                    "video_tracks": [{"id": "", "transport": "http"}],
                    "audio_tracks": [], "subtitle_tracks": [],
                    "request_headers": {
                        "scope_origin": f"http://127.0.0.1:{server.server_port}", **CONTEXT,
                    },
                },
            }).encode()
            host.stdin.write(struct.pack("=I", len(contextual)) + contextual)
            host.stdin.flush()
            reply = native_reply(host, time.monotonic() + 10)
            assert reply["type"] == "offer_registered", reply
            offer_id = reply["offer_id"]
            expect_missing_popup(host, "context-flow")
            protected = root_path / "protected.bin"
            raw_path = str(protected).encode()
            payload = struct.pack("=II", offer_id, len(raw_path)) + raw_path
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(5)
                client.connect(str(socket_path))
                client.sendall(struct.pack("=II", len(payload), 14) + payload)
                download_id = struct.unpack("=I", client.recv(4))[0]
                assert download_id > 0
            deadline = time.monotonic() + 20
            while True:
                event = native_reply(host, deadline)
                if event.get("state") in ("complete", "error"):
                    assert event["state"] == "complete", event
                    break
            assert protected.read_bytes() == CONTENT
            assert all(method == "GET" for method, _ in OBSERVED), OBSERVED
            assert any(method == "GET" for method, _ in OBSERVED), OBSERVED
            assert all(fields == CONTEXT for _, fields in OBSERVED)
            data_dir = root_path / ".local/share/cdm"
            with sqlite3.connect(data_dir / "downloads.db") as reader:
                row = reader.execute(
                    "SELECT cookie,referrer,extra_headers,requires_browser_context "
                    "FROM downloads WHERE id=?", (download_id,)).fetchone()
                assert row == ("", "", "", 1), row
            for artifact in data_dir.iterdir():
                if artifact.is_file():
                    data = artifact.read_bytes()
                    assert all(value.encode() not in data for value in CONTEXT.values()), artifact
            check_browser_filenames(host, socket_path, root_path,
                                    f"http://127.0.0.1:{server.server_port}")
        finally:
            if host:
                host.stdin.close()
                try:
                    host.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    host.kill()
                    host.wait(timeout=3)
            daemon.send_signal(signal.SIGTERM)
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=3)
            os.close(master)
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
