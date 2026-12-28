# SPDX-License-Identifier: MIT
"""Run the real Windows CLI against a signed, disposable loopback feed."""

import base64
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from test_daemon_lifecycle_windows import isolated_environment
from test_windows_http import Origin, http_origin


# RFC 8032 test vector 1. Its public key is embedded only in the test build.
KEY = ("302e020100300506032b657004220420"
       "9d61b19deffd5a60ba844af492ec2cc4"
       "4449c5697b326919703bac031cae7f60")
ROOT = Path(__file__).resolve().parents[1]


class UpdateOrigin(Origin):
    def do_GET(self):
        self.server.requests.append(self.path)
        body = self.server.feed.get(self.path)
        if body is None:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def run(executable, env, *args, success=True):
    result = subprocess.run([executable, "update", *args], env=env, text=True,
                            capture_output=True, timeout=15)
    assert (result.returncode == 0) == success, result
    return result.stdout + result.stderr


def main(cdm, openssl, fixture):
    with tempfile.TemporaryDirectory(prefix="cdm updates ") as directory:
        root = Path(directory) / "使用者"
        root.mkdir()
        app = root / "Programs" / "cdm"
        app.mkdir(parents=True)
        executable = Path(shutil.copy2(cdm, app / "cdm.exe"))
        for dll in cdm.parent.glob("*.dll"):
            shutil.copy2(dll, app)
        env = isolated_environment(root)
        env["LOCALAPPDATA"] = env["ProgramData"] = str(root)
        foreign = root / "cdm" / "install-source"
        foreign.parent.mkdir()
        foreign.write_bytes(b"msi")
        env["CDM_INSTALL_SOURCE_FILE"] = str(foreign)
        marker = app / "share" / "cdm" / "install-source"
        marker.parent.mkdir(parents=True)
        assert "install source: unknown" in run(executable, env, "status")
        marker.write_bytes(b"msi\x00foreign")
        assert "install source: unknown" in run(executable, env, "status")
        marker.write_bytes(b"msi")
        status = run(executable, env, "status")
        assert "install source: msi" in status and status.startswith("cdm ")
        assert not Path(env["CDM_STATE_HOME"]).exists()

        db = Path(env["CDM_DATA_HOME"]) / "downloads.db"
        db.parent.mkdir()
        db.write_bytes(b"synthetic queue state")
        config = Path(env["CDM_CONFIG_HOME"]) / "config.toml"
        config.parent.mkdir()
        key = Path(directory) / "key.der"
        key.write_bytes(bytes.fromhex(KEY))
        pem = Path(directory) / "key.pem"
        subprocess.run([openssl, "pkey", "-inform", "DER", "-in", key, "-out", pem],
                       check=True)
        feed = Path(directory) / "update-stable.json"
        digest = hashlib.sha256(executable.read_bytes()).digest()
        setup = fixture.read_bytes()

        def set_config(origin):
            config.write_text('[update]\nmode = "notify"\nchannel = "stable"\n'
                              f'base_url = "{origin}/update-stable.json"\n')

        def publish(server, version="99.0.0", paused=False,
                    arch="x86_64", kind="setup", bad_signature=False, tampered=False):
            name = f"cdm-{version}-windows-{arch}-setup.exe"
            if kind == "zip":
                name = f"cdm-{version}-windows-{arch}.zip"
            feed.write_text(json.dumps({
                "schema": 1, "channel": "stable", "version": version,
                "tag": "v" + version, "released_at": "2026-12-03T12:00:00Z",
                "min_supported": "0.0.0", "rollout": 100, "kill_switch": paused,
                "notes_url": f"https://example.test/releases/v{version}",
                "assets": [{"os": "windows", "arch": arch, "format": kind,
                            "url": f"{origin}/{name}", "size": len(setup),
                            "sha256": hashlib.sha256(setup).hexdigest()}],
            }))
            subprocess.run([sys.executable, "-B", ROOT / "scripts/sign-update-manifest.py",
                            "--key", pem, "--openssl", openssl, feed], check=True,
                           capture_output=True)
            sig = feed.with_suffix(".json.sig").read_bytes()
            server.feed = {"/update-stable.json": feed.read_bytes(),
                           "/update-stable.json.sig": base64.b64encode(bytes(64))
                           if bad_signature else sig,
                           "/" + name: (setup[:-1] + bytes([setup[-1] ^ 1]))
                           if tampered else setup}

        with http_origin(UpdateOrigin) as (server, origin):
            server.requests = []
            set_config(origin)
            publish(server)
            checked = run(executable, env, "check")
            assert "99.0.0" in checked and "https://example.test/releases/v99.0.0" in checked
            assert server.requests == ["/update-stable.json", "/update-stable.json.sig"]

            # Regular checks honor the interval. Each new fixture needs a fresh fetch.
            server.requests.clear()
            assert "check interval has not elapsed" in run(executable, env, "check")
            assert not server.requests
            publish(server, bad_signature=True)
            assert "signature" in run(executable, env, "check", "--force", success=False)
            publish(server)
            server.feed["/update-stable.json"] += b" "
            assert "signature" in run(executable, env, "check", "--force", success=False)
            publish(server, version="0.0.0")
            assert "up to date" in run(executable, env, "check", "--force")
            publish(server, paused=True)
            assert "paused" in run(executable, env, "check", "--force")
            publish(server, arch="aarch64", kind="zip")
            assert "no compatible signed update asset" in run(executable, env, "apply", success=False)

            setup_started = root / "setup-started"
            desktop_reopened = root / "desktop-reopened"
            env["CDM_TEST_SETUP_LAUNCHED"] = str(setup_started)
            env["CDM_TEST_DESKTOP_REOPENED"] = str(desktop_reopened)
            publish(server, tampered=True)
            assert "SHA-256 mismatch" in run(executable, env, "apply", success=False)
            assert not setup_started.exists()
            assert hashlib.sha256(executable.read_bytes()).digest() == digest
            assert db.read_bytes() == b"synthetic queue state"

            # Start the real daemon with a fresh DB and let the copied helper
            # run a signed stand-in setup, then reopen the desktop fixture.
            db.unlink()
            shutil.copy2(fixture, app / "cdm-gui.exe")
            publish(server, version="99.0.1")
            daemon = subprocess.Popen([executable, "daemon"], env=env,
                                      stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL)
            try:
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    running = subprocess.run([executable, "daemon", "status"],
                                             env=env, capture_output=True, text=True, timeout=5)
                    if f"running (pid {daemon.pid})" in running.stdout:
                        break
                    assert daemon.poll() is None
                    time.sleep(0.1)
                else:
                    raise AssertionError("daemon did not become ready")
                result = run(executable, env, "apply")
                assert "Restarting cdm" in result, result
                assert daemon.wait(timeout=15) == 0
                deadline = time.monotonic() + 20
                while not desktop_reopened.exists() and time.monotonic() < deadline:
                    time.sleep(0.1)
                assert setup_started.exists() and desktop_reopened.exists()
            finally:
                subprocess.run([executable, "daemon", "stop"], env=env,
                               capture_output=True, timeout=20)
                if daemon.poll() is None:
                    daemon.terminate()
                daemon.wait(timeout=15)
        assert "Update check failed" in run(executable, env, "check", "--force", success=False)
        assert hashlib.sha256(executable.read_bytes()).digest() == digest


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), sys.argv[2], Path(sys.argv[3]))
