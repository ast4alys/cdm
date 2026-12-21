# SPDX-License-Identifier: MIT
"""Exercise HTTP jobs through the Windows daemon and CLI."""

from contextlib import closing, contextmanager
from datetime import datetime, timedelta
import errno
import hashlib
import json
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
        self.send_body_headers()

    def do_GET(self):
        if self.path == "/second.bin":
            self.server.second_request.set()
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



class MediaOrigin(BaseHTTPRequestHandler):
    def respond(self, head):
        path = self.path.split("?", 1)[0]
        prefix, name = path.rsplit("/", 1)
        if name.lower().endswith(".m3u8"):
            data = (b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n"
                    b"#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n")
        elif name.lower().endswith(".mpd"):
            data = (b'<MPD><Period><AdaptationSet contentType="video">'
                    b'<Representation bandwidth="100"><SegmentList>'
                    b'<SegmentURL media="video.mp4"/>'
                    b'</SegmentList></Representation></AdaptationSet>'
                    b'<AdaptationSet contentType="audio"><Representation bandwidth="20">'
                    b'<SegmentList><SegmentURL media="audio.m4a"/></SegmentList>'
                    b'</Representation></AdaptationSet></Period></MPD>')
        else:
            data = f"{prefix}/{name}".encode()
        validator = '"' + hashlib.sha256(data).hexdigest() + '"'
        if not head:
            not_modified = self.headers.get("If-None-Match") == validator
            with self.server.count_mutex:
                self.server.counts[path] = self.server.counts.get(path, 0) + 1
                if not_modified:
                    self.server.not_modified.append(path)
            if not_modified:
                self.send_response(304)
                self.end_headers()
                return
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("ETag", validator)
        self.end_headers()
        if head:
            return
        if name == "b.ts" and prefix != "/offer":
            if prefix in {"/pause", "/cancel", "/first"}:
                self.server.first_request.set()
            else:
                self.server.second_request.set()
            if not self.server.release.wait(12):
                return
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def do_HEAD(self):
        self.respond(True)

    def do_GET(self):
        self.respond(False)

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


def exchange(pipe, kind, payload, size):
    wire = struct.pack("<II", len(payload), kind) + payload
    assert pipe.write(wire) == len(wire)
    reply = bytearray()
    while len(reply) < size:
        part = pipe.read(size - len(reply))
        assert part, (kind, len(reply))
        reply.extend(part)
    return reply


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


def update_default_queue(executable, env, start=b"", stop=b"", action=b"none", maximum=1,
                         action_arg=b""):
    # Queue and MsgHeader from download_record.h and ipc_protocol.h (Win64 ABI).
    queue = struct.pack("<I128sii6s6s16s512sq", 1, b"Default", 0, maximum,
                        start, stop, action, action_arg, 0)
    with connect(executable, env) as pipe:
        return exchange(pipe, 47, queue, 1)  # MSG_QUEUE_UPDATE


def remove_download(executable, env, download_id, delete_file):
    payload = struct.pack("<IB", int(download_id), delete_file)

    def remove_after_worker_exits():
        with connect(executable, env) as pipe:
            result = exchange(pipe, 44, payload, 1)  # MSG_REMOVE_DOWNLOAD
        return result if result != b"\x02" else None

    # DONE can be visible while the scheduler still owns the worker.
    return until(remove_after_worker_exits, f"remove rejected for completed job {download_id}")


def check_remove_download(executable, env, origin, destinations):
    for name, delete_file, missing in (
        ("delete-file.bin", True, False),
        ("already-missing.bin", True, True),
        ("keep-file.bin", False, False),
    ):
        job = add(executable, env, f"{origin}/{name}", destinations)
        wait_for_state(executable, env, job, "DONE")
        path = destinations / name
        assert path.read_bytes() == BODY
        if missing:
            path.unlink()
        elif delete_file:
            # A file opened without delete sharing must leave the row intact.
            with path.open("rb") as locked:
                assert remove_download(executable, env, job, True) == b"\x03"
                assert locked.read() == BODY
            assert any(row[0] == job for row in list_rows(executable, env, "DONE"))
        result = remove_download(executable, env, job, delete_file)
        assert result == b"\0", (name, result)
        assert all(row[0] != job for row in list_rows(executable, env))
        if delete_file:
            assert not path.exists()
        else:
            assert path.read_bytes() == BODY


def check_scheduler(executable, env, server, origin, destinations):
    later = datetime.now() + timedelta(minutes=5)
    start = later.strftime("%H:%M").encode("ascii")
    stop = (later + timedelta(minutes=1)).strftime("%H:%M").encode("ascii")
    assert update_default_queue(executable, env, start, stop) == b"\0"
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
        (80, "legacy-hls", 1, 0, "Cannot verify ownership of the partial file"),
        (81, "legacy-dash", 2, 0, "Cannot verify ownership of the partial file"),
        (82, "legacy-video", 3, 0, "Cannot verify ownership of the partial file"),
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
        actual = rows.fetchall()
        assert actual == [(row[0], row[-1]) for row in fixtures], actual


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
        with http_origin(MediaOrigin) as (server, origin):
            check_media_admission(executable, env, root, destinations, server, origin)


def check_http_jobs(executable, env, root, destinations, server, origin, sentinel):
    with running_daemon(executable, env, root / "daemon.txt") as daemon:
        download_id = add(executable, env, origin + "/sample.bin", destinations,
                          "--sha256", hashlib.sha256(BODY).hexdigest())
        wait_for_state(executable, env, download_id, "DONE")
        assert sentinel.read_bytes() == b"keep me"
        assert (destinations / "sample(1).bin").read_bytes() == BODY
        check_remove_download(executable, env, origin, destinations)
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
        check_scheduler(executable, env, server, origin, destinations)
        check_pause_resume(executable, env, server, origin, destinations)
        retry = add(executable, env, origin + "/retry.bin", destinations)
        wait_for_state(executable, env, retry, "DONE")
        assert server.retry_requested.is_set()
        assert (destinations / "retry.bin").read_bytes() == BODY
        check_bandwidth(executable, env, origin, destinations)
        assert f"Daemon: running (pid {daemon.pid})" in status(executable, env)


def media_digest(prefix):
    return hashlib.sha256(f"/{prefix}/a.ts/{prefix}/b.ts".encode()).hexdigest()


def check_media_admission(executable, env, root, destinations, server, origin):
    server.counts = {}
    server.not_modified = []
    server.count_mutex = threading.Lock()
    env = {**env, "PATH": str(root / "missing-tool")}
    with running_daemon(executable, env, root / "adaptive-daemon.txt"):
        command(executable, env, "config", "set", "downloads.max_connections_per_download", "1")
        assert update_default_queue(executable, env, maximum=2) == b"\0"
        first = add(executable, env, origin + "/first/same.M3U8?fixture=1",
                    destinations, "--sha256", media_digest("first"))
        second = add(executable, env, origin + "/second/same.M3U8",
                     destinations, "--sha256", media_digest("second"))
        assert first != second
        assert server.first_request.wait(5) and server.second_request.wait(5)
        assert {first, second} <= {row[0] for row in list_rows(executable, env, "ACTIVE")}
        server.release.set()
        wait_for_state(executable, env, first, "DONE")
        wait_for_state(executable, env, second, "DONE")
        assert hashlib.sha256((destinations / "same.M3U8").read_bytes()).hexdigest() == media_digest("first")
        assert hashlib.sha256((destinations / "same(1).M3U8").read_bytes()).hexdigest() == media_digest("second")

        for action, state in (("pause", "PAUSED"), ("cancel", "CANCELED")):
            server.first_request.clear()
            server.release.clear()
            job = add(executable, env, f"{origin}/{action}/{action}.m3u8",
                      destinations, "--sha256", media_digest(action))
            assert server.first_request.wait(5), f"{action} fixture never started segment GET"
            command(executable, env, "cli", action, job)
            wait_for_state(executable, env, job, state)
            if action == "pause":
                assert any(destinations.glob(f".cdm-media-{job}-*/hls.hlsstate"))
                server.release.set()
                command(executable, env, "cli", "resume", job)
                wait_for_state(executable, env, job, "DONE")
                assert server.counts["/pause/a.ts"] == 2, server.counts
                assert server.counts["/pause/b.ts"] == 2, server.counts
                assert server.not_modified == ["/pause/a.ts"], server.not_modified
                assert hashlib.sha256((destinations / "pause.m3u8").read_bytes()).hexdigest() == media_digest(action)
            else:
                assert not (destinations / "cancel.m3u8").exists()
            assert not any(destinations.glob(f".cdm-media-{job}-*"))

        # The v3 adaptive offer and confirmation use the same owned reservation path.
        offer = {"kind": "hls", "request_id": "adaptive-fixture",
                 "url": origin + "/offer/master.m3u8", "filename": "offer.ts",
                 "cookie": "fixture=1"}
        with connect(executable, env) as pipe:
            # Read the complete Win64 IpcBrowserOffer before closing the pipe.
            reply = exchange(pipe, 80, json.dumps(offer).encode(), 4888)
            offer_id = struct.unpack_from("<I", reply)[0]
            assert offer_id
        with connect(executable, env) as pipe:
            payload = json.dumps({"offer_id": offer_id,
                                  "dest_path": str(destinations / "offer.ts")}).encode()
            result, job = struct.unpack("<II", exchange(pipe, 81, payload, 8))
            assert result == 0 and job
        wait_for_state(executable, env, str(job), "DONE")
        database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
        with closing(sqlite3.connect(database)) as db:
            path, kind, cookie = db.execute(
                "SELECT dest_path, media_kind, cookie FROM downloads WHERE id=?", (job,)
            ).fetchone()
        assert kind == 1 and cookie == ""
        assert hashlib.sha256(Path(path).read_bytes()).hexdigest() == media_digest("offer")

        dash = add(executable, env, origin + "/dash/stream.MPD", destinations)
        wait_for_state(executable, env, dash, "DONE")
        with closing(sqlite3.connect(database)) as db:
            primary, companion, kind = db.execute(
                "SELECT dest_path, companion_path, media_kind FROM downloads WHERE id=?",
                (dash,),
            ).fetchone()
        assert kind == 2
        assert Path(primary).read_bytes() == b"/dash/video.mp4"
        assert Path(companion).read_bytes() == b"/dash/audio.m4a"
        assert remove_download(executable, env, dash, True) == b"\0"
        assert not Path(primary).exists() and not Path(companion).exists()
        assert all(row[0] != dash for row in list_rows(executable, env))


if __name__ == "__main__":
    main()
