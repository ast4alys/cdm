"""Loopback-only DASH dispatch, retained-track persistence and merge smoke."""
import http.server
from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading


def main(driver, tool_fixture=None):
    bodies = {"/video.mp4": b"synthetic-video", "/audio.m4a": b"synthetic-audio"}
    bodies["/main.mpd"] = b"""<MPD><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><SegmentList><SegmentURL media="video.mp4"/></SegmentList></Representation></AdaptationSet><AdaptationSet contentType="audio"><Representation bandwidth="20"><SegmentList><SegmentURL media="audio.m4a"/></SegmentList></Representation></AdaptationSet></Period></MPD>"""
    bodies["/live.mpd"] = b"""<MPD type="dynamic"><Period><AdaptationSet contentType="video"><Representation bandwidth="100"><SegmentList><SegmentURL media="video.mp4"/></SegmentList></Representation></AdaptationSet></Period></MPD>"""
    bodies["/denied.mpd"] = bodies["/main.mpd"]
    counts = {}
    fail_audio = False
    class Handler(http.server.BaseHTTPRequestHandler):
        def serve(self, head):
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
                env["CDM_FIXTURE_MODE"] = "partial"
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
            assert counts["/video.mp4"] == before + 1, "resumed video redownloaded"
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
            tool = root / "tools"
            tool.mkdir()
            if os.name == "nt":
                shutil.copyfile(tool_fixture, tool / "ffmpeg.exe")
            else:
                (tool / "ffmpeg").write_text("#!/bin/sh\nexit 7\n")
                (tool / "ffmpeg").chmod(0o700)
            row = run(root / "failed-tool", str(tool))
            assert Path(row[0]).read_bytes() == bodies["/video.mp4"] and Path(row[1]).read_bytes() == bodies["/audio.m4a"]
            assert not list((root / "failed-tool").glob(".cdm-media-*"))
            ffmpeg = shutil.which("ffmpeg")
            if ffmpeg:
                v, a = root / "video.mp4", root / "audio.m4a"
                subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", "color=c=black:s=16x16:d=0.25", "-c:v", "mpeg4", str(v)], check=True, capture_output=True, timeout=10)
                subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", "sine=duration=0.25", "-c:a", "aac", str(a)], check=True, capture_output=True, timeout=10)
                bodies["/video.mp4"], bodies["/audio.m4a"] = v.read_bytes(), a.read_bytes()
                row = run(root / "merged", os.environ.get("PATH", ""))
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
                row = run(root / "real-tracks-no-tool", "/definitely/missing")
                assert Path(row[0]).read_bytes() == v.read_bytes()
                assert Path(row[1]).read_bytes() == a.read_bytes()
            else:
                print("SKIP real DASH merge: ffmpeg missing")
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    main(*sys.argv[1:])
