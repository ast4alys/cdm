#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import http.server
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import time


class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        self.server.requests.append((self.path, dict(self.headers)))
        path = self.path.split("?")[0]
        status, body = 200, b"data"
        headers = {"Content-Type": "application/octet-stream"}
        if path == "/slow":
            time.sleep(0.6)
        elif path == "/redirect":
            status = 302
            headers["Location"] = "/forbidden"
        elif path in {"/range", "/wrong-range", "/duplicate-range", "/short-range"}:
            status = 206
            headers["Content-Range"] = "bytes 2-5/12"
            if path == "/wrong-range":
                headers["Content-Range"] = "bytes 3-6/12"
            elif path == "/short-range":
                body = b"bad"
        elif path == "/encoded":
            headers["Content-Encoding"] = "gzip"
        elif path == "/html":
            body = b"\xef\xbb\xbf \r\n<!DOCTYPE html><html>Sign in</html>"
        elif path == "/big":
            body = b"x" * 8192
            headers["Transfer-Encoding"] = "chunked"
        elif path == "/oversize-manifest":
            body = b"#EXTM3U\n" + b"#" * (1024 * 1024)
        self.send_response(status)
        self.send_header("Connection", "close")
        self.close_connection = True
        for name, value in headers.items():
            self.send_header(name, value)
        if path == "/duplicate-range":
            self.send_header("Content-Range", "bytes 2-5/12")
        if path != "/big":
            self.send_header("Content-Length", str(len(body)))
        try:
            self.end_headers()
            self.wfile.write(body if path != "/big" else b"2000\r\n" + body + b"\r\n0\r\n\r\n")
        except OSError:
            pass

    def log_message(self, *_):
        pass


def run(driver, directory):
    cert, key = (str(directory / name) for name in ("cert.pem", "key.pem"))
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-days", "1", "-subj", "/CN=stream.test", "-addext",
                    "subjectAltName=DNS:stream.test", "-keyout", key, "-out", cert],
                   check=True, capture_output=True)
    netrc = directory / ".netrc"
    netrc.write_text("machine stream.test login ambient password secret\n")
    netrc.chmod(0o600)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin) as origin:
        port = origin.server_port
        with http.server.ThreadingHTTPServer(("127.0.0.2", port), Origin) as forbidden:
            for server in (origin, forbidden):
                server.requests = []
                server.socket = tls.wrap_socket(server.socket, server_side=True)
                threading.Thread(target=server.serve_forever, daemon=True).start()
            base = f"https://stream.test:{port}"
            proxy = f"https://127.0.0.2:{port}"
            env = dict(os.environ, CDM_TEST_STREAM_CA=cert, HOME=str(directory),
                       NETRC=str(netrc), https_proxy=proxy, HTTPS_PROXY=proxy,
                       all_proxy=proxy, ALL_PROXY=proxy, no_proxy="", NO_PROXY="")

            def check(paths, expected, *, deadline=4000, budget=8192, manifest=base):
                before = len(origin.requests)
                result = subprocess.run([driver, str(port), manifest, str(deadline),
                                         str(budget), *paths], env=env, check=True,
                                        capture_output=True, text=True, timeout=5)
                assert result.stdout.splitlines() == expected, (paths, result.stdout)
                assert not forbidden.requests, forbidden.requests
                return origin.requests[before:]

            def received(paths, expected, hits, **kwargs):
                events = check(paths, expected, **kwargs)
                assert [path for path, _ in events] == hits, events
                return events

            headers = received([base + "/file?sig=token", "range:" + base + "/range"],
                               ["1 4 data", "1 4 data"], ["/file?sig=token", "/range"])
            for _, values in headers:
                assert not {key.lower() for key in values} & {
                    "cookie", "referer", "origin", "authorization", "proxy-authorization"}
            assert headers[1][1]["Range"] == "bytes=2-5", headers
            blocked = [f"https://127.0.0.1:{port}/forbidden",
                       f"https://[::1]:{port}/forbidden",
                       f"https://[::ffff:127.0.0.1]:{port}/forbidden",
                       f"https://127.1:{port}/forbidden",
                       f"https://other.test:{port}/forbidden",
                       f"https://stream.test:{port + 1}/forbidden",
                       f"http://stream.test:{port}/forbidden",
                       f"https://user:secret@stream.test:{port}/forbidden",
                       f"https://@stream.test:{port}/forbidden"]
            received(blocked, ["0 0"] * len(blocked), [])
            for url in blocked[:4]:
                received([url], ["0 0"], [], manifest=url)
            untrusted = f"https://other.test:{port}/forbidden"
            received([untrusted], ["0 0"], [], manifest=untrusted)
            received([base + "/file", "rebound:" + base + "/forbidden"],
                     ["1 4 data", "0 0"], ["/file"])
            received([base + "/redirect", base + "/html", base + "/encoded"],
                     ["0 0"] * 3, ["/redirect", "/html", "/encoded"])
            wrong_ranges = ["/wrong-range", "/duplicate-range", "/short-range", "/file"]
            received(["range:" + base + path for path in wrong_ranges],
                     ["0 0"] * len(wrong_ranges), wrong_ranges)
            received([base + "/big", base + "/file"], ["0 0"] * 2, ["/big"], budget=8)
            received([base + "/file"] * 3, ["1 4 data", "1 4 data", "0 0"],
                     ["/file"] * 2, budget=8)
            received([base + "/file"] * 17, ["1 4 data"] * 16 + ["0 0"], ["/file"] * 16)
            received(["manifest:" + base + "/oversize-manifest"], ["0 0"],
                     ["/oversize-manifest"], budget=2 * 1024 * 1024)
            start = time.monotonic()
            received([base + "/slow", base + "/file"], ["0 0"] * 2, ["/slow"], deadline=150)
            assert time.monotonic() - start < 0.55
            received(["cancel:" + base + "/file"], ["0 0"], [])
            for server in (origin, forbidden):
                server.shutdown()


if __name__ == "__main__":
    if shutil.which("openssl") is None:
        sys.exit(77)
    with tempfile.TemporaryDirectory() as tmp:
        run(os.path.abspath(sys.argv[1]), Path(tmp))
