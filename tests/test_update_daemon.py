#!/usr/bin/env python3
"""Exercise daemon-owned update status, checks, events, and `off` policy."""

from __future__ import annotations

import http.server
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

from update_signing_fixture import sign_feed

MSG_HELLO = 41
MSG_RELOAD_CONFIG = 11
MSG_SUBSCRIBE_V2 = 34
MSG_UPDATE_STATUS_V1 = 72
MSG_UPDATE_CHECK_V1 = 73
MSG_UPDATE_AVAILABLE_V1 = 76


class Feed:
    def __init__(self) -> None:
        self.version = "99.0.0"
        self.requests = 0

    def manifest(self) -> bytes:
        return json.dumps(
            {
                "schema": 1,
                "channel": "stable",
                "version": self.version,
                "tag": f"v{self.version}",
                "released_at": "2026-12-03T12:00:00Z",
                "min_supported": "0.0.1",
                "rollout": 100,
                "notes_url": f"https://example.test/releases/v{self.version}",
                "assets": [
                    {
                        "os": "linux",
                        "arch": "x86_64",
                        "format": "deb",
                        "url": f"https://example.test/cdm-{self.version}.deb",
                        "size": 1024,
                        "sha256": "0" * 64,
                    }
                ],
            }
        ).encode()


def make_server(feed: Feed):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args) -> None:  # noqa: ANN002
            pass

        def do_GET(self) -> None:  # noqa: N802
            body = feed.manifest()
            if self.path.endswith(".sig"):
                body = sign_feed(body)
            else:
                feed.requests += 1
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("ETag", f'"{feed.version}"')
            self.end_headers()
            self.wfile.write(body)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def wait_for_socket(path: Path, daemon: subprocess.Popen) -> None:
    deadline = time.monotonic() + 10
    while not path.exists() and time.monotonic() < deadline:
        assert daemon.poll() is None, "daemon exited during startup"
        time.sleep(0.05)
    assert path.exists(), "daemon did not create the IPC socket"


def connect(socket_path: Path) -> socket.socket:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(20)
    sock.connect(str(socket_path))
    sock.sendall(struct.pack("=II", 0, MSG_HELLO))
    version = struct.unpack("=H", recv_exact(sock, 2))[0]
    assert version >= 19, version
    return sock


def recv_exact(sock: socket.socket, size: int) -> bytes:
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        assert chunk, "daemon closed the socket"
        data += chunk
    return data


def exchange(socket_path: Path, message: int, payload: bytes = b"") -> dict:
    sock = connect(socket_path)
    try:
        sock.sendall(struct.pack("=II", len(payload), message) + payload)
        length = struct.unpack("=I", recv_exact(sock, 4))[0]
        return json.loads(recv_exact(sock, length))
    finally:
        sock.close()


def read_event(sock: socket.socket) -> tuple[int, bytes]:
    length, message = struct.unpack("=II", recv_exact(sock, 8))
    return message, recv_exact(sock, length)


def run(cdm: str, env: dict[str, str], *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [cdm, *args], env=env, capture_output=True, text=True, timeout=30
    )


def wait_for_status(socket_path: Path, predicate, timeout: float = 10.0) -> dict:
    deadline = time.monotonic() + timeout
    status = {}
    while time.monotonic() < deadline:
        status = exchange(socket_path, MSG_UPDATE_STATUS_V1)
        if predicate(status):
            return status
        time.sleep(0.1)
    raise AssertionError(f"update status did not settle: {status}")


def write_config(path: Path, url: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "config_version = 3\n"
        "[update]\n"
        'mode = "notify"\n'
        'channel = "stable"\n'
        "check_interval_hours = 24\n"
        f'base_url = "{url}"\n'
        'pinned_version = ""\n'
    )


def main(cdm: str) -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-update-daemon-") as temporary:
        root = Path(temporary)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        env = dict(
            os.environ,
            HOME=temporary,
            XDG_RUNTIME_DIR=str(runtime),
            CDM_RUNTIME_DIR=str(runtime),
            DOWNLOADMGR_ROOT=temporary,
            CDM_DISABLE_KEYRING="1",
            CDM_FOREGROUND="1",
        )
        for name in (
            "XDG_CONFIG_HOME",
            "XDG_DATA_HOME",
            "XDG_CACHE_HOME",
            "XDG_STATE_HOME",
            "CDM_CONFIG_HOME",
            "CDM_DATA_HOME",
            "CDM_CACHE_HOME",
            "CDM_STATE_HOME",
        ):
            env.pop(name, None)
        # A source build skips background checks by design; mark this daemon as
        # portable so the periodic thread is exercised against the loopback
        # feed.
        marker = root / "install-source"
        marker.write_text("portable\n")
        env["CDM_INSTALL_SOURCE_FILE"] = str(marker)

        feed = Feed()
        server = make_server(feed)
        url = f"http://127.0.0.1:{server.server_address[1]}/update-stable.json"
        config_path = root / ".config/cdm/config.toml"
        write_config(config_path, url)

        daemon = subprocess.Popen(
            [cdm, "daemon"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        try:
            socket_path = runtime / "cdm.sock"
            wait_for_socket(socket_path, daemon)
            running = run(cdm, env, "daemon", "status")
            assert f"Daemon: running (pid {daemon.pid})" in running.stdout, running.stdout

            # The daemon checks immediately at startup and persists the result.
            status = wait_for_status(
                socket_path, lambda value: value["latest_version"] == "99.0.0"
            )
            assert status["available"] is True, status
            assert status["install_source"] == "portable", status
            assert status["notes_url"].endswith("v99.0.0"), status
            assert status["can_apply"] is False, status
            requests = feed.requests
            assert requests >= 1, requests
            time.sleep(1.0)
            assert feed.requests == requests, "interval should prevent extra checks"

            # A newly published version triggers one event to subscribers.
            subscriber = connect(socket_path)
            subscriber.sendall(struct.pack("=II", 0, MSG_SUBSCRIBE_V2))
            try:
                feed.version = "99.1.0"
                result = exchange(socket_path, MSG_UPDATE_CHECK_V1, b'{"force":true}')
                assert result["ok"] is True, result
                assert result["available"] is True, result
                assert result["latest_version"] == "99.1.0", result
                assert result["notify"] is True, result
                message, payload = read_event(subscriber)
                assert message == MSG_UPDATE_AVAILABLE_V1, message
                event = json.loads(payload)
                assert event["latest_version"] == "99.1.0", event
            finally:
                subscriber.close()

            # A repeat check does not notify again.
            repeated = exchange(socket_path, MSG_UPDATE_CHECK_V1, b'{"force":true}')
            assert repeated["available"] is True, repeated
            assert repeated["notify"] is False, repeated

            # The CLI routes through the daemon when protocol v19 is present.
            cli_status = run(cdm, env, "update", "status")
            assert cli_status.returncode == 0, cli_status.stderr
            assert "latest known: 99.1.0" in cli_status.stdout, cli_status.stdout
            cli_check = run(cdm, env, "update", "check", "--force")
            assert cli_check.returncode == 0, cli_check.stderr
            assert "A newer release 99.1.0 is available" in cli_check.stdout, (
                cli_check.stdout
            )

            # `off` suppresses the network entirely, even with --force.
            off = subprocess.run(
                [cdm, "config", "set", "update.mode", "off"],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            assert off.returncode == 0, off.stderr
            before = feed.requests
            disabled = exchange(socket_path, MSG_UPDATE_CHECK_V1, b'{"force":true}')
            assert disabled["ok"] is True, disabled
            assert disabled["decision"] == "disabled", disabled
            assert disabled["available"] is False, disabled
            assert feed.requests == before, "off must not request the feed"
            status = exchange(socket_path, MSG_UPDATE_STATUS_V1)
            assert status["decision"] == "disabled", status
            assert status["mode"] == "off", status
        finally:
            daemon.terminate()
            try:
                daemon.wait(timeout=15)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_update_daemon.py CDM_BINARY")
    main(sys.argv[1])
