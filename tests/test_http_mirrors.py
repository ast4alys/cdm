#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise mirror selection, validation and checksum fallback through the CLI."""
from contextlib import ExitStack
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import struct
import sys
import tempfile
import threading
import time

from test_http_segmented import BODY, command, add, daemon_for, setup, job_state, wait_for


class Origin(BaseHTTPRequestHandler):
    def do_GET(self):
        mode = self.server.mode
        bounds = self.headers["Range"].removeprefix("bytes=").split("-")
        start = int(bounds[0])
        end = int(bounds[1]) if bounds[1] else len(BODY) - 1
        self.server.requests.append((start, end, dict(self.headers)))
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", self.server.target)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if mode == "limited" and end > start:
            self.send_response(503)
            self.send_header("Retry-After", "30")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.send_response(206)
        if self.path == "/date.bin":
            self.send_header("Last-Modified", "Mon, 01 Jan 2024 00:00:00 GMT")
        elif self.path.startswith("/different-validators"):
            if mode == "different-date":
                self.send_header("Last-Modified", "Mon, 01 Jan 2024 00:01:00 GMT")
            else:
                self.send_header("ETag", '"other"' if mode == "mismatch" else '"same"')
                self.send_header("Last-Modified", "Mon, 01 Jan 2024 00:00:00 GMT")
        elif self.path != "/digest-only.bin":
            changed = mode == "changing-etag" and (start, end) != (0, 0)
            self.send_header("ETag", '"other"' if mode == "mismatch" or changed else '"same"')
        self.send_header("Content-Length", str(end - start + 1))
        self.send_header("Content-Range", f"bytes {start}-{end}/{len(BODY)}")
        self.end_headers()
        for offset in range(start, end + 1, 16384):
            data = BODY[offset:min(offset + 16384, end + 1)]
            try:
                self.wfile.write(bytes(len(data)) if mode == "corrupt" else data)
            except OSError:
                return
            if mode == "drop" and offset >= start + 65536:
                self.close_connection = True
                return
            time.sleep(0.006)

    def log_message(self, *_args):
        pass


def detail_mirrors(env, job):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(5)
        client.connect(str(Path(env["CDM_RUNTIME_DIR"], "cdm.sock")))
        client.sendall(struct.pack("=III", 4, 97, job))
        with client.makefile("rb") as reply:
            def uint32():
                return struct.unpack("=I", reply.read(4))[0]

            def string():
                return reply.read(uint32()).decode()

            assert reply.read(1) == bytes([1])
            for _ in range(4):
                string()
            reply.read(8)
            string()
            reply.read(1)
            return [(string(), string(), string()) for _ in range(uint32())]


def main(cdm):
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        env, output, config, db = setup(root)
        config.write_text("[downloads]\nmax_connections_per_download=4\n[retry]\nmax_attempts=0\n")
        servers = []
        for _ in range(3):
            server = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), Origin))
            threading.Thread(target=server.serve_forever, daemon=True).start()
            stack.callback(server.shutdown)
            servers.append(server)
        primary, secondary, third = servers
        stack.enter_context(daemon_for(cdm, root, env))
        for mode in ("healthy", "redirect", "mismatch", "primary-drop", "date",
                     "digest-only", "different-validators-verified",
                     "different-validators-trusted", "changing-etag", "corrupt", "limited"):
            for server in servers:
                server.requests = []
                server.mode = "healthy"
            secondary.mode = mode
            if mode == "primary-drop":
                primary.mode = "drop"
                secondary.mode = "healthy"
            different_validators = mode.startswith("different-validators")
            if different_validators:
                secondary.mode = "mismatch"
                third.mode = "different-date"
            name = f"{mode}.bin"
            mirrors = [f"http://127.0.0.1:{s.server_port}/{name}" for s in servers[1:]]
            if mode == "redirect":
                primary.target = mirrors[0]
                mirrors[0] = f"http://127.0.0.1:{primary.server_port}/redirect"
            opts = ["--cookie", "session=primary", "--header", "Authorization: Bearer primary",
                    "--referrer", "https://primary.test/", "--mirror", mirrors[0]]
            if mode == "healthy" or different_validators:
                opts += ["--mirror", mirrors[1]]
            verified = mode in ("corrupt", "digest-only", "different-validators-verified", "changing-etag")
            job = add(cdm, env, primary, output, name, checksum=verified, options=opts)
            wait_for(lambda: job_state(db, job) == "DONE", f"{mode}: download did not finish")
            assert hashlib.sha256((output / name).read_bytes()).digest() == hashlib.sha256(BODY).digest()
            listing = command(cdm, env, "mirror", "list", str(job))
            if sys.platform != "win32":
                details = detail_mirrors(env, job)
                assert listing.splitlines() == ["\t".join(row) for row in details]
            assert secondary.requests, mode
            if mode in ("healthy", "different-validators-verified"):
                assert all(any(end > start for start, end, _ in s.requests) for s in servers)
                assert listing.count("validated") == 2, listing
            elif mode in ("primary-drop", "date", "digest-only", "redirect"):
                assert "validated" in listing, listing
                assert any(end > start for start, end, _ in secondary.requests)
            elif mode in ("mismatch", "different-validators-trusted", "changing-etag"):
                rejected = mirrors if different_validators else mirrors[:1]
                assert listing == "".join(
                    f"{url}\trejected\tRepresentation validator mismatch\n" for url in rejected
                ), repr(listing)
                if mode == "changing-etag":
                    assert any(start != end for start, end, _ in secondary.requests)
                    assert sum(start == 0 and end == len(BODY) - 1
                               for start, end, _ in primary.requests) == 1
                else:
                    assert all((start, end) == (0, 0)
                               for server in servers[1:] for start, end, _ in server.requests)
            elif mode == "limited":
                assert "cooldown" in listing and "503" in listing, listing
            else:
                assert "failed" in listing and "SHA-256" in listing, listing
                assert sum(start == 0 and end == len(BODY)-1 for start, end, _ in primary.requests) == 2
            assert any(h.get("Cookie") and h.get("Authorization") for _, _, h in primary.requests)
            for server in servers[1:]:
                for _, _, headers in server.requests:
                    assert not {"cookie", "authorization", "referer"}.intersection(k.lower() for k in headers)
            command(cdm, env, "mirror", "remove", str(job), mirrors[0])
            assert mirrors[0] not in command(cdm, env, "mirror", "list", str(job))
            command(cdm, env, "mirror", "add", str(job), mirrors[0])
            assert mirrors[0] in command(cdm, env, "mirror", "list", str(job))


if __name__ == "__main__":
    main(sys.argv[1])
