#!/usr/bin/env python3
"""Local VOD fixtures exercise the real engine across process restarts."""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from contextlib import closing
import os
from pathlib import Path
import subprocess
import sqlite3
import shutil
import sys
import tempfile
import threading


def stage_file(dest, posix_suffix, windows_name):
    if os.name == "nt":
        return next(dest.parent.glob(f".cdm-media-*/{windows_name}"),
                    dest.parent / "missing-stage-file")
    return Path(str(dest) + posix_suffix)


def main(driver, tool_fixture=None):
    bodies = {
        "/simple.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n",
        "/master.m3u8": b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=50\nsimple.m3u8\n",
        "/a.ts": b"first segment", "/b.ts": b"second segment",
        "/map.m3u8": b"#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:1,\na.ts\n#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n",
        "/init.mp4": b"initialization",
        "/live.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n",
        "/denied.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n#EXT-X-ENDLIST\n",
    }
    # Synthetic AES-CBC vectors generated with OpenSSL; not production keys.
    bodies["/key"] = bytes(range(16))
    bodies["/encrypted.ts"] = bytes.fromhex("cd5079100dd9bcf8b4d98a01f08cdb77e2442ce532abd373d3a41986f1e12782")
    bodies["/encrypted-init.mp4"] = bytes.fromhex("68f64a346f35b2222a96801c954392a98892959d00782af3005b24dc97aab660")
    bodies["/aes.m3u8"] = (b'#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:258\n'
        b'#EXT-X-KEY:METHOD=AES-128,URI="key"\n#EXTINF:1,\nencrypted.ts\n#EXT-X-ENDLIST\n')
    bodies["/aes-map.m3u8"] = (b'#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n'
        b'#EXT-X-KEY:METHOD=AES-128,URI="key",IV=0x1\n'
        b'#EXT-X-MAP:URI="encrypted-init.mp4"\n#EXT-X-KEY:METHOD=NONE\n'
        b'#EXTINF:1,\na.ts\n#EXT-X-ENDLIST\n')
    bodies["/rolling.m3u8"] = (b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
        b"#EXTINF:1,\nslow.ts\n#EXTINF:1,\nfast.ts\n"
        b"#EXTINF:1,\nrelease.ts\n#EXT-X-ENDLIST\n")
    bodies.update({"/slow.ts": b"slow", "/fast.ts": b"fast", "/release.ts": b"release"})
    release_slow = threading.Event()
    range_assets = ("/ranged.ts", "/wrong-range.ts", "/ignores-range.ts")
    large_body = b"A" * (1024 * 1024) + b"B" * (1024 * 1024)
    for asset in range_assets:
        bodies[asset] = large_body
        bodies[asset + ".m3u8"] = (
            f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n"
            f"#EXTINF:1,\n{asset}\n#EXT-X-ENDLIST\n"
        ).encode()
    ranges_seen = {}
    both_ranges_started = threading.Event()
    counts = {}
    fail = set()
    truncate = set()
    fail_once = set()
    cookies = []
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def respond(self, head):
            with lock:
                if not head:
                    counts[self.path] = counts.get(self.path, 0) + 1
                cookies.append((self.path, self.headers.get("Cookie")))
                broken = self.path in fail
                if not head and self.path in fail_once:
                    broken = True
                    fail_once.remove(self.path)
                body = bodies.get(self.path)
            if self.path == "/denied.m3u8":
                self.send_error(403)
                return
            if body is None or broken:
                self.send_error(503 if broken else 404)
                return
            if not head and self.path == "/slow.ts" and not release_slow.wait(5):
                self.send_error(503)
                return
            validator = '"' + hashlib.sha256(body).hexdigest() + '"'
            range_request = self.headers.get("Range")
            if not head and range_request and self.path in range_assets:
                assert self.headers.get("If-Match") == validator
                assert self.headers.get("If-Range") == validator
                start, end = map(int, range_request.removeprefix("bytes=").split("-"))
                with lock:
                    requested = ranges_seen.setdefault(self.path, set())
                    requested.add((start, end))
                    if self.path == "/ranged.ts" and len(requested) == 2:
                        both_ranges_started.set()
                if self.path == "/ranged.ts" and not both_ranges_started.wait(5):
                    self.send_error(503)
                    return
                if self.path == "/ignores-range.ts":
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    return
                self.send_response(206)
                self.send_header("Content-Length", str(end - start + 1))
                returned_start = start + (self.path == "/wrong-range.ts" and start == 0)
                self.send_header("Content-Range", f"bytes {returned_start}-{end}/{len(body)}")
                self.end_headers()
                payload = (body[start:end + 1] if returned_start == start
                           else b"Z" * (end - start + 1))
                try:
                    self.wfile.write(payload)
                except (BrokenPipeError, ConnectionResetError):
                    pass
                return
            if not head and self.path in {"/a.ts", "/b.ts", "/init.mp4", "/encrypted.ts", "/encrypted-init.mp4"}:
                if self.headers.get("If-Match") != validator:
                    self.send_error(412)
                    return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("ETag", '"' + hashlib.sha256(body).hexdigest() + '"')
            if self.path in range_assets:
                self.send_header("Accept-Ranges", "bytes")
            self.end_headers()
            if not head:
                self.wfile.write(body[:2] if self.path in truncate else body)
                if self.path == "/release.ts":
                    release_slow.set()

        def do_HEAD(self): self.respond(True)
        def do_GET(self): self.respond(False)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    url = f"http://127.0.0.1:{server.server_port}"
    other = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    other_worker = threading.Thread(target=other.serve_forever, daemon=True)
    other_worker.start()
    bodies["/foreign.ts"] = b"foreign"
    bodies["/cross.m3u8"] = (f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\n"
        f"http://127.0.0.1:{other.server_port}/foreign.ts\n#EXT-X-ENDLIST\n").encode()
    try:
        with tempfile.TemporaryDirectory(prefix="cdm-hls-http-") as root:
            root = Path(root) / "m\u00e9dia"
            root.mkdir()
            config = root / "config.toml"
            config.write_text("[retry]\nmax_attempts = 0\n[downloads]\nmax_connections_per_download = 1\n")

            def run(manifest, folder, control=None, filename="output.ts", tool_path=None):
                folder.mkdir(exist_ok=True)
                dest = folder / filename
                result = subprocess.run([driver, url + manifest, str(dest),
                                         str(folder / "db.sqlite"), str(config)] + ([control] if control else []),
                                        env={**os.environ, "DOWNLOADMGR_ROOT": str(root),
                                             "PATH": tool_path if tool_path is not None else str(root / "missing"),
                                             "CDM_FIXTURE_MODE": "mux"},
                                        cwd=folder,
                                        capture_output=True, timeout=20)
                assert result.returncode == 0, result.stderr.decode()
                return int(result.stdout.decode().splitlines()[-1].split()[0]), dest

            rc, dest = run("/master.m3u8", root / "simple")
            assert rc == 0
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            assert not stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
            rc, dest = run("/map.m3u8", root / "map")
            assert rc == 0
            assert dest.read_bytes() == bodies["/init.mp4"] + bodies["/a.ts"] + bodies["/b.ts"]

            rc, dest = run("/aes.m3u8", root / "aes")
            assert rc == 0 and dest.read_bytes() == b"synthetic AES fixture"
            rc, dest = run("/aes-map.m3u8", root / "aes-map")
            assert rc == 0 and dest.read_bytes() == b"synthetic AES fixture" + bodies["/a.ts"]
            bodies["/key"] += b"x"
            rc, dest = run("/aes.m3u8", root / "bad-key")
            assert rc != 0 and dest.read_bytes() == b""
            bodies["/key"] = bytes(range(16))

            truncate.add("/b.ts")
            counts.clear()
            rc, dest = run("/simple.m3u8", root / "resume")
            assert rc != 0
            assert stage_file(dest, ".hlsstate", "hls.hlsstate").is_file()
            assert dest.read_bytes() == b"", "partial output published"
            completed_a = counts.get("/a.ts", 0)
            assert completed_a == 1, counts
            truncate.clear()
            rc, dest = run("/simple.m3u8", root / "resume")
            assert rc == 0
            assert counts["/a.ts"] == completed_a, "completed segment fetched again"
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]

            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "stale")
            assert rc != 0
            bodies["/a.ts"] = b"changed first segment"
            fail.clear()
            rc, dest = run("/simple.m3u8", root / "stale")
            assert rc == 0
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "corrupt")
            assert rc != 0
            stage_file(dest, ".hlsparts/item-0", "hls-item-0").write_bytes(b"corrupted")
            before = counts["/a.ts"]
            fail.clear()
            rc, dest = run("/simple.m3u8", root / "corrupt")
            assert counts["/a.ts"] == before + 1
            assert rc == 0 and dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            if os.name == "nt":
                fail.add("/b.ts")
                rc, dest = run("/simple.m3u8", root / "replaced-segment")
                assert rc != 0
                segment = stage_file(dest, ".hlsparts/item-0", "hls-item-0")
                segment.rename(segment.with_name("old-segment"))
                segment.write_bytes(b"unrelated segment")
                fail.clear()
                rc, _ = run("/simple.m3u8", root / "replaced-segment")
                assert rc != 0 and segment.read_bytes() == b"unrelated segment"
                rc, _ = run("/simple.m3u8", root / "replaced-segment", "cancel")
                assert rc != 0 and segment.read_bytes() == b"unrelated segment"
            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "cancel")
            assert rc != 0
            rc, dest = run("/simple.m3u8", root / "cancel", "pause")
            assert rc != 0 and stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
            rc, dest = run("/simple.m3u8", root / "cancel", "cancel")
            assert rc != 0 and not stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
            assert not stage_file(dest, ".hlsparts", ".lock").exists()
            rc, dest = run("/simple.m3u8", root / "published")
            assert rc != 0
            dest.write_bytes(bodies["/a.ts"] + bodies["/b.ts"])
            fail.clear()
            rc, dest = run("/simple.m3u8", root / "published")
            # Windows recovers from the publication intent and recorded identity.
            assert rc == (-3 if os.name == "nt" else 0)
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "protect")
            assert rc != 0
            dest.write_bytes(b"user replacement")
            fail.clear()
            rc, dest = run("/simple.m3u8", root / "protect")
            assert rc == -3 and dest.read_bytes() == b"user replacement"
            config.write_text("[retry]\nmax_attempts = 0\n[downloads]\nmax_connections_per_download = 2\n")
            rc, dest = run("/rolling.m3u8", root / "rolling")
            assert rc == 0, "a free connection did not start the next segment"
            assert dest.read_bytes() == b"slowfastrelease"
            config.write_text("[retry]\nmax_attempts = 0\n[downloads]\nmax_connections_per_download = 3\n")
            for asset in range_assets:
                rc, dest = run(asset + ".m3u8", root / asset[1:])
                assert rc == 0 and dest.read_bytes() == bodies["/a.ts"] + large_body, asset
                halfway = len(large_body) // 2
                assert ranges_seen.get(asset) == {(0, halfway - 1),
                                                   (halfway, len(large_body) - 1)}, asset
                assert counts[asset] == (2 if asset == "/ranged.ts" else 3), counts

            config.write_text("[retry]\nmax_attempts = 0\n[downloads]\nmax_connections_per_download = 4\n")
            rc, dest = run("/map.m3u8", root / "parallel")
            assert rc == 0 and dest.read_bytes() == bodies["/init.mp4"] + bodies["/a.ts"] + bodies["/b.ts"]
            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "context", "context")
            fail.clear()
            assert rc != 0
            assert ("/simple.m3u8", "synthetic=1") in cookies
            with closing(sqlite3.connect(root / "context/db.sqlite")) as db:
                assert db.execute("select media_kind, requires_browser_context, cookie from downloads").fetchone() == (1, 1, "")
            before = counts.get("/simple.m3u8", 0)
            rc, dest = run("/simple.m3u8", root / "context")
            assert rc == -5 and counts.get("/simple.m3u8", 0) == before
            rc, dest = run("/cross.m3u8", root / "cross", "context")
            assert rc != 0 and counts.get("/foreign.ts", 0) == 0, "browser context leaked across origins"
            rc, dest = run("/simple.m3u8", root / "checksum", "bad-sha")
            assert rc == -2 and not dest.exists()
            assert not stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
            config.write_text("[retry]\nmax_attempts = 1\nbase_delay_sec = 1\nmax_delay_sec = 1\n[downloads]\nmax_connections_per_download = 1\n")
            fail_once.add("/b.ts")
            before = counts.get("/b.ts", 0)
            rc, dest = run("/simple.m3u8", root / "retry")
            assert rc == 0 and counts["/b.ts"] == before + 2
            rc, dest = run("/simple.m3u8", root / "missing-tool-mp4",
                           filename="Required.mp4")
            assert rc == -9 and dest.read_bytes() == b""
            if os.name == "nt":
                tool = root / "tool"
                tool.mkdir()
                shutil.copyfile(tool_fixture, tool / "ffmpeg.exe")
                rc, dest = run("/simple.m3u8", root / "mock-tool",
                               filename="Required.mp4", tool_path=str(tool))
                assert rc == 0 and dest.read_bytes() == b"fakeftyp"
            ffmpeg = shutil.which("ffmpeg")
            if ffmpeg:
                source = root / "fixture.ts"
                subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi",
                    "-i", "sine=frequency=440:duration=0.25", "-c:a", "aac", "-f", "mpegts",
                    str(source)], check=True, capture_output=True, timeout=10)
                bodies["/fixture.ts"] = source.read_bytes()
                bodies["/remux.m3u8"] = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nfixture.ts\n#EXT-X-ENDLIST\n"
                folder = root / "remux"
                folder.mkdir()
                (folder / "output.mp4").write_bytes(b"existing file")
                rc, dest = run("/remux.m3u8", folder, tool_path=os.environ["PATH"])
                assert rc == 0
                with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                    stored = Path(db.execute("select dest_path from downloads").fetchone()[0])
                assert stored.suffix == ".mp4", stored
                assert stored.read_bytes()[4:8] == b"ftyp", "not an MP4 container"
                assert (folder / "output.mp4").read_bytes() == b"existing file"
                assert not dest.exists(), "TS retained after successful remux"
                assert not stage_file(dest, ".hlsparts", ".lock").exists()
                assert not stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
                ffprobe = shutil.which("ffprobe")
                if ffprobe:
                    streams = subprocess.check_output(
                        [ffprobe, "-v", "error", "-show_entries", "stream=codec_type",
                         "-of", "csv=p=0", str(stored)], text=True, timeout=10,
                    ).splitlines()
                    assert streams == ["audio"], streams

                rc, dest = run("/remux.m3u8", root / "remux-no-tool", tool_path="")
                assert rc == 0 and dest.read_bytes() == source.read_bytes()

                folder = root / "named-mp4"
                rc, dest = run("/remux.m3u8", folder, filename="My video.mp4",
                               tool_path=os.environ["PATH"])
                assert rc == 0 and dest.read_bytes()[4:8] == b"ftyp"
                with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                    assert db.execute("select dest_path from downloads").fetchone()[0] == str(dest)
                rc, dest = run("/simple.m3u8", root / "invalid-mp4", filename="Broken.mp4",
                               tool_path=os.environ["PATH"])
                assert rc != 0 and dest.read_bytes() == b"", "TS bytes in an MP4 destination"
            else:
                print("SKIP: real ffmpeg remux fixture (ffmpeg missing)")
            rc, dest = run("/live.m3u8", root / "live")
            assert rc == -9 and dest.read_bytes() == b""
            with closing(sqlite3.connect(root / "live" / "db.sqlite")) as db:
                assert "Live HLS" in db.execute(
                    "SELECT last_error FROM downloads").fetchone()[0]
            rc, _ = run("/denied.m3u8", root / "denied")
            assert rc == -10
            with closing(sqlite3.connect(root / "denied" / "db.sqlite")) as db:
                assert "HTTP 403" in db.execute(
                    "SELECT last_error FROM downloads").fetchone()[0]
    finally:
        other.shutdown()
        other.server_close()
        other_worker.join()
        server.shutdown()
        server.server_close()
        worker.join()


if __name__ == "__main__":
    main(*sys.argv[1:])
