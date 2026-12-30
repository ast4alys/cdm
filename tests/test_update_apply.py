#!/usr/bin/env python3
"""Exercise verified download, apply, and rollback against a loopback feed."""

from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

from update_signing_fixture import sign_feed, sign
from test_update_daemon import connect, exchange, read_event, wait_for_socket, wait_for_status


class Feed:
    def __init__(self) -> None:
        self.version = "99.0.0"
        self.asset = self.make_asset("99.0.0")
        self.tampered = False
        self.asset_requests = 0
        self.bad_signature = False
        self.image = False

    @staticmethod
    def make_asset(version: str) -> bytes:
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
            for name, data, mode in (
                (f"cdm-{version}/bin/cdm", b"#!/bin/sh\necho new\n", 0o755),
                (f"cdm-{version}/bin/cdm-gui", b"gui\n", 0o755),
                (f"cdm-{version}/share/cdm/readme", b"notes\n", 0o644),
            ):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                info.mode = mode
                archive.addfile(info, io.BytesIO(data))
        return buffer.getvalue()

    def manifest(self, port: int) -> bytes:
        extension = "AppImage" if self.image else "tar.gz"
        digest = hashlib.sha256(self.asset).hexdigest()
        return json.dumps(
            {
                "schema": 1,
                "channel": "stable",
                "version": self.version,
                "tag": f"v{self.version}",
                "released_at": "2026-12-03T12:00:00Z",
                "min_supported": "0.0.1",
                "rollout": 100,
                "notes_url": "https://example.test/releases/latest",
                "assets": [
                    {
                        "os": "linux",
                        "arch": "x86_64",
                        "format": "appimage" if self.image else "tarball",
                        "url": f"http://127.0.0.1:{port}/"
                        f"cdm-{self.version}-linux-x86_64.{extension}",
                        "size": len(self.asset),
                        "sha256": digest,
                        "signature": sign(self.asset).decode(),
                    }
                ],
            }
        ).encode()


def make_server(feed: Feed):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args) -> None:  # noqa: ANN002
            pass

        def do_GET(self) -> None:  # noqa: N802
            if self.path in ("/update-stable.json", "/update-stable.json.sig"):
                body = feed.manifest(self.server.server_address[1])
                if self.path.endswith(".sig"):
                    body = sign_feed(body)
                    if feed.bad_signature:
                        body = b"!" + body[1:]
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("ETag", f'"{feed.version}"')
                self.end_headers()
                self.wfile.write(body)
                return
            if self.path.endswith((".tar.gz", ".AppImage")):
                feed.asset_requests += 1
                body = feed.asset
                if feed.tampered:
                    body = body[:-1] + bytes([body[-1] ^ 0xFF])
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_error(404)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def run(cdm: str, env: dict[str, str], *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [cdm, *args], env=env, capture_output=True, text=True, timeout=60
    )


def write_config(path: Path, port: int, mode: str = "notify") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "config_version = 3\n"
        "[update]\n"
        f'mode = "{mode}"\n'
        'channel = "stable"\n'
        "check_interval_hours = 24\n"
        f'base_url = "http://127.0.0.1:{port}/update-stable.json"\n'
        'pinned_version = ""\n'
    )


def make_install(prefix: Path) -> None:
    binary = prefix / "versions/0.3.1/bin/cdm"
    binary.parent.mkdir(parents=True)
    binary.write_text("old binary\n")
    binary.chmod(0o755)
    (prefix / "current").symlink_to("versions/0.3.1")


def current_version(prefix: Path) -> str:
    target = os.readlink(prefix / "current")
    return Path(target).name


def check_periodic_modes(cdm, env, root, prefix, config, port, feed) -> None:
    socket_path = Path(env["XDG_RUNTIME_DIR"]) / "cdm.sock"
    for mode in ("notify", "download", "auto"):
        state_home = root / f"periodic-{mode}"
        write_config(config, port, mode)
        before = feed.asset_requests
        daemon = subprocess.Popen(
            [cdm, "daemon"],
            env=dict(env, XDG_STATE_HOME=str(state_home), CDM_FOREGROUND="1"),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            wait_for_socket(socket_path, daemon)
            stage = mode != "notify"
            status = wait_for_status(
                socket_path,
                lambda value: value["available"] and (not stage or value["phase"] == "downloaded"),
            )
            assert status["mode"] == mode, status
            assert status["can_apply"], status
            assert status["phase"] == ("downloaded" if stage else ""), status
            assert daemon.poll() is None
        finally:
            daemon.terminate()
            daemon.wait(timeout=15)
        assert feed.asset_requests == before + int(stage), mode
        staged = state_home / "cdm" / "updates" / feed.version / "cdm.tar.gz"
        if stage:
            assert staged.read_bytes() == feed.asset
        else:
            assert not staged.exists()
        assert current_version(prefix) == "0.3.1", mode


def main(cdm: str) -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-update-apply-") as temporary:
        root = Path(temporary)
        state_home = root / "state"
        prefix = root / "prefix"
        make_install(prefix)

        marker = root / "install-source"
        marker.write_text("portable\n")

        runtime_home = root / "runtime"
        runtime_home.mkdir()
        env = dict(
            os.environ,
            HOME=temporary,
            XDG_RUNTIME_DIR=str(runtime_home),
            XDG_STATE_HOME=str(state_home),
            DOWNLOADMGR_ROOT=temporary,
            CDM_INSTALL_SOURCE_FILE=str(marker),
            CDM_UPDATE_INSTALL_ROOT=str(prefix),
        )
        for key in ("XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
                    "CDM_UPDATE_FAILPOINT"):
            env.pop(key, None)

        feed = Feed()
        server = make_server(feed)
        port = server.server_address[1]
        config = root / ".config/cdm/config.toml"
        try:
            check_periodic_modes(cdm, env, root, prefix, config, port, feed)
            feed.asset_requests = 0
            write_config(config, port)
            checked = run(cdm, env, "update", "check", "--force")
            assert checked.returncode == 0, checked
            assert feed.version in checked.stdout, checked.stdout

            downloaded = run(cdm, env, "update", "download")
            assert downloaded.returncode == 0, downloaded
            assert "verified" in downloaded.stdout.lower(), downloaded.stdout
            assert feed.asset_requests == 1, feed.asset_requests
            update_dir = state_home / "cdm" / "updates" / feed.version
            assets = list(update_dir.iterdir())
            assert len(assets) == 1, assets
            assert stat.S_IMODE(assets[0].stat().st_mode) == 0o600
            assert assets[0].read_bytes() == feed.asset

            applied = run(cdm, env, "update", "apply")
            assert applied.returncode == 0, applied
            assert "Installed cdm 99.0.0" in applied.stdout, applied.stdout
            assert current_version(prefix) == "99.0.0"
            assert (prefix / "versions/0.3.1/bin/cdm").exists()
            installed = prefix / "versions/99.0.0/bin/cdm"
            assert installed.exists() and os.access(installed, os.X_OK)

            rolled = run(cdm, env, "update", "rollback")
            assert rolled.returncode == 0, rolled
            assert current_version(prefix) == "0.3.1"
            assert "0.3.1" in rolled.stdout, rolled.stdout

            # A tampered asset is rejected and the active version is unchanged.
            feed.version = "99.0.1"
            feed.asset = Feed.make_asset("99.0.1")
            feed.tampered = True
            checked = run(cdm, env, "update", "check", "--force")
            assert checked.returncode == 0, checked
            bad = run(cdm, env, "update", "download")
            assert bad.returncode == 1, bad
            assert "verification failed" in bad.stderr.lower(), bad.stderr
            assert current_version(prefix) == "0.3.1"
            assert not list(update_dir.glob("*.part.*"))

            feed.tampered = False
            feed.bad_signature = True
            requests = feed.asset_requests
            bad = run(cdm, env, "update", "apply")
            assert bad.returncode == 1 and "signature" in bad.stderr, bad
            assert current_version(prefix) == "0.3.1"
            assert feed.asset_requests == requests
            feed.bad_signature = False

            # A package-managed install refuses and prints the manager command.
            marker.write_text("deb\n")
            refused = run(cdm, env, "update", "apply")
            assert refused.returncode == 1, refused
            apt = "sudo apt update && sudo apt upgrade cdm"
            assert apt in refused.stderr, refused.stderr
            assert feed.asset_requests == requests
            assert apt in run(cdm, env, "update", "status").stdout
            assert current_version(prefix) == "0.3.1"

            # update.mode = "off" makes no network request.
            marker.write_text("portable\n")
            write_config(config, port, mode="off")
            requests = feed.asset_requests
            disabled = run(cdm, env, "update", "download")
            assert disabled.returncode == 1, disabled
            assert "disabled" in disabled.stderr.lower(), disabled.stderr
            assert feed.asset_requests == requests

            # The detached helper waits for the old process, then execs the new
            # binary as `cdm daemon`.
            helper_out = root / "helper-args"
            fake = root / "fake-cdm"
            fake.write_text(f"#!/bin/sh\necho $@ > {helper_out}\n")
            fake.chmod(0o755)
            sleeper = subprocess.Popen(["sleep", "30"])
            helper = subprocess.Popen(
                [
                    cdm,
                    "update-helper",
                    "--wait-pid",
                    str(sleeper.pid),
                    "--exec",
                    str(fake),
                ],
                env=env,
            )
            sleeper.terminate()
            sleeper.wait(timeout=10)
            helper.wait(timeout=10)
            assert helper.returncode == 0, helper.returncode
            assert helper_out.read_text().strip() == "daemon"

            # Apply through the daemon's normal IPC entry point. The replacement
            # records both helper launches without starting a second test daemon.
            launch_log = root / "restart.log"
            env["CDM_TEST_LAUNCH_LOG"] = str(launch_log)
            env["CDM_FOREGROUND"] = "1"
            image = root / "cdm old.AppImage"
            image.write_bytes(b"#!/bin/sh\nexit 1\n")
            image.chmod(0o755)
            env["APPIMAGE"] = str(image)
            marker.write_text("appimage\n")
            feed.version = "99.0.2"
            feed.image = True
            feed.asset = b'#!/bin/sh\nprintf "%s\\n" "$1" >> "$CDM_TEST_LAUNCH_LOG"\n'
            write_config(config, port)
            daemon = subprocess.Popen(
                [cdm, "daemon"], env=env, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
            )
            socket_path = runtime_home / "cdm.sock"
            try:
                wait_for_socket(socket_path, daemon)
                status = exchange(socket_path, 73, b'{"force":true}')
                assert status["can_apply"], status
                assert status["latest_version"] == "99.0.2"
                feed.tampered = True
                assert exchange(socket_path, 75)["ok"]
                failure = wait_for_status(socket_path, lambda value: value["phase"] == "failed")
                assert "SHA-256 mismatch" in failure["error"], failure
                assert image.read_bytes() != feed.asset
                feed.tampered = False
                subscriber = connect(socket_path)
                try:
                    subscriber.sendall(struct.pack("=II", 0, 34))
                    assert exchange(socket_path, 75)["ok"]
                    while True:
                        message, payload = read_event(subscriber)
                        if message == 76 and json.loads(payload)["phase"] == "restarting":
                            break
                finally:
                    subscriber.close()
                assert daemon.wait(timeout=15) == 0
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    if launch_log.exists() and len(launch_log.read_text().splitlines()) == 2:
                        break
                    time.sleep(0.05)
                assert sorted(launch_log.read_text().splitlines()) == ["daemon", "gui"]
                assert image.read_bytes() == feed.asset
                assert os.access(image, os.X_OK)
                assert (root / "cdm old.AppImage.previous").read_bytes() == b"#!/bin/sh\nexit 1\n"
            finally:
                if daemon.poll() is None:
                    daemon.terminate()
                    daemon.wait(timeout=15)
        finally:
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_update_apply.py CDM_BINARY")
    main(sys.argv[1])
