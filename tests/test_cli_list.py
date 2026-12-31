#!/usr/bin/env python3
"""Exercise paged CLI history and recorded total size against a local daemon."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import pty
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time


class DocumentHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        payload = b"Category test contents"
        self.send_response(200)
        self.send_header("Content-Type", "application/pdf")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, *args):
        pass


def check_categories(cdm, env, root, database):
    explicit = root / "explicit"
    explicit.mkdir()
    with ThreadingHTTPServer(("127.0.0.1", 0), DocumentHandler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            for name, folder, category, target in [
                ("attachment", [], "Documents", root / "Papers" / "attachment"),
                ("clip.MP4", [str(explicit)], "Videos", explicit / "clip.MP4"),
            ]:
                url = f"http://127.0.0.1:{server.server_port}/{name}"
                result = subprocess.run([cdm, "cli", "add", url, *folder], env=env,
                                        capture_output=True, text=True, timeout=10)
                assert result.returncode == 0, result
                deadline = time.monotonic() + 10
                with sqlite3.connect(database) as db:
                    while time.monotonic() < deadline:
                        row = db.execute(
                            "SELECT d.status,d.dest_path,c.name FROM downloads d "
                            "JOIN categories c ON c.id=d.category_id WHERE d.url=?", (url,),
                        ).fetchone()
                        if row and row[0] == "DONE":
                            break
                        time.sleep(0.05)
                assert row == ("DONE", str(target), category), row
                assert target.read_bytes() == b"Category test contents"
        finally:
            server.shutdown()
            thread.join()


def main(cdm: str) -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-cli-list-") as temporary:
        root = Path(temporary)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        env = dict(os.environ, HOME=temporary, XDG_RUNTIME_DIR=str(runtime),
                   DOWNLOADMGR_ROOT=temporary)
        config = root / ".local/share/cdm/config.toml"
        config.parent.mkdir(parents=True)
        config.write_text(f'[downloads]\ndefault_directory = "{root}"\n'
                          '[categories]\nauto_route = true\ndocuments_folder = "Papers"\n',
                          encoding="utf-8")
        master, slave = pty.openpty()
        daemon = subprocess.Popen([cdm, "daemon"], stdin=slave,
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, env=env)
        os.close(slave)
        try:
            socket_path = runtime / "cdm.sock"
            deadline = time.monotonic() + 10
            while not socket_path.exists() and time.monotonic() < deadline:
                assert daemon.poll() is None, "daemon exited during startup"
                time.sleep(0.05)
            assert socket_path.exists(), "daemon did not create IPC socket"

            def queue(*args, success=True):
                result = subprocess.run([cdm, *args], env=env, capture_output=True,
                                        text=True, timeout=10)
                assert (result.returncode == 0) == success, result
                return result.stdout

            ident = queue("queue", "add", "Night", "--start", "22:30",
                          "--stop", "06:00", "--limit", "2").strip()
            queue("cli", "queue", "set", ident, "--name", "Overnight", "--priority", "8")
            assert "Overnight\tpriority=8\tlimit=2\t22:30-06:00" in queue("queue", "list")
            queue("queue", "set", ident, "--weekdays", "Mon,Fri", "--date", "2028-02-29",
                  "--hourly-quota", "50MB", "--daily-quota", "2GB", "--keep-awake", "on")
            row = queue("queue", "list")
            assert "weekdays=Mon,Fri" in row and "date=2028-02-29" in row
            assert "hourly-quota=50MB" in row and "daily-quota=2000MB" in row and "keep-awake=on" in row
            queue("queue", "set", ident, "--date", "2027-02-29", success=False)
            queue("queue", "set", ident, "--hourly-quota", "9999999999999GB", success=False)
            queue("queue", "set", ident, "--action", "shutdown", success=False)
            queue("queue", "delete", "1", success=False)
            queue("queue", "delete", ident)
            assert "Overnight" not in queue("queue", "list")

            database = root / ".local/share/cdm/downloads.db"
            with sqlite3.connect(database) as db:
                db.executemany(
                    "INSERT INTO downloads(id,url,dest_path,status,total_size) "
                    "VALUES(?,?,?,?,?)",
                    [(i, "http://127.0.0.1/item", str(root / f"item-{i}"),
                      "DONE" if i % 2 == 0 else "ERROR", i * 10)
                     for i in range(1, 601)],
                )

                db.execute("UPDATE downloads SET last_error='Address expired' WHERE id=1")

            listed = subprocess.run(
                [cdm, "cli", "list", "--offset", "500", "--limit", "100"],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert listed.returncode == 0, listed
            rows = [line.split("\t") for line in listed.stdout.splitlines()]
            assert rows[0] == ["id", "status", "percent", "size", "filename"]
            assert len(rows) == 101
            for index, row in enumerate(rows[1:]):
                ident = 100 - index
                assert row == [str(ident), "DONE" if ident % 2 == 0 else "ERROR",
                               "100%" if ident % 2 == 0 else "0%",
                               str(ident * 10), f"item-{ident}" + ("  (Address expired)" if ident == 1 else "")], row

            filtered = subprocess.run(
                [cdm, "cli", "list", "--status", "DONE", "--offset", "250",
                 "--limit", "50"],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert filtered.returncode == 0, filtered
            rows = [line.split("\t") for line in filtered.stdout.splitlines()]
            assert len(rows) == 51
            assert [int(row[0]) for row in rows[1:]] == list(range(100, 0, -2))
            assert all(row[1] == "DONE" for row in rows[1:])
            check_categories(cdm, env, root, database)
        finally:
            daemon.send_signal(signal.SIGTERM)
            daemon.wait(timeout=5)
            os.close(master)


if __name__ == "__main__":
    main(sys.argv[1])
