# SPDX-License-Identifier: MIT
"""Exercise restore and YouTube offer confirmation through the Windows daemon."""

import base64
from contextlib import closing
import errno
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import threading

from test_daemon_lifecycle_windows import isolated_environment, socket_path, wait_named_pipe
from test_windows_http import until
from test_windows_import_export import export_archive
from test_windows_scanner import scanner_settings
from test_windows_state import command, running_daemon


WATCH = "https://www.youtube.com/watch?v=fixture1234"
STREAM = "https://fixture.googlevideo.com/videoplayback?sig=fixture-signed-secret"
TOKEN = b"fixture-browser-token-0123456789"
# Same protobuf fields as the capture fixture in test_youtube_sabr.c.
CAPTURE = base64.b64encode(
    bytes.fromhex("2a030102038a0103089103820103088c019a01")
    + bytes((len(TOKEN) + 2, 0x12, len(TOKEN))) + TOKEN
).decode("ascii")


class DenyingProxy(BaseHTTPRequestHandler):
    def do_CONNECT(self):
        self.server.requests.append(self.path)
        self.send_error(403)

    def log_message(self, *_):
        pass


def exchange(pipe, kind, payload, size):
    wire = struct.pack("<II", len(payload), kind) + payload
    assert pipe.write(wire) == len(wire)
    reply = bytearray()
    while len(reply) < size:
        part = pipe.read(size - len(reply))
        assert part, (kind, len(reply))
        reply.extend(part)
    return reply


def connect(executable, env):
    path = socket_path(command(executable, env, "doctor").stdout)

    def open_listener():
        if not wait_named_pipe(path, 250):
            return None
        try:
            return open(path, "r+b", buffering=0)
        except OSError as error:
            # Another connection can take the listening instance after the wait.
            if error.errno not in (errno.ENOENT, errno.EINVAL, errno.EBUSY):
                raise
            return None

    return until(open_listener, f"could not connect to {path}")


def offer(pipe, request_id, **overrides):
    data = dict(
        request_id=request_id, url=WATCH, filename="fixture.mp4", kind="video",
        youtube_sabr_url=STREAM, youtube_request=CAPTURE, youtube_height=2160,
        youtube_itag=401, cookie="session=fixture-cookie-secret",
    )
    data.update(overrides)
    # Raw IpcBrowserOffer is 4,888 bytes on x64 and starts with offer_id.
    reply = exchange(pipe, 67, json.dumps(data).encode(), 4888)
    return struct.unpack_from("<I", reply)[0]


def confirm(pipe, offer_id, path):
    destination = str(path).encode()
    reply = exchange(pipe, 43, struct.pack("<II", offer_id, len(destination)) + destination, 8)
    result, job = struct.unpack("<B3xI", reply)
    assert result == 0 and job != 0, (result, job)
    return job


def row(database, job):
    with closing(sqlite3.connect(database)) as db:
        return db.execute(
            """SELECT status, last_error, requires_browser_context, site_format_id
               FROM downloads WHERE id=?""", (job,),
        ).fetchone()


def run(executable, ffmpeg, scanner, root, proxy):
    env = isolated_environment(root)
    for key in tuple(env):
        if key.lower().endswith("_proxy"):
            del env[key]
    env.update(CDM_FOREGROUND="1", HTTPS_PROXY=f"http://127.0.0.1:{proxy.server_port}")
    output = Path(env["DOWNLOADMGR_ROOT"])
    output.mkdir()
    config = Path(env["CDM_CONFIG_HOME"]) / "config.toml"
    config.parent.mkdir()
    config.write_text(f"[tools]\nffmpeg_path = '{ffmpeg}'\n[retry]\nmax_attempts = 0\n",
                      encoding="utf-8")
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    dest = output / "vidéo.mp4"
    transcript = root / "daemon.txt"
    scanner_marker = root / "scanner-argv.txt"
    with running_daemon(executable, env, transcript, cwd=root):
        scanner_settings(executable, env, scanner, "clean", scanner_marker)
        with connect(executable, env) as pipe:
            first = offer(pipe, "initial")
            assert first
            job = confirm(pipe, first, dest)
        until(lambda: proxy.requests, "initial SABR request did not reach the local proxy")
        assert set(proxy.requests) == {"fixture.googlevideo.com:443"}

    proxy.requests.clear()
    with closing(sqlite3.connect(database)) as db:
        # Simulate a daemon interrupted after it saved ACTIVE but before completion.
        db.execute("UPDATE downloads SET status='ACTIVE' WHERE id=?", (job,))
        db.execute(
            """INSERT INTO downloads (id,url,dest_path,status,created_at,site_grab)
               VALUES (?,?,?,?,0,1)""",
            (job + 1, "https://legacy.invalid/watch", str(output / "legacy.mp4"), "QUEUED"),
        )
        db.commit()

    with running_daemon(executable, env, transcript, cwd=root):
        assert row(database, job) == ("PAUSED", "", 1, "401")
        until(lambda: row(database, job + 1)[0] == "ERROR", "legacy job did not terminate")
        assert row(database, job + 1)[1] == "External site downloads are no longer supported"
        with connect(executable, env) as pipe:
            assert offer(pipe, "bad-request", youtube_request="!!!!") == 0
            assert offer(pipe, "bad-origin", youtube_sabr_url="https://invalid/videoplayback") == 0
            assert row(database, job)[0] == "PAUSED"
            assert proxy.requests == []
            fresh = offer(pipe, "fresh")
            assert fresh and confirm(pipe, fresh, output / "ignored.mp4") == job
        until(lambda: proxy.requests, "restored job did not use the fresh context")
        until(lambda: row(database, job)[0] == "ERROR", "denied SABR requests did not terminate")
        assert set(proxy.requests) == {"fixture.googlevideo.com:443"}
        assert sorted(p.name for p in output.iterdir()) == [dest.name]
        assert dest.stat().st_size == 0
        assert not (root / "argv.txt").exists() and not scanner_marker.exists()
        archive = root / "downloads.json"
        export_archive(executable, env, archive, "--include-history")
        with closing(sqlite3.connect(database)) as db:
            assert db.execute("SELECT count(*) FROM downloads").fetchone() == (2,)
            assert db.execute(
                "SELECT cookie,referrer,extra_headers FROM downloads WHERE id=?", (job,),
            ).fetchone() == ("", "", "")
        artifacts = [archive.read_bytes()]
        for directory in ("DATA", "STATE"):
            artifacts.extend(p.read_bytes() for p in Path(env[f"CDM_{directory}_HOME"]).iterdir()
                             if p.is_file())
        artifacts.append(transcript.read_bytes())
        for secret in (TOKEN, CAPTURE.encode(), b"fixture-signed-secret", b"fixture-cookie-secret"):
            assert all(secret not in artifact for artifact in artifacts), secret


def main():
    executable, ffmpeg, scanner = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm youtube 测 ", dir=executable.parent) as tmp:
        with ThreadingHTTPServer(("127.0.0.1", 0), DenyingProxy) as proxy:
            proxy.requests = []
            worker = threading.Thread(target=proxy.serve_forever, daemon=True)
            worker.start()
            try:
                run(executable, ffmpeg, scanner, Path(tmp), proxy)
            finally:
                proxy.shutdown()
                worker.join()


if __name__ == "__main__":
    main()
