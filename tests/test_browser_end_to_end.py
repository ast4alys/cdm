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
PDF_PATH = "/pluginfile.php/notes.pdf"
PDF_COOKIE = "sid=pdf-session-fixture"
PDF_HEADERS = {"Cookie": PDF_COOKIE, "Referer": "https://example.invalid/course-fixture",
               "User-Agent": "pdf-fixture-user-agent", "Authorization": "Bearer pdf-fixture",
               "Origin": "https://example.invalid"}
PDF_REQUESTS = []
CONTEXT = {"cookie": "sid=browser-context-fixture",
           "user_agent": "cdm-browser-context-fixture-UA",
           "referer": "https://example.invalid/browser-context-fixture",
           "authorization": "Bearer browser-context-fixture",
           "origin": "https://example.invalid",
           "accept": "application/octet-stream"}
OBSERVED = []
FILENAME_METHODS = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def filename_redirect(self):
        if self.path != "/filename-redirect":
            return False
        FILENAME_METHODS.append((self.command, self.headers.get("Range")))
        assert self.headers.get("Cookie") == PDF_COOKIE
        self.send_response(302)
        self.send_header("Location", self.server.public_pdf_url.replace("/public.pdf", "/file-name.png?id=0"))
        self.send_header("Content-Length", "0")
        self.end_headers()
        return True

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
        if self.filename_redirect() or not self.check_context():
            return
        if self.path == "/file-name.png?id=0":
            assert not self.headers.get("Cookie")
        self.send_response(200)
        if self.path != "/browser-size.bin":
            self.send_header("Content-Length", str(len(CONTENT)))
            self.send_header("Accept-Ranges", "bytes")
        if self.path.startswith("/file-name.png?") and not self.path.endswith("id=0"):
            self.send_header("Content-Disposition", 'attachment; filename="fallback.png"; filename*=UTF-8\'\'file-name.png')
        self.end_headers()

    def do_GET(self):
        if self.filename_redirect():
            return
        if self.path == "/file-name.png?id=0":
            assert not self.headers.get("Cookie")
        if self.path in (PDF_PATH, "/pdf-local-redirect", "/pdf-remote-redirect", "/public.pdf"):
            captured = {name: self.headers.get(name) for name in PDF_HEADERS}
            authenticated = captured == PDF_HEADERS
            PDF_REQUESTS.append((self.path, captured, self.headers.get("Range")))
            if self.path == "/pdf-local-redirect" or self.path == "/pdf-remote-redirect":
                self.send_response(302 if authenticated else 407)
                if authenticated:
                    self.send_header("Location", PDF_PATH if self.path == "/pdf-local-redirect"
                                     else self.server.public_pdf_url)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if self.path == "/public.pdf":
                authenticated = all(captured[name] is None for name in
                                    ("Cookie", "Referer", "Authorization", "Origin"))
            self.send_response(200 if authenticated else 407)
            self.send_header("Content-Type", "application/pdf")
            self.send_header("Content-Length", str(len(CONTENT) if authenticated else 0))
            self.end_headers()
            if authenticated:
                self.wfile.write(CONTENT)
            return
        old_address = self.path == "/refresh-test.bin?expired"
        if old_address and self.server.refresh_expired.is_set():
            self.send_error(403)
            return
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
        if old_address or self.path == "/protected.bin?fresh":
            self.send_header("ETag", '"refresh-test"')
        if self.path.startswith("/file-name.png?"):
            self.send_header("Content-Disposition",
                             'attachment; filename="fallback.png"; filename*=Utf-8\'\'file-name.png')
        self.end_headers()
        if old_address:
            self.wfile.write(payload[:16384])
            self.server.refresh_expired.wait(10)
            return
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


def check_pdf_session(host, socket_path, root, base_url):
    for request_id, path, authenticated in (
        ("pdf-url-only", PDF_PATH, False),
        ("pdf-session", PDF_PATH, True),
        ("pdf-local", "/pdf-local-redirect", True),
        ("pdf-remote", "/pdf-remote-redirect", True),
    ):
        destination = root / f"{request_id}.pdf"
        offer = {
            "type": "download_offer", "request_id": request_id, "browser": "chromium",
            "url": base_url + path, "filename": destination.name,
            "mime": "application/pdf", "total_bytes": len(CONTENT),
        }
        if authenticated:
            offer.update(cookie=PDF_COOKIE, referer=PDF_HEADERS["Referer"],
                         user_agent=PDF_HEADERS["User-Agent"],
                         authorization=PDF_HEADERS["Authorization"], origin=PDF_HEADERS["Origin"])
        encoded = json.dumps(offer).encode()
        host.stdin.write(struct.pack("=I", len(encoded)) + encoded)
        host.stdin.flush()
        reply = native_reply(host, time.monotonic() + 5)
        assert reply["type"] == "offer_registered", reply
        expect_missing_popup(host, request_id)
        path = os.fsencode(destination)
        payload = struct.pack("=II", reply["offer_id"], len(path)) + path
        with socket.socket(socket.AF_UNIX) as client:
            client.connect(str(socket_path))
            client.sendall(struct.pack("=II", len(payload), 14) + payload)
            assert struct.unpack("=I", read_exact(client.fileno(), 4, time.monotonic() + 5))[0] > 0
        deadline = time.monotonic() + 10
        while True:
            event = native_reply(host, deadline)
            if event.get("request_id") == request_id and event.get("state") in ("complete", "error"):
                assert event["state"] == ("complete" if authenticated else "error"), event
                break
        if authenticated:
            assert destination.read_bytes() == CONTENT
    assert [path for path, _, _ in PDF_REQUESTS] == [
        PDF_PATH, PDF_PATH, "/pdf-local-redirect", PDF_PATH, "/pdf-remote-redirect", "/public.pdf"
    ], PDF_REQUESTS
    assert all(headers == PDF_HEADERS and requested == "bytes=0-"
               for _, headers, requested in PDF_REQUESTS[1:-1]), PDF_REQUESTS
    assert PDF_REQUESTS[0][1]["Cookie"] is None
    public_headers = PDF_REQUESTS[-1][1]
    assert all(public_headers[name] is None for name in ("Cookie", "Referer", "Authorization", "Origin"))
    assert public_headers["User-Agent"] != PDF_HEADERS["User-Agent"]
    logs = list(root.rglob("daemon.log"))
    assert logs, "daemon log was not generated"
    for log in logs:
        data = log.read_bytes()
        assert all(value.encode() not in data for value in PDF_HEADERS.values()), log


def check_address_recovery(cdm, host, env, socket_path, root, server):
    base_url = f"http://127.0.0.1:{server.server_port}"
    old = base_url + "/refresh-test.bin?expired"
    server.refresh_expired = threading.Event()
    result = subprocess.run([cdm, "cli", "add", old, str(root), "--referrer",
                             base_url + "/source"], env=env, capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    database = root / ".local/share/cdm/downloads.db"
    with sqlite3.connect(database) as reader:
        job, destination = reader.execute("SELECT id,dest_path FROM downloads WHERE url=?", (old,)).fetchone()
        def wait_for_row(query, expected):
            deadline = time.monotonic() + 8
            while True:
                row = reader.execute(query, (job,)).fetchone()
                if row and expected(row[0]):
                    return row[0]
                assert time.monotonic() < deadline, (query, row)
                time.sleep(0.05)

        status_query = "SELECT status FROM downloads WHERE id=?"
        bytes_query = "SELECT SUM(bytes_done) FROM chunks WHERE download_id=?"
        saved = wait_for_row(bytes_query, lambda value: value is not None and value > 0)
        subprocess.run([cdm, "cli", "pause", str(job)], env=env, check=True, capture_output=True)
        wait_for_row(status_query, lambda value: value == "PAUSED")
        server.refresh_expired.set()
        with socket.socket(socket.AF_UNIX) as subscription:
            subscription.connect(str(socket_path))
            subscription.sendall(struct.pack("=IIII", 0, 34, 0, 41))
            deadline = time.monotonic() + 5
            read_exact(subscription.fileno(), 2, deadline)
            subprocess.run([cdm, "cli", "resume", str(job)], env=env, check=True, capture_output=True)
            while True:
                size, kind = struct.unpack("=II", read_exact(subscription.fileno(), 8, deadline))
                payload = read_exact(subscription.fileno(), size, deadline)
                if kind != 33:
                    continue
                event_id, received, total, _, _, progress, status = struct.unpack_from(
                    "=I4xQQQQf24s", payload
                )
                if event_id == job and status.rstrip(b"\0") == b"Address expired":
                    assert received >= saved > 0 and total == len(CONTENT)
                    assert abs(progress - received / total) < 1e-6
                    break

        def wait_command(action):
            body = json.dumps({"id": job, "action": action}).encode()
            with socket.socket(socket.AF_UNIX) as client:
                client.connect(str(socket_path))
                client.sendall(struct.pack("=II", len(body), 84) + body)
                deadline = time.monotonic() + 5
                size, = struct.unpack("=I", read_exact(client.fileno(), 4, deadline))
                return json.loads(read_exact(client.fileno(), size, deadline))
        deadline = time.monotonic() + 5
        while True:
            wait = wait_command("start")
            if "token" in wait: break
            assert time.monotonic() < deadline, wait
            time.sleep(0.05)
        assert wait["source"] == base_url + "/source"
        stale_token = wait["token"]
        assert wait_command("cancel")["state"] == "canceled"
        assert wait_command("status")["state"] == "expired"
        wait = wait_command("start")
        request = wait["token"] + "capture"
        url = base_url + "/protected.bin?fresh"
        count = reader.execute("SELECT COUNT(*) FROM downloads").fetchone()[0]

        def send_capture(request_id, browser):
            offer = json.dumps({"type": "download_offer", "request_id": request_id, "url": url,
                                "browser": browser, "filename": "replacement.bin", **CONTEXT}).encode()
            host.stdin.write(struct.pack("=I", len(offer)) + offer)
            host.stdin.flush()

        # A buffered capture from a canceled tab must never open a new offer.
        for browser in ("chromium", "firefox"):
            stale = stale_token + browser
            send_capture(stale, browser)
            deadline = time.monotonic() + 5
            while True:
                event = native_reply(host, deadline)
                if event.get("request_id") == stale:
                    assert event["type"] == "error", event
                    break
            assert wait_command("status")["state"] == "waiting"
        send_capture(request, "chromium")
        deadline = time.monotonic() + 10
        while True:
            event = native_reply(host, deadline)
            if event.get("request_id") != request: continue
            assert event["type"] != "error", event
            if event.get("state") == "complete":
                assert event["download_id"] == job
                break
        assert wait_command("status")["state"] == "resumed"
        assert reader.execute("SELECT id,cookie,referrer,extra_headers FROM downloads WHERE url=?",
                              (url,)).fetchall() == [(job, "", "", "")]
        assert Path(destination).read_bytes() == CONTENT
        assert reader.execute("SELECT COUNT(*) FROM downloads").fetchone()[0] == count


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
        (82, "observed.png", "file-name(4).png"),
    ]
    for index, (message, requested, saved) in enumerate(cases):
        request_id = f"filename-{index}"
        offer = json.dumps({
            "type": "download_offer", "request_id": request_id,
            "url": base_url + ("/filename-redirect" if index == 0 else f"/file-name.png?id={index}"),
            "filename": "download" if index == 3 else "browser-suggestion.png",
            **({"cookie": PDF_COOKIE} if index == 0 else {}),
            **({"suggested_filename": "observed.png"} if index == 3 else {}),
        }).encode()
        host.stdin.write(struct.pack("=I", len(offer)) + offer)
        host.stdin.flush()
        registered = native_reply(host, time.monotonic() + 5)
        assert registered["type"] == "offer_registered", registered
        expect_missing_popup(host, request_id)
        offer_id = registered["offer_id"]

        with socket.socket(socket.AF_UNIX) as client:
            client.connect(str(socket_path))
            client.sendall(struct.pack("=III", 4, 13, offer_id))
            preview = read_exact(client.fileno(), 4888, time.monotonic() + 5)
            name = preview[2196:2708].split(b"\0", 1)[0]
            assert name == (b"observed.png" if index == 3 else b"browser-suggestion.png")
            client.sendall(struct.pack("=III", 4, 79, offer_id))
            deadline = time.monotonic() + 5
            length = struct.unpack("=I", read_exact(client.fileno(), 4, deadline))[0]
            metadata = json.loads(read_exact(client.fileno(), length, deadline))
            assert metadata["status"] == "automatic", metadata
            if index == 0:
                assert not FILENAME_METHODS, FILENAME_METHODS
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
        if index == 0:
            assert FILENAME_METHODS == [("GET", "bytes=0-")], FILENAME_METHODS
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
        environment.pop("CDM_LOG_FILE", None)
        environment.update({
            "HOME": root,
            "XDG_RUNTIME_DIR": str(runtime),
            "XDG_DATA_HOME": str(root_path / ".local/share"),
            "XDG_STATE_HOME": str(root_path / ".local/state"),
            "DOWNLOADMGR_ROOT": root,
            "CDM_LOG_LEVEL": "debug",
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
            with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as public:
                server.public_pdf_url = f"http://127.0.0.1:{public.server_port}/public.pdf"
                worker = threading.Thread(target=public.serve_forever, daemon=True)
                worker.start()
                try:
                    check_browser_filenames(host, socket_path, root_path,
                                            f"http://127.0.0.1:{server.server_port}")
                    check_pdf_session(host, socket_path, root_path,
                                      f"http://127.0.0.1:{server.server_port}")
                    check_address_recovery(cdm, host, environment, socket_path, root_path, server)
                finally:
                    public.shutdown()
                    worker.join()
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
