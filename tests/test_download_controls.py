#!/usr/bin/env python3
"""Control a transfer while its HTTP response is stalled after the first bytes."""

import http.server
import os
from pathlib import Path
import pty
import queue
import re
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time

from test_browser_end_to_end import read_exact
from test_cli_config import wait_for_socket


def main(cdm: str) -> None:
    ranges = queue.Queue()
    release = threading.Event()
    size = 512 * 1024

    class StallingHandler(http.server.BaseHTTPRequestHandler):
        def do_HEAD(self):
            self.send_response(200)
            self.send_header("Content-Length", str(size))
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("ETag", '"fixture"')
            self.end_headers()

        def do_GET(self):
            first, last = self.headers["Range"].removeprefix("bytes=").split("-", 1)
            start, end = int(first), int(last) if last else size - 1
            self.send_response(206)
            self.send_header("Content-Length", str(end - start + 1))
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("ETag", '"fixture"')
            self.end_headers()
            self.wfile.write(b"a" * 8192)
            ranges.put(start)
            release.wait()

        def log_message(self, *_args):
            pass

    with tempfile.TemporaryDirectory(prefix="cdm-controls-") as root, \
            http.server.ThreadingHTTPServer(("127.0.0.1", 0), StallingHandler) as origin:
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        runtime = Path(root) / "runtime"
        runtime.mkdir(mode=0o700)
        env = dict(os.environ, HOME=root, XDG_RUNTIME_DIR=str(runtime), DOWNLOADMGR_ROOT=root)
        master, slave = pty.openpty()
        daemon = subprocess.Popen([cdm, "daemon"], stdin=slave, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, env=env)
        os.close(slave)
        try:
            socket_path = runtime / "cdm.sock"
            wait_for_socket(socket_path, daemon)
            with socket.socket(socket.AF_UNIX) as commands, socket.socket(socket.AF_UNIX) as events:
                commands.connect(str(socket_path))
                events.connect(str(socket_path))
                events.sendall(struct.pack("=IIII", 0, 8, 0, 41))  # SUBSCRIBE then HELLO
                read_exact(events.fileno(), 2, time.monotonic() + 2)

                url = f"http://127.0.0.1:{origin.server_port}/stall.bin"
                added = subprocess.run([cdm, "cli", "add", url, root], env=env, text=True,
                                       capture_output=True, check=True, timeout=10)
                download = int(re.search(r"Download added \(ID: (\d+)", added.stdout).group(1))
                assert ranges.get(timeout=5) == 0

                def wait_status(status: bytes, deadline: float, positive_progress=False):
                    while True:
                        length, kind = struct.unpack("=II", read_exact(events.fileno(), 8, deadline))
                        payload = read_exact(events.fileno(), length, deadline)
                        if kind == 6:
                            row, progress, text_len = struct.unpack_from("=IfI", payload)
                            if (row == download and payload[12:12 + text_len] == status
                                    and (not positive_progress or progress > 0)):
                                return

                def command(kind: int, deadline: float):
                    commands.sendall(struct.pack("=III", 4, kind, download))
                    assert read_exact(commands.fileno(), 1, deadline) == b"\0"

                wait_status(b"Downloading", time.monotonic() + 5, positive_progress=True)
                start = time.monotonic()
                command(2, start + 1)
                wait_status(b"Paused", start + 1)
                print(f"Pause confirmed in {(time.monotonic() - start) * 1000:.0f} ms", flush=True)

                start = time.monotonic()
                command(3, start + 1)
                wait_status(b"QUEUED", start + 1)
                assert ranges.get(timeout=2) > 0, "resume should request the remaining range"
                print(f"Resumed HTTP request in {(time.monotonic() - start) * 1000:.0f} ms", flush=True)

                start = time.monotonic()
                command(4, start + 1)
                wait_status(b"Canceled", start + 1)
                print(f"Cancel confirmed in {(time.monotonic() - start) * 1000:.0f} ms", flush=True)
                assert not (Path(root) / "stall.bin").exists()

                # A second job consumes its quota on the first 8192 bytes.
                metered = subprocess.check_output(
                    [cdm, "queue", "add", "Metered", "--hourly-quota", "0.008192MB"],
                    env=env, text=True).strip()
                added = subprocess.check_output(
                    [cdm, "cli", "add", url.replace("stall.bin", "metered.bin"),
                     root, "--queue", metered], env=env, text=True)
                download = int(re.search(r"Download added \(ID: (\d+)", added).group(1))
                assert ranges.get(timeout=5) == 0
                wait_status(b"Paused", time.monotonic() + 5)

            daemon.terminate()
            daemon.wait(timeout=5)
            db_path = Path(root) / ".local/share/cdm/downloads.db"
            with sqlite3.connect(db_path) as db:
                assert db.execute("SELECT SUM(bytes) FROM queue_usage WHERE queue_id=?",
                                  (metered,)).fetchone() == (8192,)
                assert db.execute("SELECT status,schedule_paused FROM downloads WHERE id=?",
                                  (download,)).fetchone() == ("PAUSED", 1)
            os.close(master)
            master, slave = pty.openpty()
            daemon = subprocess.Popen([cdm, "daemon"], stdin=slave, stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL, env=env)
            os.close(slave)
            wait_for_socket(socket_path, daemon)
            try:
                unexpected = ranges.get(timeout=0.6)
            except queue.Empty:
                pass
            else:
                raise AssertionError(f"metered download resumed early at {unexpected}")
            subprocess.run([cdm, "queue", "set", metered, "--hourly-quota", "0"],
                           env=env, check=True, timeout=5)
            assert ranges.get(timeout=5) == 8192, "quota release should resume saved range"
        finally:
            release.set()
            daemon.terminate()
            try:
                daemon.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=5)
            os.close(master)
            origin.shutdown()


if __name__ == "__main__":
    main(sys.argv[1])
