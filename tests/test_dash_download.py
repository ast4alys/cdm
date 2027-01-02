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
    clip = (Path(__file__).parent / "fixtures/sabr/video.mp4").read_bytes()
    for n in range(1, 6):
        bodies[f"/epoch{n}.mp4"] = clip
    def period(number, start=None):
        time = f' start="PT{start}S" duration="PT1S"' if start is not None else ""
        return (f'<Period{time}><AdaptationSet contentType="video"><Representation bandwidth="100">'
                f'<SegmentList startNumber="{number}" duration="1"><SegmentURL media="epoch{number}.mp4"/>'
                '</SegmentList></Representation></AdaptationSet></Period>').encode()
    def live_window(number, final=False):
        root = b"<MPD>" if final else b'<MPD type="dynamic" minimumUpdatePeriod="PT0.1S">'
        return root + period(number) + b"</MPD>"
    bodies["/periods.mpd"] = b"<MPD>" + period(1, 0) + period(2, 1) + b"</MPD>"
    bodies["/broken-period.mpd"] = bodies["/periods.mpd"].replace(b"epoch2.mp4", b"absent.mp4")
    updates = {"/poll.mpd": [live_window(1), live_window(1), live_window(2, True)],
               "/gap.mpd": [live_window(1), live_window(4, True)]}
    def timed_window(number, final=False):
        start = number - 1
        return (live_window(number, final)
                .replace(f'startNumber="{number}" duration="1">'.encode(),
                         f'><SegmentTimeline><S t="{start}" d="1"/></SegmentTimeline>'.encode()))

    updates["/timeline.mpd"] = [timed_window(1), timed_window(2, True)]
    bodies.update({path: values[0] for path, values in updates.items()})
    bodies["/refresh-gap.mpd"] = live_window(1)
    bodies["/refresh-gap.mpd?token=fresh"] = live_window(4, True)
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
            if self.path == "/denied.mpd" or (
                    self.path == "/refresh-gap.mpd" and counts.get(self.path, 0) > 0):
                self.send_error(403)
                return
            if self.path == "/audio.m4a" and fail_audio:
                self.send_error(500)
                return
            if not head:
                counts[self.path] = counts.get(self.path, 0) + 1
            data = bodies[self.path]
            if self.path in updates:
                snapshots = updates[self.path]
                data = snapshots[min(counts.get(self.path, 1) - 1, len(snapshots) - 1)]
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

            for source, result_code, captured in (("periods", 0, 2), ("poll", 0, 2),
                                                  ("timeline", 0, 2), ("gap", -13, 1)):
                epoch_counts = [counts.get(f"/epoch{n}.mp4", 0) for n in range(1, 6)]
                folder = root / source
                rc, error = attempt(folder, "/definitely/missing", manifest=f"/{source}.mpd")
                assert rc == result_code, (source, rc, error)
                fetched = [counts.get(f"/epoch{n}.mp4", 0) - epoch_counts[n - 1] for n in range(1, 6)]
                assert fetched == [1] * captured + [0] * (5 - captured), (source, fetched)
                with closing(sqlite3.connect(folder / "db.sqlite")) as db:
                    destination = Path(db.execute("SELECT dest_path FROM downloads").fetchone()[0])
                assert destination.stat().st_size > 0
                ffprobe = shutil.which("ffprobe")
                if ffprobe:
                    frames = subprocess.check_output([ffprobe, "-v", "error", "-count_packets",
                        "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0", str(destination)], text=True)
                    input_frames = subprocess.check_output([ffprobe, "-v", "error", "-count_packets",
                        "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0",
                        str(Path(__file__).parent / "fixtures/sabr/video.mp4")], text=True)
                    assert int(frames.strip()) == captured * int(input_frames.strip()), (source, frames)
            broken = root / "broken-period"
            rc, error = attempt(broken, "/definitely/missing", manifest="/broken-period.mpd")
            assert rc != 0, error
            assert (broken / "output.mp4").stat().st_size == 0
            refreshed = root / "refresh-gap"
            before = counts["/epoch1.mp4"]
            rc, error = attempt(refreshed, "/definitely/missing", "dash-refresh-after-error",
                                manifest="/refresh-gap.mpd")
            assert rc == -13, (rc, error)
            assert counts["/epoch1.mp4"] == before + 1
            assert counts.get("/epoch4.mp4", 0) == 0
            with closing(sqlite3.connect(refreshed / "db.sqlite")) as db:
                destination, stored_url = db.execute("SELECT dest_path, url FROM downloads").fetchone()
            assert Path(destination).stat().st_size > 0
            assert "token=fresh" not in stored_url
            missing = root / "missing"
            rc, _ = attempt(root / "live", "/definitely/missing", manifest="/live.mpd")
            assert rc == -9, "unnumbered, untimed dynamic lists have no stable cursor"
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
            adaptations = bodies["/main.mpd"].split(b"<Period>", 1)[1].split(b"</Period>", 1)[0]
            bodies["/paired-periods.mpd"] = b"<MPD>" + b"".join(
                f'<Period start="PT{index}S" duration="PT1S">'.encode()
                + adaptations + b"</Period>" for index in range(2)
            ) + b"</MPD>"
            paired = root / "paired-periods"
            rc, error = attempt(paired, "/definitely/missing", manifest="/paired-periods.mpd")
            assert rc == 0, error
            with closing(sqlite3.connect(paired / "db.sqlite")) as db:
                joined, companion = db.execute("SELECT dest_path, companion_path FROM downloads").fetchone()
            assert companion == "" and Path(joined).read_bytes()[4:8] == b"ftyp"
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
