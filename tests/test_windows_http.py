# SPDX-License-Identifier: MIT
"""Exercise HTTP jobs through the Windows daemon and CLI."""

from contextlib import closing, contextmanager
from datetime import datetime, timedelta
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import re
import sqlite3
import struct
import sys
import tempfile
import threading
import time

from test_daemon_lifecycle_windows import isolated_environment, socket_path, wait_named_pipe
from test_windows_state import command, running_daemon, status

BODY = bytes(range(256)) * 1024


@contextmanager
def http_origin(handler):
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        server.first_request = threading.Event()
        server.second_request = threading.Event()
        server.retry_requested = threading.Event()
        server.release = threading.Event()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server, f"http://127.0.0.1:{server.server_port}"
        finally:
            server.release.set()
            server.shutdown()
            thread.join(timeout=5)
            assert not thread.is_alive()


class Origin(BaseHTTPRequestHandler):
    def send_body_headers(self):
        self.send_response(200)
        self.send_header("Content-Length", str(len(BODY)))
        if self.path == "/named.bin":
            self.send_header("Content-Disposition", 'attachment; filename="renamed.bin"')
        self.end_headers()

    def do_HEAD(self):
        if self.path == "/second.bin":
            self.server.second_request.set()
        self.send_body_headers()

    def do_GET(self):
        if self.path == "/retry.bin" and not self.server.retry_requested.is_set():
            self.server.retry_requested.set()
            self.send_error(503)
            return
        self.send_body_headers()
        if self.path == "/gated.bin":
            self.server.first_request.set()
            if not self.server.release.wait(12):
                return
        try:
            self.wfile.write(BODY)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def log_message(self, *_args):
        pass


def until(predicate, description, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.05)
    raise AssertionError(description)


def list_rows(executable, env, state=None):
    args = ["cli", "list"]
    if state:
        args += ["--status", state]
    return [line.split("\t") for line in command(executable, env, *args).stdout.splitlines()[1:]]


def add(executable, env, url, directory, *args):
    result = command(executable, env, "cli", "add", url, str(directory), *args)
    match = re.search(r"\bID:?\s*(\d+)", result.stdout)
    assert match and int(match[1]) > 0, result
    return match[1]


def wait_for_state(executable, env, download_id, state, timeout=10):
    until(lambda: any(row[0] == download_id for row in list_rows(executable, env, state)),
          f"job {download_id} did not reach {state}", timeout)


def update_default_queue(executable, env, start=b"", stop=b"", action=b"none"):
    # Queue and MsgHeader from download_record.h and ipc_protocol.h (Win64 ABI).
    queue = struct.pack("<I128sii6s6s16s512sq", 1, b"Default", 0, 1,
                        start, stop, action, b"", 0)
    frame = struct.pack("<II", len(queue), 47) + queue  # MSG_QUEUE_UPDATE
    pipe = socket_path(command(executable, env, "doctor").stdout)
    assert wait_named_pipe(pipe, 3000), f"queue IPC pipe unavailable: {pipe}"
    with open(pipe, "r+b", buffering=0) as connection:
        assert connection.write(frame) == len(frame)
        return connection.read(1)


def check_scheduler(executable, env, server, origin, destinations):
    later = datetime.now() + timedelta(minutes=5)
    start = later.strftime("%H:%M").encode("ascii")
    stop = (later + timedelta(minutes=1)).strftime("%H:%M").encode("ascii")
    assert update_default_queue(executable, env, start, stop) == b"\0"
    assert update_default_queue(executable, env, action=b"command") == b"\x02"
    replaced = add(executable, env, origin + "/replaced.bin", destinations)
    replacement = destinations / "replaced.bin"
    replacement.rename(destinations / "original-reservation.bin")
    replacement.write_bytes(b"unrelated")
    command(executable, env, "cli", "cancel", replaced)
    wait_for_state(executable, env, replaced, "CANCELED")
    assert replacement.read_bytes() == b"unrelated"
    first = add(executable, env, origin + "/gated.bin", destinations)
    second = add(executable, env, origin + "/second.bin", destinations)
    assert not server.first_request.wait(0.8), "closed schedule started a transfer"
    assert not server.second_request.is_set()
    wait_for_state(executable, env, first, "QUEUED")
    wait_for_state(executable, env, second, "QUEUED")

    assert update_default_queue(executable, env) == b"\0"
    assert server.first_request.wait(5), "open schedule failed to start first job"
    wait_for_state(executable, env, first, "ACTIVE")
    duplicate = add(executable, env, origin + "/gated.bin", destinations)
    assert duplicate == first
    assert [row[0] for row in list_rows(executable, env, "ACTIVE")] == [first]
    assert not server.second_request.wait(0.8), "second job bypassed the queue limit"
    command(executable, env, "cli", "cancel", first)
    wait_for_state(executable, env, first, "CANCELED")
    assert not (destinations / "gated.bin").exists()
    assert server.second_request.wait(5), "cancel did not free the queue slot"
    wait_for_state(executable, env, second, "DONE")
    assert (destinations / "second.bin").read_bytes() == BODY


def check_pause_resume(executable, env, server, origin, destinations):
    server.first_request.clear()
    download = add(executable, env, origin + "/gated.bin", destinations)
    assert server.first_request.wait(5), "pause fixture did not enter GET"
    command(executable, env, "cli", "pause", download)
    wait_for_state(executable, env, download, "PAUSED")
    server.release.set()
    command(executable, env, "cli", "resume", download)
    wait_for_state(executable, env, download, "DONE")
    assert (destinations / "gated.bin").read_bytes() == BODY


def check_bandwidth(executable, env, origin, destinations):
    for name, flags, global_cap in (
        ("per-download.bin", ("--limit", "65536"), 0),
        ("global.bin", (), 65536),
    ):
        command(executable, env, "config", "set", "throttle.max_speed_bytes_per_sec",
                str(global_cap))
        started = time.monotonic()
        download = add(executable, env, f"{origin}/{name}", destinations, *flags)
        wait_for_state(executable, env, download, "DONE", timeout=14)
        assert time.monotonic() - started >= 2.0, f"bandwidth cap bypassed for {name}"
        assert (destinations / name).read_bytes() == BODY


def check_legacy_jobs(executable, env, root, destinations, origin):
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    fixtures = (
        (80, "legacy-hls", 1, 0, "Unsupported media manifest"),
        (81, "legacy-dash", 2, 0, "Unsupported media manifest"),
        (82, "legacy-video", 3, 0, "Unsupported media manifest"),
        (83, "legacy-site", 0, 1, "External site downloads are no longer supported"),
    )
    # Seed old rows while the daemon is stopped. Only the daemon runs them.
    with closing(sqlite3.connect(database)) as db, db:
        db.executemany(
            "INSERT INTO downloads(id, url, dest_path, status, media_kind, site_grab, "
            "site_format_id) VALUES (?, ?, ?, 'QUEUED', ?, ?, ?)",
            [(job_id, f"{origin}/{name}", str(destinations / name), media, site,
              "22" if media == 3 else "")
             for job_id, name, media, site, _ in fixtures],
        )
    with running_daemon(executable, env, root / "legacy-daemon.txt"):
        for job_id, name, *_ in fixtures:
            wait_for_state(executable, env, str(job_id), "ERROR")
            assert not (destinations / name).exists()
    with closing(sqlite3.connect(database)) as db:
        rows = db.execute("SELECT id, last_error FROM downloads WHERE id >= 80 ORDER BY id")
        assert rows.fetchall() == [(row[0], row[-1]) for row in fixtures]


def main():
    executable = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="cdm http \u6d4b\u8bd5 ", dir=executable.parent) as tmp:
        root = Path(tmp)
        destinations = root / "downloads"
        destinations.mkdir()
        env = isolated_environment(root)
        env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1")
        sentinel = destinations / "sample.bin"
        sentinel.write_bytes(b"keep me")
        with http_origin(Origin) as (server, origin):
            check_http_jobs(executable, env, root, destinations, server, origin, sentinel)
            check_legacy_jobs(executable, env, root, destinations, origin)


def check_http_jobs(executable, env, root, destinations, server, origin, sentinel):
    with running_daemon(executable, env, root / "daemon.txt") as daemon:
        download_id = add(executable, env, origin + "/sample.bin", destinations,
                          "--sha256", hashlib.sha256(BODY).hexdigest())
        wait_for_state(executable, env, download_id, "DONE")
        assert sentinel.read_bytes() == b"keep me"
        assert (destinations / "sample(1).bin").read_bytes() == BODY
        batch = root / "batch \u6d4b.txt"
        batch.write_text(origin + "/named.bin\n", encoding="utf-8")
        result = command(executable, env, "cli", "add", "--file", str(batch),
                         str(destinations))
        assert "Download added" in result.stdout, result
        until(lambda: (destinations / "renamed.bin").exists() and
              any(row[-1] == "renamed.bin" for row in list_rows(executable, env, "DONE")),
              "server-selected filename did not complete")
        assert (destinations / "renamed.bin").read_bytes() == BODY
        assert not (destinations / "named.bin").exists()
        command(executable, env, "cli", "add", origin + "/deferred.m3u8",
                str(destinations), success=False)
        check_scheduler(executable, env, server, origin, destinations)
        check_pause_resume(executable, env, server, origin, destinations)
        retry = add(executable, env, origin + "/retry.bin", destinations)
        wait_for_state(executable, env, retry, "DONE")
        assert server.retry_requested.is_set()
        assert (destinations / "retry.bin").read_bytes() == BODY
        check_bandwidth(executable, env, origin, destinations)
        assert f"Daemon: running (pid {daemon.pid})" in status(executable, env)


if __name__ == "__main__":
    main()
