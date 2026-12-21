"""Loopback-only DASH dispatch, retained-track persistence and merge smoke."""
import http.server
import json
from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading


def main(driver):
    bodies = {"/video.mp4": b"synthetic-video", "/audio.m4a": b"synthetic-audio"}
    bodies["/main.mpd"] = b"""<MPD><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><SegmentList><SegmentURL media="video.mp4"/></SegmentList></Representation></AdaptationSet><AdaptationSet contentType="audio"><Representation bandwidth="20"><SegmentList><SegmentURL media="audio.m4a"/></SegmentList></Representation></AdaptationSet></Period></MPD>"""
    bodies["/live.mpd"] = b"""<MPD type="dynamic"><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><SegmentList><SegmentURL media="video.mp4"/></SegmentList></Representation></AdaptationSet></Period></MPD>"""
    bodies["/denied.mpd"] = bodies["/main.mpd"]
    bodies["/packed.mp4"] = b"xxINITabcdefghxx"
    bodies["/packed.mpd"] = b"""<MPD><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><BaseURL>packed.mp4</BaseURL><SegmentList><Initialization range="2-5"/><SegmentURL mediaRange="6-9"/><SegmentURL mediaRange="10-13"/></SegmentList></Representation></AdaptationSet></Period></MPD>"""
    bodies["/single-file.mpd"] = b"""<MPD><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><BaseURL>packed.mp4</BaseURL><SegmentBase indexRange="6-9"><Initialization range="0-5"/></SegmentBase></Representation></AdaptationSet></Period></MPD>"""
    counts = {}
    requests = []
    not_modified = []
    fail_audio = False
    class Handler(http.server.BaseHTTPRequestHandler):
        def serve(self, head):
            requests.append((self.command, self.path, self.headers.get("Range")))
            if self.path not in bodies:
                self.send_error(404)
                return
            if self.path == "/denied.mpd":
                self.send_error(403)
                return
            if self.path == "/audio.m4a" and fail_audio:
                self.send_error(500)
                return
            if not head:
                counts[self.path] = counts.get(self.path, 0) + 1
            data = bodies[self.path]
            byte_range = self.headers.get("Range")
            if not head and self.headers.get("If-None-Match") == '"fixture-v1"':
                not_modified.append(self.path)
                self.send_response(304)
                self.end_headers()
                return
            if not head and self.path == "/packed.mp4" and byte_range:
                start, end = map(int, byte_range.removeprefix("bytes=").split("-"))
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
                data = data[start:end + 1]
            else:
                self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("ETag", '"fixture-v1"')
            self.end_headers()
            if not head:
                self.wfile.write(data)
        def do_HEAD(self): self.serve(True)
        def do_GET(self): self.serve(False)
        def log_message(self, *args): pass
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix="cdm-dash-") as temp:
            root = Path(temp) / "m\u00e9dia"
            root.mkdir()
            config = root / "config.toml"
            config.write_text("[downloads]\nmax_connections_per_download = 2\n[retry]\nmax_attempts = 0\n")
            def attempt(folder, path, control="dash", manifest="/main.mpd"):
                folder.mkdir(exist_ok=True)
                env = os.environ.copy()
                env["PATH"] = path
                env["DOWNLOADMGR_ROOT"] = str(root)
                result = subprocess.run([driver, f"http://127.0.0.1:{server.server_port}{manifest}", str(folder / "output.mp4"), str(folder / "db.sqlite"), str(config), control], env=env, cwd=folder, check=True, text=True, capture_output=True, timeout=30)
                return int(result.stdout.split()[0]), result.stderr
            def run(folder, path):
                rc, error = attempt(folder, path)
                assert rc == 0, error
                with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                    row = db.execute("select dest_path, companion_path, total_size, status, media_kind from downloads").fetchone()
                assert row[3:] == ("QUEUED", 2), row
                return row
            packed = root / "packed"
            rc, error = attempt(packed, "/definitely/missing", manifest="/packed.mpd")
            assert rc == 0, error
            with closing(sqlite3.connect(packed / "db.sqlite")) as db:
                published = db.execute("SELECT dest_path FROM downloads").fetchone()[0]
            assert Path(published).read_bytes() == b"INITabcdefgh"

            assert sorted(request for request in requests if request[1] == "/packed.mp4") == [
                ("GET", "/packed.mp4", r) for r in ("bytes=10-13", "bytes=2-5", "bytes=6-9")]
            requests.clear()

            single = root / "single"
            rc, error = attempt(single, "/definitely/missing", manifest="/single-file.mpd")
            assert rc == 0, error
            with closing(sqlite3.connect(single / "db.sqlite")) as db:
                published = db.execute("SELECT dest_path FROM downloads").fetchone()[0]
            assert Path(published).read_bytes() == bodies["/packed.mp4"]
            assert [request for request in requests if request[1] == "/packed.mp4"] == [
                ("GET", "/packed.mp4", None)]

            missing = root / "missing"
            rc, _ = attempt(root / "live", "/definitely/missing", manifest="/live.mpd")
            assert rc == -9, "dynamic DASH must fail without scheduler retries"
            with closing(sqlite3.connect(root / "live" / "db.sqlite")) as db:
                assert "dynamic MPD" in db.execute(
                    "SELECT last_error FROM downloads").fetchone()[0]
            rc, _ = attempt(root / "denied", "/definitely/missing",
                            manifest="/denied.mpd")
            assert rc == -10
            with closing(sqlite3.connect(root / "denied" / "db.sqlite")) as db:
                assert "HTTP 403" in db.execute(
                    "SELECT last_error FROM downloads").fetchone()[0]
            row = run(missing, "/definitely/missing")
            assert Path(row[0]).read_bytes() == bodies["/video.mp4"]
            assert Path(row[1]).read_bytes() == bodies["/audio.m4a"]
            assert row[2] == len(bodies["/video.mp4"]) + len(bodies["/audio.m4a"])
            assert not (missing / "output.mp4.dashparts").exists()
            if os.name == "nt":
                occupied = root / "occupied"
                occupied.mkdir()
                sentinel = occupied / "output.mp4.audio.m4a"
                sentinel.write_bytes(b"unrelated companion")
                row = run(occupied, "/definitely/missing")
                assert Path(row[1]) != sentinel
                assert Path(row[1]).read_bytes() == bodies["/audio.m4a"]
                assert sentinel.read_bytes() == b"unrelated companion"
            # A completed video remains resumable while audio failed.
            partial = root / "partial"
            fail_audio = True
            before = counts.get("/video.mp4", 0)
            rc, _ = attempt(partial, "/definitely/missing")
            assert rc != 0
            assert (any(partial.glob(".cdm-media-*/video.mp4.hlsstate")) if os.name == "nt"
                    else (partial / "output.mp4.dashparts/video.mp4.hlsstate").exists())
            assert counts["/video.mp4"] == before + 1
            fail_audio = False
            row = run(partial, "/definitely/missing")
            assert counts["/video.mp4"] == before + 2 and not_modified == ["/video.mp4"]
            assert Path(row[1]).read_bytes() == bodies["/audio.m4a"]
            for control in ("dash-pause", "dash-cancel"):
                folder = root / control
                before = counts.get("/main.mpd", 0)
                rc, _ = attempt(folder, "/definitely/missing", control)
                assert rc != 0 and counts.get("/main.mpd", 0) == before
                if control == "dash-cancel":
                    assert not (folder / "output.mp4.dashparts").exists()
                else:
                    run(folder, "/definitely/missing")
            context = root / "context"
            fail_audio = True
            rc, _ = attempt(context, "/definitely/missing", "dash-context")
            fail_audio = False
            assert rc != 0
            with closing(sqlite3.connect(context / "db.sqlite")) as db:
                assert db.execute("select cookie, requires_browser_context from downloads").fetchone() == ("", 1)
            before = counts["/main.mpd"]
            rc, _ = attempt(context, "/definitely/missing")
            assert rc == -5 and counts["/main.mpd"] == before
            fixtures = Path(__file__).parent / "fixtures"
            v, a = fixtures / "sabr" / "video.mp4", fixtures / "sabr" / "audio.m4a"
            bodies["/video.mp4"], bodies["/audio.m4a"] = v.read_bytes(), a.read_bytes()
            row = run(root / "merged", "/definitely/missing")
            assert row[1] == ""
            assert Path(row[0]).read_bytes()[4:8] == b"ftyp"
            assert row[2] == Path(row[0]).stat().st_size
            ffprobe = shutil.which("ffprobe")
            if ffprobe:
                streams = subprocess.check_output(
                    [ffprobe, "-v", "error", "-show_entries", "stream=codec_type",
                     "-of", "csv=p=0", row[0]], text=True, timeout=10,
                ).splitlines()
                assert sorted(streams) == ["audio", "video"], streams
            vp9, opus = fixtures / "remux" / "video.webm", fixtures / "sabr" / "audio.webm"
            bodies["/video.mp4"], bodies["/audio.m4a"] = vp9.read_bytes(), opus.read_bytes()
            bodies["/main.mpd"] = bodies["/main.mpd"].replace(
                b'contentType="video"', b'mimeType="video/webm"').replace(
                b'contentType="audio"', b'mimeType="audio/webm"')
            row = run(root / "native-webm", "/definitely/missing")
            output = Path(row[0])
            assert row[1] == "" and output.suffix == ".webm"
            assert output.read_bytes().startswith(b"\x1a\x45\xdf\xa3")
            if ffprobe:
                codecs = subprocess.check_output([ffprobe, "-v", "error", "-show_entries",
                    "stream=codec_name", "-of", "csv=p=0", row[0]], text=True, timeout=10)
                assert sorted(codecs.splitlines()) == ["opus", "vp9"]
            bodies["/captions.srt"] = b"1\n00:00:00,000 --> 00:00:00,200\nCaption fixture\n"
            bodies["/main.mpd"] = bodies["/main.mpd"].replace(b"</Period>", b"""
                <AdaptationSet mimeType="application/x-srt" lang="eng">
                  <Representation bandwidth="1"><SegmentList>
                    <SegmentURL media="captions.srt"/>
                  </SegmentList></Representation>
                </AdaptationSet></Period>""")
            captions = root / "native-captions"
            rc, error = attempt(captions, "/definitely/missing", "dash:s0")
            assert rc == 0, error
            with closing(sqlite3.connect(captions / "db.sqlite")) as db:
                published = db.execute("SELECT dest_path FROM downloads").fetchone()[0]
            assert Path(published).suffix == ".mkv"
            if ffprobe:
                streams = subprocess.check_output([ffprobe, "-v", "error", "-select_streams", "s",
                    "-show_entries", "stream=codec_name:stream_tags=language",
                    "-of", "csv=p=0", published], text=True, timeout=10)
                assert streams.strip() == "subrip,eng"

            bodies["/alternate.m4a"] = a.read_bytes()
            bodies["/main.mpd"] = bodies["/main.mpd"].replace(b"</Period>", b"""
                <AdaptationSet mimeType="audio/mp4" lang="jpn">
                  <Representation bandwidth="1"><SegmentList>
                    <SegmentURL media="alternate.m4a"/>
                  </SegmentList></Representation>
                </AdaptationSet></Period>""")
            folder = root / "mixed-exact-renditions"
            rc, error = attempt(folder, "/definitely/missing", "dash:v0.100|a1|s0")
            assert rc == 0, error
            with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                published = Path(db.execute("SELECT dest_path FROM downloads").fetchone()[0])
            assert published.suffix == ".mkv" and published.read_bytes().startswith(b"\x1a\x45\xdf\xa3")
            if ffprobe:
                probe = json.loads(subprocess.check_output([ffprobe, "-v", "error", "-show_streams",
                    "-of", "json", str(published)], text=True, timeout=10))
                streams = probe["streams"]
                assert [(s["codec_type"], s["codec_name"]) for s in streams] == [
                    ("video", "vp9"), ("audio", "aac"), ("subtitle", "subrip")], streams
                assert streams[1].get("tags", {}).get("language") == "jpn", streams[1]
                assert streams[2].get("tags", {}).get("language") == "eng", streams[2]

    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    main(*sys.argv[1:])
