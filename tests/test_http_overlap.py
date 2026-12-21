#!/usr/bin/env python3
"""Measure a small HTTP job competing with a large segmented transfer."""

import argparse
from collections import deque
import hashlib
import http.server
from pathlib import Path
import select
import socket
import tempfile
import threading
import time

from test_http_segmented import add, coverage, daemon_for, job_state, setup, wait_for


MIB = 1024 * 1024
CHUNK = 32 * 1024
LARGE = hashlib.shake_128(b"overlap fixture").digest(48 * MIB)
SMALL = LARGE[:256 * 1024]
BULK = LARGE * 2
SHARED_SMALL = LARGE[:17 * MIB]


class OverlapServer(http.server.ThreadingHTTPServer):
    # Isolate the modeled 16-stream limit from the platform's TCP accept queue.
    request_queue_size = 32


class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        large = self.path == "/large.bin"
        body = LARGE if large else SMALL
        first, last = 0, len(body) - 1
        header = self.headers.get("Range")
        if header and large:
            start, end = header.removeprefix("bytes=").split("-")
            first = int(start)
            last = int(end) if end else last

        server = self.server
        if not server.slots.acquire(timeout=10):
            self.send_error(503)
            return
        try:
            admitted = time.monotonic()
            with server.lock:
                server.live += 1
                if large:
                    server.large_requests += 1
                    if server.live == 16:
                        server.saturated.set()
                elif server.small_started is None:
                    server.small_started = admitted
            self.send_response(206 if large and header else 200)
            self.send_header("Content-Length", str(last - first + 1))
            if large and header:
                self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
                self.send_header("ETag", '"overlap-v1"')
            self.end_headers()
            for offset in range(first, last + 1, CHUNK):
                data = body[offset:min(offset + CHUNK, last + 1)]
                due = admitted + (offset - first + len(data)) / MIB
                time.sleep(max(0, due - time.monotonic()))
                self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass
        finally:
            with server.lock:
                server.live -= 1
            server.slots.release()

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, ConnectionAbortedError):
            pass

    def log_message(self, *_args):
        pass


def main(cdm, measure_only):
    with tempfile.TemporaryDirectory(prefix="cdm-http-overlap-") as temp, \
         OverlapServer(("127.0.0.1", 0), Origin) as origin:
        root = Path(temp)
        env, output, config, database = setup(root)
        config.write_text("[downloads]\nmax_concurrent = 3\n"
                          "max_connections_per_download = 16\n"
                          "[retry]\nmax_attempts = 0\n", encoding="utf-8")
        origin.slots = threading.BoundedSemaphore(16)
        origin.lock = threading.Lock()
        origin.saturated = threading.Event()
        origin.live = origin.large_requests = 0
        origin.small_started = None
        server_thread = threading.Thread(target=origin.serve_forever, daemon=True)
        server_thread.start()
        try:
            with daemon_for(cdm, root, env):
                begin = time.monotonic()
                large = add(cdm, env, origin, output, "large.bin", expected=LARGE)
                assert origin.saturated.wait(5), "large job did not borrow all 16 slots"
                small_added = time.monotonic()
                small = add(cdm, env, origin, output, "small.bin", expected=SMALL)
                wait_for(lambda: job_state(database, small) == "DONE",
                         "small job never finished")
                small_elapsed = time.monotonic() - small_added
                wait_for(lambda: job_state(database, large) == "DONE",
                         "large job never finished")
                large_elapsed = time.monotonic() - begin
                assert (output / "small.bin").read_bytes() == SMALL
                assert (output / "large.bin").read_bytes() == LARGE
                print(f"Small admission {origin.small_started - small_added:.3f}s, "
                      f"small done {small_elapsed:.3f}s, large done {large_elapsed:.3f}s, "
                      f"large GETs {origin.large_requests}", flush=True)
                if not measure_only:
                    assert small_elapsed < 1.65, "small job waited behind the large job's connections"
                    assert origin.large_requests <= 20, "unused slots triggered unnecessary restarts"
                    log_dir = Path(env.get("CDM_STATE_HOME", root / ".local/state/cdm"))
                    log = (log_dir / "daemon.log").read_text(encoding="utf-8")
                    for job in (large, small):
                        assert any(f"[download={job}]" in line and "streams=" in line and
                                   "MiB/s" in line and "fairness=" in line and "cooldown=" in line
                                   for line in log.splitlines()), f"missing overlap telemetry for {job}"
        finally:
            origin.shutdown()
            server_thread.join(5)


class PacedLink:
    """Serve writable TCP flows in FIFO order from a shared byte budget."""

    def __init__(self, bytes_per_second):
        self.rate = bytes_per_second
        self.ready = threading.Condition()
        self.turns = deque()

    def send(self, sock, data):
        data = memoryview(data)
        while data:
            if not select.select([], [sock], [], 3)[1]:
                raise TimeoutError("flow stopped accepting data")
            turn = object()
            with self.ready:
                self.turns.append(turn)
                self.ready.wait_for(lambda: self.turns[0] is turn)
            try:
                try:
                    sent = sock.send(data)
                except BlockingIOError:
                    continue
                if not sent:
                    raise ConnectionResetError
                data = data[sent:]
                time.sleep(sent / self.rate)
            finally:
                with self.ready:
                    self.turns.popleft()
                    self.ready.notify_all()


class SharedOrigin(Origin):
    def do_GET(self):
        server = self.server
        large = self.path == "/bulk.bin"
        body = BULK if large else SHARED_SMALL
        header = self.headers.get("Range")
        first, last = 0, len(body) - 1
        if header:
            start, end = header.removeprefix("bytes=").split("-")
            first = int(start)
            last = int(end) if end else last
        self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, CHUNK)
        self.send_response(206 if header else 200)
        self.send_header("Content-Length", str(last - first + 1))
        self.send_header("ETag", '"shared-link-v1"')
        self.send_header("Connection", "close")
        if header:
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
        try:
            self.end_headers()
            self.connection.setblocking(False)
            for offset in range(first, last + 1, CHUNK):
                end = min(offset + CHUNK, last + 1)
                server.link.send(self.connection, body[offset:end])
                if not large and last == len(body) - 1 and end > len(body) - MIB:
                    with server.lock:
                        if end > server.tail_offset:
                            server.tail_offset = end
                            server.tail_times.append(time.monotonic())
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, TimeoutError):
            pass


def shared_link(cdm, measure_only):
    with tempfile.TemporaryDirectory(prefix="cdm-http-shared-") as temp, \
         OverlapServer(("127.0.0.1", 0), SharedOrigin) as origin:
        root = Path(temp)
        env, output, config, database = setup(root)
        config.write_text("[downloads]\nmax_concurrent = 2\n"
                          "max_connections_per_download = 16\n"
                          "[retry]\nmax_attempts = 0\n", encoding="utf-8")
        origin.link = PacedLink(12 * MIB)
        origin.lock = threading.Lock()
        origin.tail_offset = 0
        origin.tail_times = []
        server_thread = threading.Thread(target=origin.serve_forever, daemon=True)
        server_thread.start()
        try:
            with daemon_for(cdm, root, env):
                started = time.monotonic()
                solo = add(cdm, env, origin, output, "standalone.bin", expected=SHARED_SMALL)
                wait_for(lambda: job_state(database, solo) == "DONE", "standalone job did not finish")
                solo_elapsed = time.monotonic() - started

                with origin.lock:
                    origin.tail_times.clear()
                    origin.tail_offset = 0
                bulk_started = time.monotonic()
                bulk = add(cdm, env, origin, output, "bulk.bin", expected=BULK)
                wait_for(lambda: len(coverage(database, bulk)) > 0,
                         "bulk job never delivered its first checkpoint")
                started = time.monotonic()
                small = add(cdm, env, origin, output, "small-ranges.bin", expected=SHARED_SMALL)
                small_done = None
                bulk_done = None
                deadline = bulk_started + 25
                while (small_done is None or bulk_done is None) and time.monotonic() < deadline:
                    if small_done is None and job_state(database, small) == "DONE":
                        small_done = time.monotonic()
                    if bulk_done is None and job_state(database, bulk) == "DONE":
                        bulk_done = time.monotonic()
                    time.sleep(0.025)
                assert small_done is not None and bulk_done is not None, "overlap jobs did not finish"
                assert (output / "small-ranges.bin").read_bytes() == SHARED_SMALL
                assert (output / "bulk.bin").read_bytes() == BULK
                with origin.lock:
                    tail = origin.tail_times[:]
                    assert origin.tail_offset == len(SHARED_SMALL) and len(tail) > 16, tail
                tail_gap = max(end - start for start, end in zip(tail, tail[1:]))
                small_elapsed = small_done - started
                print(f"Shared link: standalone small {solo_elapsed:.3f}s, "
                      f"overlap small {small_elapsed:.3f}s, overlap large {bulk_done - bulk_started:.3f}s, "
                      f"max final MiB send gap {tail_gap:.3f}s", flush=True)
                if not measure_only:
                    assert small_done < bulk_done, "small job waited for bulk completion"
                    assert small_elapsed < solo_elapsed * 2.4, "small job lost too much throughput during overlap"
                    assert tail_gap < 0.25, "small job stalled in its final MiB"
        finally:
            origin.shutdown()
            server_thread.join(5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cdm")
    parser.add_argument("--measure-only", action="store_true")
    parser.add_argument("--shared-only", action="store_true")
    args = parser.parse_args()
    cdm = str(Path(args.cdm).resolve())
    shared_link(cdm, args.measure_only)
    if not args.shared_only:
        main(cdm, args.measure_only)
