#!/usr/bin/env python3
"""Exercise `cdm update status|check` against a loopback release feed."""

from __future__ import annotations

import http.server
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import threading

from update_signing_fixture import sign_feed


class Feed:
    def __init__(self) -> None:
        self.requests = 0
        self.bad_signature = False
        self.manifest = json.dumps(
            {
                "schema": 1,
                "channel": "stable",
                "version": "99.0.0",
                "tag": "v99.0.0",
                "released_at": "2026-12-03T12:00:00Z",
                "min_supported": "0.0.1",
                "rollout": 100,
                "notes_url": "https://example.test/releases/v99.0.0",
                "assets": [
                    {
                        "os": "linux",
                        "arch": "x86_64",
                        "format": "appimage",
                        "url": "https://example.test/cdm-99.0.0-linux-x86_64.AppImage",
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
            if self.path == "/update-stable.json":
                feed.requests += 1
                body = feed.manifest
            elif self.path == "/update-stable.json.sig":
                body = sign_feed(feed.manifest)
                if feed.bad_signature:
                    body = b"!" + body[1:]
            elif self.path == "/bad.json":
                body = b"{}"
            elif self.path == "/bad.json.sig":
                body = sign_feed(b"{}")
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("ETag", '"cli-v1"')
            self.end_headers()
            self.wfile.write(body)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server


def run(cdm: str, env: dict[str, str], *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [cdm, *args], env=env, capture_output=True, text=True, timeout=30
    )


def write_config(path: Path, port: int, mode: str = "notify",
                 path_suffix: str = "/update-stable.json") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "config_version = 3\n"
        "[update]\n"
        f'mode = "{mode}"\n'
        'channel = "stable"\n'
        "check_interval_hours = 24\n"
        f'base_url = "http://127.0.0.1:{port}{path_suffix}"\n'
        'pinned_version = ""\n'
    )


def main(cdm: str) -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-update-cli-") as temporary:
        root = Path(temporary)
        state_home = root / "state"
        runtime_home = root / "runtime"
        runtime_home.mkdir()
        env = dict(
            os.environ,
            HOME=temporary,
            XDG_RUNTIME_DIR=str(runtime_home),
            XDG_STATE_HOME=str(state_home),
            DOWNLOADMGR_ROOT=temporary,
        )
        env.pop("XDG_CONFIG_HOME", None)
        env.pop("XDG_DATA_HOME", None)
        env.pop("XDG_CACHE_HOME", None)
        env.pop("CDM_INSTALL_SOURCE_FILE", None)

        feed = Feed()
        server = make_server(feed)
        port = server.server_address[1]
        config = root / ".config/cdm/config.toml"
        write_config(config, port)
        try:
            status = run(cdm, env, "update", "status")
            assert status.returncode == 0, status
            assert "latest known: none" in status.stdout, status.stdout

            checked = run(cdm, env, "update", "check", "--force")
            assert checked.returncode == 0, checked
            assert "A newer release 99.0.0 is available" in checked.stdout, checked.stdout
            assert feed.requests == 1, feed.requests

            state_path = state_home / "cdm" / "update-state.json"
            assert state_path.exists(), state_path
            mode = stat.S_IMODE(state_path.stat().st_mode)
            assert mode == 0o600, oct(mode)
            assert not list(state_path.parent.glob("*.tmp.*"))

            skipped = run(cdm, env, "update", "check")
            assert skipped.returncode == 0, skipped
            assert "skipped" in skipped.stdout.lower(), skipped.stdout
            assert feed.requests == 1, feed.requests

            status = run(cdm, env, "update", "status")
            assert "latest known: 99.0.0" in status.stdout, status.stdout
            assert "last check: never" not in status.stdout, status.stdout

            feed.bad_signature = True
            rejected = run(cdm, env, "update", "check", "--force")
            assert rejected.returncode == 1 and "signature" in rejected.stderr, rejected
            assert json.loads(state_path.read_bytes())["latest_version"] == "99.0.0"
            feed.bad_signature = False

            write_config(config, port, mode="off")
            disabled = run(cdm, env, "update", "check", "--force")
            assert disabled.returncode == 0, disabled
            assert "disabled" in disabled.stdout.lower(), disabled.stdout
            assert feed.requests == 2, feed.requests

            write_config(config, port, path_suffix="/bad.json")
            bad = run(cdm, env, "update", "check", "--force")
            assert bad.returncode == 1, bad
            assert "Update check failed" in bad.stderr, bad.stderr

            # A closed port exercises the offline path.
            write_config(config, 1)
            offline = run(cdm, env, "update", "check", "--force")
            assert offline.returncode == 1, offline
            assert "Update check failed" in offline.stderr, offline.stderr
        finally:
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_update_cli.py CDM_BINARY")
    main(sys.argv[1])
