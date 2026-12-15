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


def main(cdm, openssl):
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
        assert "install source: msi" in status and "installed version:" in status
        assert "https://github.com/opu-hossain/cdm/releases" in status
        assert "setup.exe" in run(executable, env, "apply", success=False)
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

        def set_config(origin):
            config.write_text('[update]\nmode = "notify"\nchannel = "stable"\n'
                              f'base_url = "{origin}/update-stable.json"\n')

        def publish(server, version="99.0.0", paused=False,
                    arch="x86_64", kind="setup", bad_signature=False):
            name = f"cdm-{version}-windows-{arch}-setup.exe"
            if kind == "zip":
                name = f"cdm-{version}-windows-{arch}.zip"
            feed.write_text(json.dumps({
                "schema": 1, "channel": "stable", "version": version,
                "tag": "v" + version, "released_at": "2026-12-03T12:00:00Z",
                "min_supported": "0.0.0", "rollout": 100, "kill_switch": paused,
                "notes_url": f"https://example.test/releases/v{version}",
                "assets": [{"os": "windows", "arch": arch, "format": kind,
                            "url": f"https://example.test/{name}", "size": 42,
                            "sha256": "0" * 64}],
            }))
            subprocess.run([sys.executable, "-B", ROOT / "scripts/sign-update-manifest.py",
                            "--key", pem, "--openssl", openssl, feed], check=True,
                           capture_output=True)
            sig = feed.with_suffix(".json.sig").read_bytes()
            server.feed = {"/update-stable.json": feed.read_bytes(),
                           "/update-stable.json.sig": base64.b64encode(bytes(64))
                           if bad_signature else sig}

        with http_origin(UpdateOrigin) as (server, origin):
            server.requests = []
            set_config(origin)
            publish(server)
            checked = run(executable, env, "check")
            assert "99.0.0" in checked and "https://example.test/releases/v99.0.0" in checked
            assert server.requests == ["/update-stable.json", "/update-stable.json.sig"]
            publish(server, bad_signature=True)
            assert "signature" in run(executable, env, "check", success=False)
            publish(server)
            server.feed["/update-stable.json"] += b" "
            assert "signature" in run(executable, env, "check", success=False)
            publish(server, version="0.0.0")
            assert "up to date" in run(executable, env, "check")
            publish(server, paused=True)
            assert "paused" in run(executable, env, "check")
            publish(server, arch="aarch64", kind="zip")
            assert "no Windows x64 setup" in run(executable, env, "check")
            assert all(path.startswith("/update-stable.json") for path in server.requests)
        assert "Update check failed" in run(executable, env, "check", success=False)
        assert hashlib.sha256(executable.read_bytes()).digest() == digest
        assert db.read_bytes() == b"synthetic queue state"
        assert not Path(env["CDM_STATE_HOME"]).exists()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), sys.argv[2])
