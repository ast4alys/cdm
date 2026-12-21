# SPDX-License-Identifier: MIT
"""Exercise Windows HTTP checkpoints through the production daemon."""

from contextlib import closing
import ctypes as C
from ctypes import wintypes as W
from datetime import datetime, timedelta
import hashlib
import msvcrt
import os
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import threading

from test_daemon_lifecycle_windows import isolated_environment, win_function
from test_windows_http import (
    Origin, add, connect, http_origin, list_rows, until, update_default_queue, wait_for_state,
)
from test_windows_state import command, running_daemon, status

MIB = 1 << 20
SEGMENTED = bytes(range(256)) * (16 * MIB // 256)
ETAG = '"fixture-v1"'
PREFIX = 128 * 1024
HIGH_SIZE = (1 << 32) + MIB
TAIL = b"high offset data" * 4096
TAIL_START = HIGH_SIZE - len(TAIL)

device_io_control = win_function(
    "DeviceIoControl", W.BOOL, W.HANDLE, W.DWORD, W.LPVOID, W.DWORD,
    W.LPVOID, W.DWORD, C.POINTER(W.DWORD), W.LPVOID,
)
peek_pipe = win_function(
    "PeekNamedPipe", W.BOOL, W.HANDLE, W.LPVOID, W.DWORD,
    C.POINTER(W.DWORD), C.POINTER(W.DWORD), C.POINTER(W.DWORD),
)


class RecoveryOrigin(Origin):
    def headers_for_response(self, length, status=200, content_range=None):
        self.send_response(status)
        self.send_header("Content-Length", str(length))
        self.send_header("ETag", self.server.etag)
        if self.server.supports_ranges:
            self.send_header("Accept-Ranges", "bytes")
        if content_range:
            self.send_header("Content-Range", content_range)
        self.end_headers()

    def do_HEAD(self):
        self.headers_for_response(self.server.logical_size)

    def do_GET(self):
        header = self.headers_in_range()
        validator = self.headers.get("If-Range")
        with self.server.request_lock:
            self.server.requests.append((header, validator))
            first = len(self.server.requests) == 1
            mode = self.server.mode
            if mode == "conditional" and validator == ETAG:
                self.server.etag = '"fixture-v2"'
                self.server.body = b"\xfd" * self.server.logical_size
            body = self.server.body
            size = self.server.logical_size
        if mode == "high":
            if header != (TAIL_START, HIGH_SIZE - 1):
                self.send_error(416)
                return
            with self.server.request_lock:
                self.server.sent += len(TAIL)
                if self.server.sent > len(TAIL):
                    self.send_error(416)
                    return
            self.send_transfer(TAIL, 206, f"bytes {TAIL_START}-{HIGH_SIZE - 1}/{HIGH_SIZE}")
        elif mode == "interrupt" and first:
            self.headers_for_response(size)
            self.wfile.write(body[:PREFIX])
            self.close_connection = True
        elif header and self.server.supports_ranges and mode != "ignore":
            start, end = header
            if validator and validator != self.server.etag:
                self.send_transfer(body)
                return
            if size == 0:
                self.send_error(416)
                return
            response = memoryview(body)[start:end + 1]
            if mode == "wrong":
                self.send_transfer(b"\xff" * len(response), 206,
                                   f"bytes {start}-{end}/{size + 1}")
            else:
                self.send_transfer(response, 206, f"bytes {start}-{end}/{size}")
        else:
            self.send_transfer(body)

    def headers_in_range(self):
        header = self.headers.get("Range")
        if not header:
            return None
        start, end = header.removeprefix("bytes=").split("-", 1)
        return int(start), int(end) if end else self.server.logical_size - 1

    def send_transfer(self, data, status=200, content_range=None):
        self.headers_for_response(len(data), status, content_range)
        try:
            if not self.server.release.is_set():
                self.wfile.write(data[:PREFIX])
                if not self.server.release.wait(15):
                    return
                data = data[PREFIX:]
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass


def configure_origin(server, body=SEGMENTED, etag=ETAG, ranges=True, mode="normal", gate=False):
    with server.request_lock:
        server.body = body
        server.logical_size = HIGH_SIZE if mode == "high" else len(body)
        server.etag = etag
        server.supports_ranges = ranges
        server.mode = mode
        server.requests.clear()
        server.sent = 0
        if gate:
            server.release.clear()
        else:
            server.release.set()


def chunks(database, job):
    with closing(sqlite3.connect(database)) as db:
        return db.execute(
            "SELECT range_start, range_end, bytes_done FROM chunks "
            "WHERE download_id=? ORDER BY range_start", (job,),
        ).fetchall()


def pause_partial(executable, env, job, server):
    until(lambda: len([request for request, _ in server.requests if request]) >= 4
          and any(row[0] == job and row[2] not in ("0%", "?")
                  for row in list_rows(executable, env, "ACTIVE")),
          "segmented jobs did not make progress before pause")
    command(executable, env, "cli", "pause", job)
    wait_for_state(executable, env, job, "PAUSED")


def check_restart(executable, env, root, output, database, server, origin):
    configure_origin(server, gate=True)
    with running_daemon(executable, env, root / "before-restart.txt"):
        job = add(executable, env, origin + "/segmented.bin", output,
                  "--sha256", hashlib.sha256(SEGMENTED).hexdigest())
        pause_partial(executable, env, job, server)

    checkpoint = chunks(database, job)
    partial = output / f".cdm-{job}.cdm.part"
    original = partial.stat()
    assert original.st_size == len(SEGMENTED) and not (output / "segmented.bin").exists()
    with partial.open("rb") as stream:
        for first, _, done in checkpoint:
            stream.seek(first)
            assert stream.read(done) == SEGMENTED[first:first + done]
    expected = {last + 1 for _, last, done in checkpoint if done and last + 1 < len(SEGMENTED)}
    assert expected, checkpoint
    assert len({request[0] for request, _ in server.requests if request}) == 4
    with server.request_lock:
        server.requests.clear()
    server.release.set()

    with running_daemon(executable, env, root / "after-restart.txt"):
        command(executable, env, "cli", "resume", job)
        wait_for_state(executable, env, job, "DONE")
        assert expected <= {request[0] for request, tag in server.requests
                            if request and tag == ETAG}, server.requests
        assert hashlib.sha256((output / "segmented.bin").read_bytes()).digest() == \
            hashlib.sha256(SEGMENTED).digest()
        assert not partial.exists() and os.path.samestat(original, (output / "segmented.bin").stat())
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("SELECT id, status FROM downloads").fetchall() == [(int(job), "DONE")]
    print(f"Restart resume: SHA-256 {hashlib.sha256(SEGMENTED).hexdigest()}, "
          f"offsets {sorted(expected)}, one DONE row")


def check_origin_variants(executable, env, root, output, server, origin):
    with running_daemon(executable, env, root / "variants.txt"):
        for name, body, mode, ranges in (
            ("ignored.bin", SEGMENTED, "ignore", True),
            ("wrong.bin", SEGMENTED, "wrong", True),
            ("zero.bin", b"", "normal", False),
            ("interrupted.bin", SEGMENTED[:2 * MIB], "interrupt", False),
        ):
            configure_origin(server, body=body, mode=mode, ranges=ranges)
            job = add(executable, env, f"{origin}/{name}", output)
            wait_for_state(executable, env, job, "DONE")
            assert (output / name).read_bytes() == body
            requests = [request for request, _ in server.requests]
            if mode == "ignore":
                assert requests == [(0, len(body) - 1)], requests
            if mode == "wrong":
                assert requests == [(0, len(body) - 1), None], requests
            if mode == "interrupt":
                assert requests == [(0, len(body) - 1)] * 2, requests

        for name, detected_on in (("head-change.bin", "HEAD"), ("get-change.bin", "GET")):
            configure_origin(server, gate=True)
            job = add(executable, env, f"{origin}/{name}", output)
            pause_partial(executable, env, job, server)
            if detected_on == "HEAD":
                changed = b"\xfe" * len(SEGMENTED)
                configure_origin(server, body=changed, etag='"fixture-v2"')
            else:
                changed = b"\xfd" * len(SEGMENTED)
                configure_origin(server, mode="conditional")
            command(executable, env, "cli", "resume", job)
            wait_for_state(executable, env, job, "DONE")
            assert (output / name).read_bytes() == changed
            assert any(request and request[0] == 0 and validator is None
                       for request, validator in server.requests)
            assert any(validator == ETAG for _, validator in server.requests)


def check_seeded_resume(executable, env, root, output, database, server, origin):
    names = ("high.bin", "shortened.bin", "replacement.bin")
    later = datetime.now() + timedelta(minutes=5)
    start = later.strftime("%H:%M").encode("ascii")
    stop = (later + timedelta(minutes=1)).strftime("%H:%M").encode("ascii")
    with running_daemon(executable, env, root / "reserve.txt"):
        assert update_default_queue(executable, env, start, stop) == b"\0"
        jobs = [add(executable, env, f"{origin}/{name}", output) for name in names]
    high, shortened, replaced = (output / name for name in names)
    with high.open("r+b") as file:
        returned = W.DWORD()
        assert device_io_control(msvcrt.get_osfhandle(file.fileno()), 0x900C4,
                                 None, 0, None, 0, C.byref(returned), None)  # FSCTL_SET_SPARSE
        file.truncate(HIGH_SIZE)
    shortened.write_bytes(b"\xff" * PREFIX)
    replaced.rename(output / "original-replacement.bin")
    replaced.write_bytes(b"preserve this replacement")

    with closing(sqlite3.connect(database)) as db, db:
        for job, size in zip(jobs, (HIGH_SIZE, len(SEGMENTED), len(SEGMENTED))):
            db.execute("UPDATE downloads SET status='PAUSED', total_size=?, etag=?, "
                       "auto_filename=0 WHERE id=?", (size, ETAG, job))
        db.executemany("INSERT INTO chunks VALUES (?, ?, ?, ?)",
                       [(jobs[0], 0, TAIL_START - 1, TAIL_START),
                        (jobs[0], TAIL_START, HIGH_SIZE - 1, 0),
                        (jobs[1], 0, len(SEGMENTED) - 1, PREFIX * 2),
                        (jobs[2], 0, len(SEGMENTED) - 1, PREFIX)])

    with running_daemon(executable, env, root / "seeded-resume.txt"):
        assert update_default_queue(executable, env) == b"\0"
        configure_origin(server, mode="high")
        command(executable, env, "cli", "resume", jobs[0])
        try:
            # The sparse-file write must be flushed before the daemon reports DONE.
            wait_for_state(executable, env, jobs[0], "DONE", timeout=30)
        except AssertionError:
            with server.request_lock:
                requests, sent = server.requests.copy(), server.sent
            print(f"Sparse resume failed: requests={requests}, bytes offered={sent}",
                  file=sys.stderr)
            raise
        assert server.requests == [((TAIL_START, HIGH_SIZE - 1), ETAG)], server.requests
        assert server.sent == len(TAIL) and high.stat().st_size == HIGH_SIZE
        with high.open("rb") as file:
            file.seek(TAIL_START)
            assert file.read() == TAIL
            file.seek(TAIL_START & 0xffffffff)
            assert file.read(len(TAIL)) == b"\0" * len(TAIL)
        print(f"Sparse resume: offset {TAIL_START}, {len(TAIL)} bytes, logical size {HIGH_SIZE}")

        configure_origin(server)
        command(executable, env, "cli", "resume", jobs[1])
        wait_for_state(executable, env, jobs[1], "DONE")
        assert (output / names[1]).read_bytes() == SEGMENTED
        first, validator = server.requests[0]
        assert first and first[0] == 0 and validator is None, server.requests
        assert all(validator == ETAG for _, validator in server.requests[1:]), server.requests

        configure_origin(server)
        command(executable, env, "cli", "resume", jobs[2])
        wait_for_state(executable, env, jobs[2], "ERROR")
        assert replaced.read_bytes() == b"preserve this replacement"
        assert not server.requests


def status_events(pipe, job, buffer, events, terminal="Error"):
    available = W.DWORD()
    assert peek_pipe(msvcrt.get_osfhandle(pipe.fileno()), None, 0,
                     None, C.byref(available), None)
    if available.value:
        buffer.extend(pipe.read(available.value))
    while len(buffer) >= 8:
        length, message = struct.unpack_from("<II", buffer)
        if len(buffer) < length + 8:
            break
        if message == 6:  # MSG_STATUS_EVENT
            assert length >= 12
            download, _, text_size = struct.unpack_from("<IfI", buffer, 8)
            assert text_size == length - 12
            if download == int(job):
                events.append(buffer[20:8 + length].decode("ascii"))
        del buffer[:8 + length]
    return terminal in events


def check_disk_full(executable, env, root, output, database, server, origin):
    for stage in ("ALLOCATE", "WRITE"):
        configure_origin(server, body=SEGMENTED[:2 * MIB], ranges=False)
        failing_env = {**env, f"CDM_TEST_DISK_FULL_{stage}": "1"}
        with running_daemon(executable, failing_env, root / f"disk-{stage}.txt") as daemon:
            with connect(executable, failing_env) as pipe:
                assert pipe.write(struct.pack("<II", 0, 8)) == 8  # MSG_SUBSCRIBE
                job = add(executable, failing_env, f"{origin}/disk-{stage}.bin", output)
                wait_for_state(executable, failing_env, job, "ERROR")
                buffer, events = bytearray(), []
                until(lambda: status_events(pipe, job, buffer, events),
                      f"no disk-full failure event: {stage}")
                assert "Done" not in events and events.count("Retrying") == 1, events
            assert f"Daemon: running (pid {daemon.pid})" in status(executable, failing_env)
            assert len(server.requests) == 2, server.requests

        with closing(sqlite3.connect(database)) as db:
            assert db.execute("SELECT status,last_error FROM downloads WHERE id=?",
                              (job,)).fetchone() == ("ERROR", "Insufficient disk space")
        assert not chunks(database, job), "non-Range offsets cannot be resumed"
        assert not (output / f"disk-{stage}.bin").exists()
        if stage == "WRITE":
            with (output / f".cdm-{job}.cdm.part").open("rb") as partial:
                assert partial.read(4096) == SEGMENTED[:4096]


def main():
    executable = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="cdm recovery \u6d4b ", dir=executable.parent) as name:
        root = Path(name)
        output = root / "downloads"
        output.mkdir()
        env = isolated_environment(root)
        env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1")
        config = Path(env["CDM_CONFIG_HOME"])
        config.mkdir()
        (config / "config.toml").write_text(
            "[downloads]\nmax_connections_per_download = 4\n"
            "[retry]\nmax_attempts = 1\n", encoding="utf-8",
        )
        database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
        with http_origin(RecoveryOrigin) as (server, origin):
            server.requests = []
            server.request_lock = threading.Lock()
            check_restart(executable, env, root, output, database, server, origin)
            check_origin_variants(executable, env, root, output, server, origin)
            check_seeded_resume(executable, env, root, output, database, server, origin)
            check_disk_full(executable, env, root, output, database, server, origin)


if __name__ == "__main__":
    main()
