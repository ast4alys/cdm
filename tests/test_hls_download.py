#!/usr/bin/env python3
"""Local VOD fixtures exercise the real engine across process restarts."""
import base64
import hashlib
import json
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
import time


def stage_file(dest, posix_suffix, windows_name):
    if os.name == "nt":
        return next(dest.parent.glob(f".cdm-media-*/{windows_name}"),
                    dest.parent / "missing-stage-file")
    return Path(str(dest) + posix_suffix)


def packets(ffprobe, path):
    return json.loads(subprocess.check_output(
        [ffprobe, "-v", "error", "-show_packets", "-show_data_hash", "SHA256",
         "-show_entries", "packet=stream_index,dts_time,pts_time,data_hash",
         "-of", "json", str(path)], text=True, timeout=10))["packets"]


def main(driver, retry_only=False):
    bodies = {
        "/simple.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n",
        "/master.m3u8": b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=50\nsimple.m3u8\n",
        "/a.ts": b"first segment", "/b.ts": b"second segment",
        "/map.m3u8": b"#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:1,\na.ts\n#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n",
        "/init.mp4": b"initialization",
        "/live.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n",
        "/denied.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n#EXT-X-ENDLIST\n",
    }
    bodies["/packed.mp4"] = b"xxINITabcdefghxx"
    bodies["/packed.m3u8"] = (
        b'#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n'
        b'#EXT-X-MAP:URI="packed.mp4",BYTERANGE="4@2"\n'
        b'#EXTINF:1,\n#EXT-X-BYTERANGE:4@6\npacked.mp4\n'
        b'#EXTINF:1,\n#EXT-X-BYTERANGE:4\npacked.mp4\n#EXT-X-ENDLIST\n')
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
    large_body = b"A" * (1024 * 1024) + b"B" * (1024 * 1024)
    bodies["/large.m4s"] = large_body
    bodies["/large.m3u8"] = (
        b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n"
        b"#EXTINF:1,\nlarge.m4s\n#EXT-X-ENDLIST\n")
    bodies["/retry-transport.m3u8"] = (
        b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\n"
        b"retry-transport.m4s\n#EXT-X-ENDLIST\n")
    bodies["/retry-transport.m4s"] = b"transport retry payload"
    transport_times = []
    requests = []
    not_modified = []
    bad_packed_range = False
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
                if not head and self.path == "/retry-transport.m4s":
                    transport_times.append(time.monotonic())
                requests.append((self.command, self.path, self.headers.get("Range")))
                if not head:
                    counts[self.path] = counts.get(self.path, 0) + 1
                cookies.append((self.path, self.headers.get("Cookie")))
                broken = self.path in fail
                if not head and self.path in fail_once:
                    broken = True
                    fail_once.remove(self.path)
                body = bodies.get(self.path)
                if self.path in ("/live.m3u8", "/gap.m3u8"):
                    body = bodies["/live.m3u8"]
                    if counts.get(self.path, 0) > 1:
                        seq = 3 if self.path == "/gap.m3u8" else 1
                        body = (f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:{seq}\n"
                                "#EXTINF:1,\nb.ts\n#EXT-X-ENDLIST\n").encode()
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
            if not head and range_request and self.path == "/packed.mp4":
                start, end = map(int, range_request.removeprefix("bytes=").split("-"))
                self.send_response(206)
                self.send_header("Content-Range",
                                 f"bytes {start + bad_packed_range}-{end}/{len(body)}")
                self.send_header("Content-Length", str(end - start + 1))
                self.end_headers()
                self.wfile.write(body[start:end + 1])
                return
            if (not head and self.headers.get("If-None-Match") == validator):
                not_modified.append(self.path)
                self.send_response(304)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("ETag", '"' + hashlib.sha256(body).hexdigest() + '"')
            if self.path == "/large.m4s":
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

            def run(manifest, folder, control=None, filename="output.ts", cover="", failure=""):
                folder.mkdir(exist_ok=True)
                dest = folder / filename
                result = subprocess.run([driver, url + manifest, str(dest),
                                         str(folder / "db.sqlite"), str(config)] + ([control] if control else []),
                                        env={**os.environ, "DOWNLOADMGR_ROOT": str(root),
                                             "PATH": str(root / "missing"),
                                             "CDM_TEST_MEDIA_COVER_BASE64": cover,
                                             "CDM_TEST_SEGMENT_FAILURE": failure},
                                        cwd=folder,
                                        capture_output=True, timeout=20)
                assert result.returncode == 0, result.stderr.decode()
                if failure:
                    expected = ["fixture attempt 0 version 0 fresh 0"]
                    if failure == "timeout":
                        expected.append("fixture attempt 1 version 0 fresh 0")
                    expected.append(f"fixture attempt {len(expected)} version 1 fresh 1")
                    assert [line for line in result.stderr.decode().splitlines()
                            if line.startswith("fixture attempt")] == expected, result.stderr.decode()
                return int(result.stdout.decode().splitlines()[-1].split()[0]), dest

            # Run independently so the direct-GET assertions also execute in RED.
            if retry_only:
                config.write_text("[retry]\nmax_attempts = 2\nbase_delay_sec = 1\nmax_delay_sec = 1\n")
                for failure in ("http2", "timeout"):
                    transport_times.clear()
                    rc, dest = run("/retry-transport.m3u8", root / failure, failure=failure)
                    assert rc == 0 and dest.read_bytes() == bodies["/retry-transport.m4s"]
                    assert len(transport_times) == (2 if failure == "http2" else 3)
                    assert all(later - earlier >= 0.95
                               for earlier, later in zip(transport_times, transport_times[1:]))
                return

            rc, dest = run("/master.m3u8", root / "simple")
            assert rc == 0
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            assert [request for request in requests if request[1].endswith(".ts")] == [
                ("GET", "/a.ts", None), ("GET", "/b.ts", None)]
            assert not stage_file(dest, ".hlsstate", "hls.hlsstate").exists()
            rc, dest = run("/map.m3u8", root / "map")
            assert rc == 0
            assert dest.read_bytes() == bodies["/init.mp4"] + bodies["/a.ts"] + bodies["/b.ts"]

            requests.clear()
            rc, dest = run("/packed.m3u8", root / "packed")
            assert rc == 0 and dest.read_bytes() == b"INITabcdefgh"
            assert [request for request in requests if request[1] == "/packed.mp4"] == [
                ("GET", "/packed.mp4", r) for r in ("bytes=2-5", "bytes=6-9", "bytes=10-13")]
            bad_packed_range = True
            rc, dest = run("/packed.m3u8", root / "bad-packed")
            assert rc != 0 and dest.read_bytes() == b""
            bad_packed_range = False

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
            assert counts["/a.ts"] == completed_a + 1 and not_modified == ["/a.ts"]
            assert dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]

            fail.add("/b.ts")
            rc, dest = run("/simple.m3u8", root / "stale")
            assert rc != 0
            bodies["/a.ts"] = b"new"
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
            requests.clear()
            rc, dest = run("/large.m3u8", root / "large")
            assert rc == 0 and dest.read_bytes() == bodies["/a.ts"] + large_body
            assert [request for request in requests if request[1] == "/large.m4s"] == [
                ("GET", "/large.m4s", None)]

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
            rc, dest = run("/simple.m3u8", root / "invalid-input-mp4",
                           filename="Required.mp4")
            assert rc == -9 and dest.read_bytes() == b""
            fixtures = Path(__file__).parent / "fixtures" / "remux"
            source = fixtures / "audio.ts"
            bodies["/fixture.ts"] = source.read_bytes()
            bodies["/remux.m3u8"] = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nfixture.ts\n#EXT-X-ENDLIST\n"
            folder = root / "remux"
            folder.mkdir()
            (folder / "output.mp4").write_bytes(b"existing file")
            rc, dest = run("/remux.m3u8", folder)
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

            fragment = fixtures / "fragmented.mp4"
            data = fragment.read_bytes()
            moof = data.index(b"moof") - 4
            bodies["/fmp4-init.mp4"], bodies["/fragment.m4s"] = data[:moof], data[moof:]
            bodies["/fragment.m3u8"] = (
                b'#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n'
                b'#EXT-X-MAP:URI="fmp4-init.mp4"\n#EXTINF:0.4,\nfragment.m4s\n#EXT-X-ENDLIST\n')
            rc, dest = run("/fragment.m3u8", root / "native-fmp4", filename="output.mp4")
            assert rc == 0 and dest.read_bytes()[4:8] == b"ftyp"
            if ffprobe:
                before, after = packets(ffprobe, fragment), packets(ffprobe, dest)
                for stream in (0, 1):
                    wanted = [packet for packet in before if packet["stream_index"] == stream]
                    actual = [packet for packet in after if packet["stream_index"] == stream]
                    assert wanted and len(wanted) == len(actual)
                    assert [p["data_hash"] for p in wanted] == [p["data_hash"] for p in actual]
                shift = float(after[0]["dts_time"]) - float(before[0]["dts_time"])
                for stream in (0, 1):
                    wanted = [packet for packet in before if packet["stream_index"] == stream]
                    actual = [packet for packet in after if packet["stream_index"] == stream]
                    for src, dst in zip(wanted, actual):
                        for stamp in ("dts_time", "pts_time"):
                            assert abs(float(dst[stamp]) - float(src[stamp]) - shift) < 0.002

            folder = root / "named-mp4"
            rc, dest = run("/remux.m3u8", folder, filename="My video.mp4")
            assert rc == 0 and dest.read_bytes()[4:8] == b"ftyp"
            with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                assert db.execute("select dest_path from downloads").fetchone()[0] == str(dest)
            rc, dest = run("/simple.m3u8", root / "invalid-mp4", filename="Broken.mp4")
            assert rc != 0 and dest.read_bytes() == b"", "TS bytes in an MP4 destination"
            fixtures = Path(__file__).parent / "fixtures" / "sabr"
            video, audio = fixtures / "video.mp4", fixtures / "audio.m4a"
            ffprobe = shutil.which("ffprobe")
            bodies["/selected-video.mp4"] = video.read_bytes()
            bodies["/selected-audio.m4a"] = audio.read_bytes()
            bodies["/selected-captions.vtt"] = (b"WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00:00.000,MPEGTS:9000\n\n"
                b"00:00:00.100 --> 00:00:00.300\nCaption\n")
            for tag, asset in (("picture", "selected-video.mp4"), ("sound", "selected-audio.m4a"),
                               ("captions", "selected-captions.vtt")):
                bodies[f"/{tag}.m3u8"] = (
                    f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.4,\n{asset}\n#EXT-X-ENDLIST\n").encode()
            bodies["/next-captions.vtt"] = (
                b"WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:9000,LOCAL:00:00:00.000\n\n"
                b"00:00:00.310 --> 00:00:00.390\nNext caption\n")
            bodies["/captions.m3u8"] = bodies["/captions.m3u8"].replace(
                b"#EXT-X-ENDLIST", b"#EXTINF:0.4,\nnext-captions.vtt\n#EXT-X-ENDLIST")
            bodies["/alternate.m3u8"] = (
                b'#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="English",'
                b'LANGUAGE="eng",DEFAULT=YES,AUTOSELECT=YES,URI="sound.m3u8"\n'
                b'#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="sub",NAME="French",'
                b'LANGUAGE="fra",FORCED=YES,URI="captions.m3u8"\n'
                b'#EXT-X-STREAM-INF:BANDWIDTH=100,AUDIO="aud",SUBTITLES="sub"\npicture.m3u8\n')
            cover = (Path(__file__).parent / "fixtures" / "sabr" / "cover.png").read_bytes()
            rc, result = run("/alternate.m3u8", root / "selected-renditions",
                             "hls:v0.100|a0|s0", filename="media.mkv",
                             cover=base64.b64encode(cover).decode("ascii"))
            assert rc == 0 and result.read_bytes().startswith(b"\x1a\x45\xdf\xa3")
            if ffprobe:
                inspected = json.loads(subprocess.check_output([ffprobe, "-v", "error",
                    "-show_streams", "-of", "json", str(result)], timeout=10))
                covers = [stream for stream in inspected["streams"]
                          if stream["disposition"]["attached_pic"]]
                assert len(covers) == 1 and covers[0]["codec_name"] == "png"
                streams = {stream["codec_type"]: stream for stream in inspected["streams"]
                           if not stream["disposition"]["attached_pic"]}
                assert set(streams) == {"audio", "video", "subtitle"}
                assert streams["audio"]["tags"]["language"] == "eng"
                assert streams["audio"]["tags"]["title"] == "English"
                assert streams["audio"]["disposition"]["default"] == 1
                assert streams["subtitle"]["tags"]["language"] == "fra"
                assert streams["subtitle"]["disposition"]["forced"] == 1
                combined = packets(ffprobe, result)
                subtitle_index = streams["subtitle"]["index"]
                assert [float(packet["pts_time"]) for packet in combined
                        if packet["stream_index"] == subtitle_index] == [0.2, 0.41]
                for index, original in ((0, video), (1, audio)):
                    original_packets = packets(ffprobe, original)
                    copied = [packet for packet in combined if packet["stream_index"] == index]
                    assert [p["data_hash"] for p in copied] == [p["data_hash"] for p in original_packets]
                    for stamp in ("pts_time", "dts_time"):
                        old_start = float(original_packets[0][stamp])
                        new_start = float(copied[0][stamp])
                        assert all(abs((float(new[stamp]) - new_start) -
                                       (float(old[stamp]) - old_start)) < 0.002
                                   for old, new in zip(original_packets, copied))
            bodies["/captions.m3u8"] = bodies["/captions.m3u8"].replace(
                b"#EXTINF", b'#EXT-X-KEY:METHOD=SAMPLE-AES,URI="key"\n#EXTINF')
            rc, dest = run("/alternate.m3u8", root / "protected-rendition",
                           "hls:v0.100|a0|s0", filename="media.mkv")
            assert rc != 0 and dest.read_bytes() == b""

            rotated = root / "rotate"
            bodies["/rotate.m3u8?token=old"] = bodies["/simple.m3u8"]
            bodies["/rotate.m3u8?token=new"] = bodies["/simple.m3u8"]
            fail.add("/b.ts")
            rc, dest = run("/rotate.m3u8?token=old", rotated)
            assert rc != 0
            fail.remove("/b.ts")
            not_modified.clear()
            rc, dest = run("/rotate.m3u8?token=new", rotated, "refresh")
            assert rc == 0 and dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            assert "/a.ts" in not_modified, not_modified
            with closing(sqlite3.connect(rotated / "db.sqlite")) as db:
                assert "token=new" not in db.execute("SELECT url FROM downloads").fetchone()[0]

            fixture = Path(__file__).parent / "fixtures/remux/audio.ts"
            bodies["/epoch.ts"] = fixture.read_bytes()
            bodies["/epochs.m3u8"] = (
                b"#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:1,\nepoch.ts\n"
                b"#EXT-X-DISCONTINUITY\n#EXTINF:1,\nepoch.ts\n#EXT-X-ENDLIST\n")
            rc, dest = run("/epochs.m3u8", root / "epochs", filename="media.mp4")
            assert rc == 0 and dest.stat().st_size > 0, rc
            if ffprobe:
                original = packets(ffprobe, fixture)
                joined = packets(ffprobe, dest)
                assert len(joined) == 2 * len(original), len(joined)
                timestamps = [float(packet["dts_time"]) for packet in joined]
                assert all(a < b for a, b in zip(timestamps, timestamps[1:])), timestamps

            rc, dest = run("/live.m3u8", root / "live")
            assert rc == 0 and dest.read_bytes() == bodies["/a.ts"] + bodies["/b.ts"]
            rc, dest = run("/gap.m3u8", root / "gap")
            assert rc != 0 and dest.read_bytes() == bodies["/a.ts"]
            with closing(sqlite3.connect(root / "gap" / "db.sqlite")) as db:
                assert "Partial" in db.execute(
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
