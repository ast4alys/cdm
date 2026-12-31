#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise segmented HTTP through the daemon and its persisted state."""

from contextlib import closing, contextmanager
from email.utils import formatdate
import hashlib
import http.server
import os
from pathlib import Path
from urllib.parse import urlsplit
import re
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time


BODY = hashlib.shake_128(b"segmented fixture").digest(3 * 1024 * 1024)
REPLACEMENT = hashlib.shake_128(b"replacement fixture").digest(len(BODY))
TAG = '"test-version"'
PREFIX = 48 * 1024
WITHHELD = 64 * 1024
MIB = 1024 * 1024
PACED_BODY = BODY * 4
TAIL_BODY = BODY * 8
TAIL_SIZE = 384 * 1024


class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def serve_tarpit(self, data):
        # Keep healthy requests open while the excess connection waits for
        # headers. The timeout must leave the original request streaming.
        server = self.server
        assert self.send_body(data[:PREFIX])
        if not server.tarpit.wait(4):
            return
        for offset in range(PREFIX, len(data), WITHHELD):
            time.sleep(0.025)
            if not self.send_body(data[offset:offset + WITHHELD]):
                return

    def do_HEAD(self):
        self.server.requests.append(("HEAD", None, None, 0, 0))
        self.send_error(405)

    def do_GET(self):
        if self.path.startswith("http://drive.usercontent.google.com/"):
            self.path = urlsplit(self.path).path
        if self.path != "/tarpit.bin":
            self.serve_get()
            return
        server = self.server
        with server.rate_lock:
            server.tarpit_active += 1
            active = server.tarpit_active
            server.tarpit_peak = max(server.tarpit_peak, active)
        try:
            self.serve_get(tarpitted=active > 2)
        finally:
            with server.rate_lock:
                server.tarpit_active -= 1

    def serve_get(self, tarpitted=False):
        server = self.server
        header = self.headers.get("Range")
        tag = self.headers.get("If-Range")
        request = ("GET", header, tag, time.monotonic(), self.client_address[1])
        server.requests.append(request)
        if self.path == "/redirect.bin":
            self.send_response(302)
            self.send_header("Location", "/different.bin" if server.changed else "/original.bin")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path.startswith("/expiring") and server.expiry_code:
            self.send_error(server.expiry_code)
            return
        if self.path == "/fresh.bin" and self.headers.get("X-Session") != "new":
            self.send_error(401)
            return
        body = REPLACEMENT if self.path == "/different.bin" else BODY
        etag = '"different"' if self.path == "/other-tag.bin" else TAG
        if self.path == "/drive-ramp.bin":
            body = TAIL_BODY * 2
        if self.path == "/tarpit.bin":
            body = TAIL_BODY
            if tarpitted:
                server.tarpit.set()
                self.close_connection = True
                # Block until the client closes without ever sending headers.
                self.connection.settimeout(8)
                try:
                    self.connection.recv(1)
                except OSError:
                    pass
                return
        if self.path == "/paced-origin.bin":
            body = PACED_BODY
        elif self.path.startswith("/paced-tail-"):
            if header == "bytes=0-":
                server.release.wait(8)
                return
            body = TAIL_BODY
        if self.path == "/oversized-etag.bin":
            if header and not header.endswith("-") and tag == TAG:
                server.oversized.set()
                etag = '"' + ('Z' * 300) + '"'
            elif server.oversized.is_set():
                etag = '"replacement"'
            if server.oversized.is_set():
                body = REPLACEMENT
        if self.path == "/cap-small.bin":
            body = BODY[:1024]
        if self.path == "/slow.bin":
            body = BODY[:24 * 1024]
        if self.path == "/rate.bin" and server.requests[0] == request:
            self.retry_after(429)
            return
        if self.path in ("/cooldown-origin.bin", "/cooldown-peer.bin"):
            server.cooldown_requests.append((self.path, request[3]))
            if self.path == "/cooldown-origin.bin" and not server.cooldown_started.is_set():
                self.retry_after(429, "2")
                server.cooldown_started.set()
                return
        if self.path == "/rate-segmented.bin" and header and not header.endswith("-"):
            with server.rate_lock:
                first_rate_failure = server.rate_at is None
                if first_rate_failure:
                    server.rate_at = time.monotonic()
            if first_rate_failure:
                self.retry_after(503)
                return
        if self.path == "/unknown-length.bin":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            if self.send_body(f"{len(body):x}\r\n".encode()) and self.send_body(body):
                self.send_body(b"\r\n0\r\n\r\n")
            return
        if (self.path in ("/unsegmented.bin", "/slow.bin", "/queued-gate.bin",
                         "/cap-cancel.bin", "/cap-small.bin") or not header or
                (self.path == "/bounded-ignored.bin" and not header.endswith("-"))):
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if self.path == "/queued-gate.bin":
                server.gate_active.set()
                server.release.wait(8)
            if self.path == "/slow.bin":
                self.send_body(body[:12 * 1024])
                time.sleep(0.25)
                body = body[12 * 1024:]
            self.send_body(body)
            if self.path == "/bounded-ignored.bin":
                server.refused.set()
            return

        first, last = header.removeprefix("bytes=").split("-", 1)
        start, end = int(first), int(last) if last else len(body) - 1
        data = body[start:end + 1]
        self.send_response(206)
        chunked = self.path == "/no-length.bin"
        if chunked:
            self.send_header("Transfer-Encoding", "chunked")
        else:
            self.send_header("Content-Length", str(len(data)))
        self.send_header("Content-Range", f"bytes {start}-{end}/{len(body)}")
        if self.path != "/no-advertisement.bin":
            self.send_header("Accept-Ranges", "bytes")
        if self.path in ("/strong-date.bin", "/recent-date.bin", "/weak-etag.bin"):
            modified = server.recent_modified if self.path == "/recent-date.bin" else server.old_modified
            self.send_header("Last-Modified", modified)
            if self.path == "/weak-etag.bin":
                self.send_header("ETag", 'W/"test-version"')
        elif self.path != "/unvalidated.bin":
            self.send_header("ETag", etag)
        self.end_headers()
        if not last and self.path in ("/no-length.bin", "/no-advertisement.bin",
                                      "/strong-date.bin", "/recent-date.bin", "/weak-etag.bin"):
            server.stolen.wait(0.4)
        if self.path == "/tarpit.bin" and len(server.requests) <= 2:
            self.serve_tarpit(data)
            return
        if self.path == "/drive-ramp.bin":
            for offset in range(0, len(data), WITHHELD):
                time.sleep(0.025)
                if not self.send_body(data[offset:offset + WITHHELD]):
                    return
            return
        if self.path == "/paced-origin.bin" or self.path.startswith("/paced-tail-"):
            start_time = time.monotonic()
            for offset in range(0, len(data), WITHHELD):
                block = data[offset:offset + WITHHELD]
                deadline = start_time + (offset + len(block)) / (4 * MIB)
                time.sleep(max(0.0, deadline - time.monotonic()))
                if not self.send_body(block):
                    return
                with server.rate_lock:
                    server.socket_bytes += len(block)
            return
        if self.path == "/withheld-tail.bin":
            if not last:
                server.tail_prefix_sent.wait(3)
            elif end == len(body) - 1:
                self.send_body(data[:-WITHHELD])
                server.tail_prefix_sent.set()
                server.release.wait(12)
                return
        if self.path == "/rate-segmented.bin":
            wait_for(lambda: server.rate_at, "no bounded request was rate limited", timeout=3)
            time.sleep(max(0.25, server.rate_at + 1.15 - time.monotonic()))
        if server.hold:
            self.send_body(data[:PREFIX])
            server.release.wait(8)
            data = data[PREFIX:]
        elif self.path == "/stall.bin" and not last:
            server.takeover.wait(5)
        elif not last and self.path == "/oversized-etag.bin" and body == BODY:
            server.oversized.wait(3)
        elif not last and self.path in ("/segmented.bin", "/bounded-ignored.bin"):
            if self.path == "/bounded-ignored.bin":
                server.refused.wait(3)
            server.stolen.wait(3)
        elif last:
            server.stolen.set()
            if start == 0:
                server.takeover.set()
        if chunked:
            if self.send_body(f"{len(data):x}\r\n".encode()) and self.send_body(data):
                self.send_body(b"\r\n0\r\n\r\n")
        else:
            self.send_body(data)

    def retry_after(self, status, seconds="1"):
        self.send_response(status)
        self.send_header("Retry-After", seconds)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def send_body(self, data):
        try:
            self.wfile.write(data)
            return True
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            return False

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, ConnectionAbortedError):
            pass

    def log_message(self, *_args):
        pass


def wait_for(predicate, message, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.03)
    raise AssertionError(message)


@contextmanager
def daemon_for(cdm, root, env, crash=False):
    if os.name == "nt":
        from test_windows_state import running_daemon
        with running_daemon(cdm, env, root / "daemon.txt",
                            expected_exit=1 if crash else 0) as daemon:
            yield daemon
        return

    from test_cli_config import wait_for_socket

    daemon = subprocess.Popen([cdm, "daemon"], stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              env={**env, "CDM_FOREGROUND": "1"})
    try:
        wait_for_socket(Path(env["XDG_RUNTIME_DIR"], "cdm.sock"), daemon)
        yield daemon
    finally:
        if daemon.poll() is None:
            daemon.terminate()
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait(timeout=5)


def command(cdm, env, *args):
    return subprocess.run([cdm, "cli", *args], env=env, check=True, text=True,
                          timeout=10, capture_output=True).stdout


def add(cdm, env, server, output, name, expected=BODY, checksum=True, options=(), url=None):
    url = url or f"http://127.0.0.1:{server.server_port}/{name}"
    args = ("--sha256", hashlib.sha256(expected).hexdigest()) if checksum else ()
    result = command(cdm, env, "add", url, str(output), *args, *options)
    match = re.search(r"\bID:?\s*(\d+)", result)
    assert match, result
    return int(match[1])


def job_state(database, job):
    with closing(sqlite3.connect(database)) as db:
        return db.execute("SELECT status FROM downloads WHERE id=?", (job,)).fetchone()[0]


def coverage(database, job):
    with closing(sqlite3.connect(database)) as db:
        return db.execute(
            "SELECT range_start, bytes_done FROM chunks WHERE download_id=? ORDER BY range_start",
            (job,),
        ).fetchall()


def setup(root):
    if os.name == "nt":
        from test_daemon_lifecycle_windows import isolated_environment
        env = isolated_environment(root)
        env["CDM_FOREGROUND"] = "1"
    else:
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        env = dict(os.environ, HOME=str(root), XDG_RUNTIME_DIR=str(runtime),
                   CDM_RUNTIME_DIR=str(runtime), CDM_STATE_HOME=str(root / "state"),
                   DOWNLOADMGR_ROOT=str(root / "downloads"),
                   CDM_CONFIG_HOME=str(root / "config"), CDM_DATA_HOME=str(root / "data"))
    env["NO_PROXY"] = "127.0.0.1"
    output = Path(env["DOWNLOADMGR_ROOT"])
    output.mkdir()
    config = Path(env["CDM_CONFIG_HOME"], "config.toml")
    config.parent.mkdir()
    database = Path(env["CDM_DATA_HOME"], "downloads.db")
    return env, output, config, database


def check_replaced_reservation(cdm, root, env, origin, output, database):
    origin.release.clear()
    with daemon_for(cdm, root, env):
        gate = add(cdm, env, origin, output, "queued-gate.bin")
        assert origin.gate_active.wait(5)
        job = add(cdm, env, origin, output, "replaced-reservation.bin")
        command(cdm, env, "pause", str(job))
        wait_for(lambda: job_state(database, job) == "PAUSED", "reservation was not paused")
        original = output / "replaced-reservation.bin"
        replacement = output / "replacement"
        replacement.write_bytes(b"keep my file")
        replacement.replace(original)
        command(cdm, env, "resume", str(job))
        origin.release.set()
        wait_for(lambda: job_state(database, gate) == "DONE", "queue gate did not finish")
        wait_for(lambda: job_state(database, job) in ("DONE", "ERROR"),
                 "replacement job did not finish")
        assert original.read_bytes() == b"keep my file"
        assert job_state(database, job) == "ERROR"


def check_drive_ramp(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_connections_per_download = 16\n"
                      "[retry]\nmax_attempts = 0\n", encoding="utf-8")
    # The absolute URL reaches the loopback proxy as-is, with no external DNS or HTTP.
    log = root / "drive-ramp.log"
    env = {**env, "CDM_LOG_FILE": str(log), "http_proxy": f"http://127.0.0.1:{origin.server_port}",
           "no_proxy": "", "NO_PROXY": ""}
    origin.requests.clear()
    with daemon_for(cdm, root, env):
        job = add(cdm, env, origin, output, "drive-ramp.bin", expected=TAIL_BODY * 2,
                  url="http://drive.usercontent.google.com/drive-ramp.bin")
        wait_for(lambda: job_state(database, job) == "DONE", "Drive ramp did not finish",
                 timeout=25)
    assert (output / "drive-ramp.bin").read_bytes() == TAIL_BODY * 2
    requests = origin.requests
    assert "peak_streams=4 " in log.read_text(encoding="utf-8"), requests
    assert len(requests) >= 4 and requests[0][1] == "bytes=0-", requests
    for previous, current in zip(requests[:3], requests[1:4]):
        assert current[2] == TAG and current[3] - previous[3] >= 1.8, requests


def check_timeout_storm(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_connections_per_download = 16\n"
                      "[timeouts]\nconnect_sec = 1\ntransfer_sec = 1\n"
                      "[retry]\nmax_attempts = 0\n", encoding="utf-8")
    origin.requests.clear()
    origin.tarpit = threading.Event()
    origin.tarpit_active = origin.tarpit_peak = 0
    with daemon_for(cdm, root, env):
        job = add(cdm, env, origin, output, "tarpit.bin", expected=TAIL_BODY)
        wait_for(lambda: job_state(database, job) == "DONE",
                 "tarpitted range did not recover on the surviving stream")
    assert (output / "tarpit.bin").read_bytes() == TAIL_BODY
    assert origin.tarpit.is_set(), origin.requests
    assert origin.tarpit_peak == 3, origin.requests
    first, second, blocked, *retries = origin.requests
    assert len(retries) == 2, origin.requests
    retry = retries[0]
    assert retries[0][4] == retries[1][4], origin.requests
    assert first[1] == "bytes=0-" and first[2] is None, origin.requests
    assert all(request[2] == TAG for request in (second, blocked, *retries)), origin.requests
    assert retry[3] - blocked[3] >= 1.2, origin.requests
    assert int(retry[1].split("=")[1].split("-")[0]) > 0, origin.requests


def check_withheld_tail(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_connections_per_download = 2\n"
                      "[timeouts]\ntransfer_sec = 1\n[retry]\nmax_attempts = 0\n",
                      encoding="utf-8")
    origin.requests.clear()
    origin.release.clear()
    with daemon_for(cdm, root, env):
        job = add(cdm, env, origin, output, "withheld-tail.bin")
        try:
            wait_for(lambda: job_state(database, job) == "ERROR",
                     "stalled tail ran beyond its retry budget", timeout=8)
            wanted = f"bytes={len(BODY) - WITHHELD}-{len(BODY) - 1}"
            attempts = [request for request in origin.requests if request[1] == wanted]
            assert 1 <= len(attempts) <= 4, origin.requests
        finally:
            origin.release.set()


def check_rate_budget(cdm, root, env, origin, output, config, database, only=None):
    if only != "global-cap":
        times = []
        for ceiling in (1, 16):
            name = f"paced-tail-{ceiling}.bin"
            config.write_text(f"[downloads]\nmax_connections_per_download = {ceiling}\n",
                              encoding="utf-8")
            origin.release.clear()
            origin.requests.clear()
            with daemon_for(cdm, root, env):
                job = add(cdm, env, origin, output, name, checksum=False,
                          options=("--limit", str(2 * MIB)))
                wait_for(lambda: origin.requests, "tail job did not start")
                command(cdm, env, "pause", str(job))
                wait_for(lambda: job_state(database, job) == "PAUSED", "tail job did not pause")
            origin.release.set()
            offset = len(TAIL_BODY) - TAIL_SIZE
            with (output / name).open("r+b") as file:
                file.truncate(len(TAIL_BODY))
            with closing(sqlite3.connect(database)) as db, db:
                db.execute("UPDATE downloads SET total_size=?,etag=?,auto_filename=0 WHERE id=?",
                           (len(TAIL_BODY), TAG, job))
                db.execute("INSERT INTO chunks VALUES (?,?,?,?)", (job, 0, offset - 1, offset))
            origin.requests.clear()
            with daemon_for(cdm, root, env):
                command(cdm, env, "resume", str(job))
                wait_for(lambda: job_state(database, job) == "DONE", "paced tail did not finish")
                assert len(origin.requests) == 1, origin.requests
                assert origin.requests[0][1] == f"bytes={offset}-{len(TAIL_BODY) - 1}"
                times.append(time.monotonic() - origin.requests[0][3])
            with (output / name).open("rb") as file:
                file.seek(offset)
                assert file.read() == TAIL_BODY[offset:]
        assert min(times) >= TAIL_SIZE / (2 * MIB) - 0.025, times
        assert times[1] < max(0.9, times[0] * 2.5), times

    if only != "tail-cap":
        config.write_text("[downloads]\nmax_connections_per_download = 4\n"
                          "[throttle]\nmax_speed_bytes_per_sec = 2097152\n", encoding="utf-8")
        origin.requests.clear()
        origin.socket_bytes = 0
        with daemon_for(cdm, root, env):
            job = add(cdm, env, origin, output, "paced-origin.bin", expected=PACED_BODY)
            wait_for(lambda: job_state(database, job) == "DONE", "globally capped job did not finish",
                     timeout=12)
            assert time.monotonic() - origin.requests[0][3] > 5.5, "global cap was exceeded"
            assert origin.socket_bytes <= len(PACED_BODY) * 1.15, origin.socket_bytes
            assert (output / "paced-origin.bin").read_bytes() == PACED_BODY


def check_cap_cancel(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_connections_per_download = 1\n"
                      "[throttle]\nmax_speed_bytes_per_sec = 4096\n", encoding="utf-8")
    origin.requests.clear()
    with daemon_for(cdm, root, env):
        first = add(cdm, env, origin, output, "cap-cancel.bin", checksum=False)
        wait_for(lambda: origin.requests, "capped job did not start")
        time.sleep(0.3)
        command(cdm, env, "pause", str(first))
        wait_for(lambda: job_state(database, first) == "PAUSED", "capped job did not pause")
        second = add(cdm, env, origin, output, "cap-small.bin", checksum=False,
                     options=("--checksum", hashlib.sha512(BODY[:1024]).hexdigest()))
        wait_for(lambda: job_state(database, second) == "DONE",
                 "cancellation left a stale reservation in the global limiter", timeout=2.5)


def check_origin_cooldown(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_concurrent = 2\n"
                      "max_connections_per_download = 2\n", encoding="utf-8")
    with daemon_for(cdm, root, env):
        first = add(cdm, env, origin, output, "cooldown-origin.bin")
        assert origin.cooldown_started.wait(5)
        second = add(cdm, env, origin, output, "cooldown-peer.bin")
        wait_for(lambda: job_state(database, first) == job_state(database, second) == "DONE",
                 "jobs did not recover from shared cooldown")
        rate_at = origin.cooldown_requests[0][1]
        peer = [when for path, when in origin.cooldown_requests if path == "/cooldown-peer.bin"]
        assert peer and min(peer) - rate_at >= 1.9, origin.cooldown_requests


def check_http(cdm, root, env, origin, output, database, only=None):
    names = ("unsegmented.bin", "unvalidated.bin", "segmented.bin", "rate.bin",
             "rate-segmented.bin", "stall.bin", "bounded-ignored.bin",
             "oversized-etag.bin", "slow.bin", "no-length.bin", "no-advertisement.bin",
             "strong-date.bin", "recent-date.bin", "weak-etag.bin")
    with daemon_for(cdm, root, env):
        for name in (only,) if only else names:
            origin.requests.clear()
            origin.stolen.clear()
            expected = (REPLACEMENT if name == "oversized-etag.bin" else
                        BODY[:24 * 1024] if name == "slow.bin" else BODY)
            options = ("--limit", "1") if name == "slow.bin" else ()
            job = add(cdm, env, origin, output, name, expected=expected,
                      checksum=name != "oversized-etag.bin", options=options)
            if name == "slow.bin":
                wait_for(lambda: origin.requests, "limited request did not start")
                command(cdm, env, "set-speed-limit", str(job), "0")
                with closing(sqlite3.connect(database)) as db:
                    assert db.execute("SELECT speed_limit_bps FROM downloads WHERE id=?",
                                      (job,)).fetchone() == (0,)
            wait_for(lambda: job_state(database, job) == "DONE",
                     f"{name} did not finish", timeout=12)
            assert (output / name).read_bytes() == expected, origin.requests
            first = origin.requests[0]
            assert first[:3] == ("GET", "bytes=0-", None), origin.requests
            if name in ("unsegmented.bin", "unvalidated.bin", "slow.bin",
                        "recent-date.bin", "weak-etag.bin"):
                assert len(origin.requests) == 1, origin.requests
            elif name == "oversized-etag.bin":
                assert origin.oversized.is_set()
                assert sum(request[2] is None for request in origin.requests) >= 2
            elif name == "bounded-ignored.bin":
                assert any(request[1] is None for request in origin.requests), origin.requests
            elif name == "rate.bin":
                assert origin.requests[1][:3] == ("GET", "bytes=0-", None), origin.requests
                assert origin.requests[1][3] - first[3] >= 0.95, origin.requests
            elif name == "rate-segmented.bin":
                admitted = [request[3] - origin.rate_at for request in origin.requests[1:]]
                assert not any(0.15 < delay < 0.95 for delay in admitted), origin.requests
                resumed = [delay for delay in admitted if delay >= 0.95]
                assert resumed and sum(delay < min(resumed) + 0.2 for delay in resumed) <= 2, origin.requests
            else:
                subsequent = origin.requests[1:]
                validator = origin.old_modified if name == "strong-date.bin" else TAG
                assert subsequent and all(request[0] == "GET" and request[2] == validator
                                          for request in subsequent), origin.requests
                if name == "stall.bin":
                    assert any(request[1].startswith("bytes=0-") for request in subsequent)
                    assert origin.takeover.is_set()
                else:
                    for _, header, _, _, _ in subsequent:
                        begin, end = map(int, header.removeprefix("bytes=").split("-"))
                        assert end - begin + 1 >= 256 * 1024, origin.requests


def check_crash(cdm, root, env, origin, output, config, database, redirect=False):
    origin.requests.clear()
    origin.release.clear()
    origin.hold = True
    name = "redirect.bin" if redirect else "crash.bin"
    destination = output / name
    with daemon_for(cdm, root, env, crash=True) as daemon:
        job = add(cdm, env, origin, output, name, checksum=not redirect)
        saved = wait_for(lambda: coverage(database, job), "no periodic SQLite checkpoint")
        assert job_state(database, job) in ("ACTIVE", "QUEUED")
        if not redirect:
            partial = output / f".cdm-{job}.cdm.part"
            assert partial.exists() and not destination.exists(), list(output.iterdir())
            stat = partial.stat()
            assert stat.st_size == len(BODY)
            if os.name == "nt":
                assert not stat.st_file_attributes & 0x200  # FILE_ATTRIBUTE_SPARSE_FILE
            with partial.open("rb") as stream:
                for start, length in saved:
                    stream.seek(start)
                    assert stream.read(length) == BODY[start:start + length]
        daemon.kill()
        daemon.wait(timeout=5)
    saved = coverage(database, job)
    origin.hold = False
    origin.release.set()
    origin.requests.clear()
    origin.changed = redirect
    config.write_text("[downloads]\nmax_connections_per_download = 1\n", encoding="utf-8")

    with daemon_for(cdm, root, env):
        wait_for(lambda: job_state(database, job) == "DONE",
                 f"{name} did not recover after a crash")
        if redirect:
            assert destination.read_bytes() == REPLACEMENT, origin.requests
            assert any(request[1] == "bytes=0-" and request[2] is None
                       for request in origin.requests)
            return

        assert destination.read_bytes() == BODY
        assert not partial.exists()
        assert os.path.samestat(stat, destination.stat()), "publication changed the file identity"
        next_byte = 0
        gaps = []
        for start, length in saved:
            if next_byte < start:
                gaps.append(f"bytes={next_byte}-{start - 1}")
            next_byte = start + length
        if next_byte < len(BODY):
            gaps.append(f"bytes={next_byte}-{len(BODY) - 1}")
        assert [request[1] for request in origin.requests] == gaps, origin.requests
        assert len(gaps) > 1 and all(request[2] == TAG for request in origin.requests)
        assert len({request[4] for request in origin.requests}) == 1, origin.requests


def expire_with_progress(cdm, env, database, job, saved):
    if os.name == "nt":
        command(cdm, env, "resume", str(job))
        return
    with socket.socket(socket.AF_UNIX) as subscription:
        subscription.settimeout(5)
        subscription.connect(str(Path(env["XDG_RUNTIME_DIR"], "cdm.sock")))
        subscription.sendall(struct.pack("=II", 0, 34))  # MSG_SUBSCRIBE_V2
        subscription.sendall(struct.pack("=II", 0, 41))  # MSG_HELLO barrier
        with subscription.makefile("rb") as events:
            assert len(events.read(2)) == 2
            command(cdm, env, "resume", str(job))
            while True:
                length, kind = struct.unpack("=II", events.read(8))
                payload = events.read(length)
                if kind != 33:
                    continue
                event_id, received, total, _, _, progress, status = struct.unpack_from(
                    "=I4xQQQQf24s", payload
                )
                if event_id == job and status.rstrip(b"\0") == b"Address expired":
                    assert received == sum(count for _, count in saved) > 0
                    assert total == len(BODY)
                    assert abs(progress - received / total) < 1e-6
                    break
    wait_for(lambda: job_state(database, job) == "ERROR", "expiry was not persisted")


def check_refresh(cdm, root, env, origin, output, config, database):
    config.write_text("[downloads]\nmax_connections_per_download = 1\n", encoding="utf-8")
    base = f"http://127.0.0.1:{origin.server_port}"
    with daemon_for(cdm, root, env):
        for code in (403, 410):
            name = f"expiring-{code}.bin"
            origin.expiry_code = 0
            origin.hold = True
            origin.release.clear()
            job = add(cdm, env, origin, output, name, checksum=False)
            wait_for(lambda: coverage(database, job), "no checkpoint before expiry")
            command(cdm, env, "pause", str(job))
            wait_for(lambda: job_state(database, job) == "PAUSED", "pause failed")
            origin.hold = False
            origin.release.set()
            saved = coverage(database, job)
            partial = output / f".cdm-{job}.cdm.part"
            contents = partial.read_bytes()
            origin.expiry_code = code
            expire_with_progress(cdm, env, database, job, saved)
            wait_for(lambda: job_state(database, job) == "ERROR", "expiry was not terminal")
            with closing(sqlite3.connect(database)) as db:
                assert "expired" in db.execute("SELECT last_error FROM downloads WHERE id=?", (job,)).fetchone()[0]
            for path in ("other-tag.bin", "cap-small.bin"):
                # The scheduler may still be joining the expired worker.
                def rejected():
                    reply = subprocess.run([cdm, "refresh", str(job), f"{base}/{path}"],
                                           env=env, capture_output=True, text=True, timeout=12)
                    return reply.returncode and "--force" in reply.stderr
                wait_for(rejected, f"{path} did not require explicit restart")
                assert coverage(database, job) == saved and partial.read_bytes() == contents
            origin.requests.clear()
            if code == 403:
                command(cdm, env, "refresh", str(job), base + "/fresh.bin", "--header", "X-Session: new")
                expected = BODY
            else:
                command(cdm, env, "refresh", str(job), base + "/cap-small.bin", "--force")
                expected = BODY[:1024]
            wait_for(lambda: job_state(database, job) == "DONE", "replacement did not finish")
            assert (output / name).read_bytes() == expected
            assert origin.requests[0][1] == "bytes=0-0", origin.requests
            if code == 403:
                start, length = saved[0]
                assert start == 0 and origin.requests[1][1] == f"bytes={length}-{len(BODY)-1}", origin.requests
            else:
                assert origin.requests[1][1] == "bytes=0-", origin.requests


def check_publication_recovery(cdm, root, env, origin, output, database):
    destination = output / "unknown-length.bin"
    with daemon_for(cdm, root, env):
        job = add(cdm, env, origin, output, destination.name)
        wait_for(lambda: job_state(database, job) == "DONE", "chunked job did not finish")
    assert destination.read_bytes() == BODY
    original = destination.stat()
    partial = output / f".cdm-{job}.cdm.part"
    assert not partial.exists()

    # Simulate a process stop after verification, on either side of the rename.
    for before_rename in (True, False):
        if before_rename:
            destination.rename(partial)
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("UPDATE downloads SET status='ACTIVE' WHERE id=?", (job,))
        origin.requests.clear()
        with daemon_for(cdm, root, env):
            wait_for(lambda: job_state(database, job) == "DONE", "publication was not recovered")
        assert not partial.exists() and os.path.samestat(original, destination.stat())
        assert destination.read_bytes() == BODY and not origin.requests


def main(cdm, only=None):
    with tempfile.TemporaryDirectory(prefix="cdm-segmented-") as home, \
         http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin) as origin:
        root = Path(home)
        env, output, config, database = setup(root)
        settings = ("[downloads]\nmax_connections_per_download = 4\nmax_concurrent = 1\n"
                    "[timeouts]\ntransfer_sec = 2\n[retry]\nmax_attempts = 0\n")
        config.write_text(settings, encoding="utf-8")
        origin.requests = []
        origin.release = threading.Event()
        origin.stolen = threading.Event()
        origin.takeover = threading.Event()
        origin.refused = threading.Event()
        origin.gate_active = threading.Event()
        origin.oversized = threading.Event()
        origin.tail_prefix_sent = threading.Event()
        origin.rate_lock = threading.Lock()
        origin.cooldown_started = threading.Event()
        origin.cooldown_requests = []
        origin.rate_at = None
        origin.socket_bytes = 0
        origin.old_modified = formatdate(time.time() - 120, usegmt=True)
        origin.recent_modified = formatdate(time.time(), usegmt=True)
        origin.hold = origin.changed = False
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        if only == "refresh":
            check_refresh(cdm, root, env, origin, output, config, database)
            return
        if only == "drive-ramp.bin":
            check_drive_ramp(cdm, root, env, origin, output, config, database)
            return
        if only == "tarpit.bin":
            check_timeout_storm(cdm, root, env, origin, output, config, database)
            return
        if only == "cap-cancel":
            check_cap_cancel(cdm, root, env, origin, output, config, database)
            return
        if only == "origin-cooldown":
            check_origin_cooldown(cdm, root, env, origin, output, config, database)
            return
        if only in ("tail-cap", "global-cap"):
            check_rate_budget(cdm, root, env, origin, output, config, database, only)
            return
        if only == "withheld-tail.bin":
            check_withheld_tail(cdm, root, env, origin, output, config, database)
            return
        if only == "reservation":
            check_replaced_reservation(cdm, root, env, origin, output, database)
            return
        if only == "crash":
            check_crash(cdm, root, env, origin, output, config, database)
            return
        if only == "publication":
            check_publication_recovery(cdm, root, env, origin, output, database)
            return
        check_http(cdm, root, env, origin, output, database, only)
        if only:
            return
        check_replaced_reservation(cdm, root, env, origin, output, database)
        check_withheld_tail(cdm, root, env, origin, output, config, database)
        check_rate_budget(cdm, root, env, origin, output, config, database)
        check_origin_cooldown(cdm, root, env, origin, output, config, database)
        check_cap_cancel(cdm, root, env, origin, output, config, database)
        check_timeout_storm(cdm, root, env, origin, output, config, database)
        check_drive_ramp(cdm, root, env, origin, output, config, database)
        config.write_text(settings, encoding="utf-8")
        check_crash(cdm, root, env, origin, output, config, database)
        config.write_text(settings, encoding="utf-8")
        check_crash(cdm, root, env, origin, output, config, database, redirect=True)
        check_publication_recovery(cdm, root, env, origin, output, database)


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()), *sys.argv[2:])
