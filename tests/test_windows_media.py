# SPDX-License-Identifier: MIT
"""Run media recovery and scanning through the Windows daemon."""

from collections import Counter
from contextlib import closing
from http.server import BaseHTTPRequestHandler
import os
from pathlib import Path
import sqlite3
import sys
import tempfile

from test_daemon_lifecycle_windows import isolated_environment
from test_windows_http import add, http_origin, until, wait_for_state
from test_windows_http_recovery import status_events
from test_windows_scanner import assert_exited, row, scanner_settings, subscribe
from test_windows_state import command, running_daemon


PLAYLIST = b"""#EXTM3U
#EXT-X-TARGETDURATION:1
#EXTINF:1,
first.ts
#EXTINF:1,
last.ts
#EXT-X-ENDLIST
"""
MPD = b"""<MPD><Period>
<AdaptationSet contentType="video"><Representation bandwidth="100">
<SegmentList><SegmentURL media="video.mp4"/></SegmentList>
</Representation></AdaptationSet>
<AdaptationSet contentType="audio"><Representation bandwidth="20">
<SegmentList><SegmentURL media="audio.m4a"/></SegmentList>
</Representation></AdaptationSet>
</Period></MPD>"""

TRACKS = {"first.ts": b"first segment", "last.ts": b"last segment",
          "video.mp4": b"synthetic video", "audio.m4a": b"synthetic audio"}


class MediaOrigin(BaseHTTPRequestHandler):
    def respond(self, head):
        leaf = self.path.rsplit("/", 1)[-1]
        if leaf.endswith(".mpd"):
            body = MPD
        elif leaf.endswith(".m3u8"):
            body = PLAYLIST
        else:
            body = TRACKS.get(leaf)
        if body is None:
            self.send_error(404)
            return
        if not head:
            self.server.requests.append(leaf)
            if leaf == "last.ts":
                self.server.first_request.set()
                if not self.server.release.wait(15):
                    return
        try:
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("ETag", '"fixture-v1"')
            self.end_headers()
            if not head:
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def do_HEAD(self):
        self.respond(True)

    def do_GET(self):
        self.respond(False)

    def log_message(self, *_):
        pass


class MediaCase:
    def __init__(self, executable, scanner, tool, root, server, origin):
        self.executable, self.scanner, self.tool = executable, scanner, tool
        self.root, self.server, self.origin = root, server, origin
        self.env = isolated_environment(root)
        self.env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1",
                        PATH=str(executable.parent) + os.pathsep + self.env["PATH"])
        self.output = Path(self.env["DOWNLOADMGR_ROOT"])
        self.output.mkdir(parents=True)
        self.config = Path(self.env["CDM_CONFIG_HOME"]) / "config.toml"
        self.config.parent.mkdir()
        self.database = Path(self.env["CDM_DATA_HOME"]) / "downloads.db"
        self.marker = root / "scanner argv.txt"
        self.gate = root / "release scanner"
        self.server.requests.clear()

    def configure(self, ffmpeg=None):
        path = ffmpeg if ffmpeg is not None else self.root / "missing ffmpeg.exe"
        self.config.write_text(
            f"[tools]\nffmpeg_path = '{path}'\n"
            "[downloads]\nmax_connections_per_download = 1\n"
            "[retry]\nmax_attempts = 0\n",
            encoding="utf-8",
        )

    def daemon(self, name, *, expected_exit=0, **overrides):
        return running_daemon(self.executable, {**self.env, **overrides},
                              self.root / f"{name}.log", cwd=self.root,
                              expected_exit=expected_exit)

    def subscribe(self):
        return subscribe(self.executable, self.env)

    def scan(self, mode, *args):
        scanner_settings(self.executable, self.env, self.scanner, mode, self.marker, *args)

    def add(self, name):
        return add(self.executable, self.env, f"{self.origin}/{name}", self.output)

    def cli(self, verb, job):
        command(self.executable, self.env, "cli", verb, job)

    def state(self, job):
        return row(self.database, job)

    def requests(self):
        return Counter(self.server.requests)

    def terminal(self, pipe, job, state="DONE", event="Done", *, received=None):
        buffer, events = (bytearray(), []) if received is None else received
        until(lambda: status_events(pipe, job, buffer, events, event),
              f"job {job} did not emit {event}")
        wait_for_state(self.executable, self.env, job, state)
        status_events(pipe, job, buffer, events, event)
        assert events.count(event) == 1, events
        assert events.count("Done") == int(event == "Done"), events

    def scanned_path(self):
        return self.marker.read_text(encoding="utf-8").strip() if self.marker.exists() else ""

    def assert_history(self, job):
        with closing(sqlite3.connect(self.database)) as db:
            rows = db.execute("SELECT id, status FROM downloads").fetchall()
        assert rows == [(int(job), "DONE")], rows

    def assert_tracks(self, job, state, primary, audio, error=""):
        paths = self.state(job)
        assert paths == (state, str(primary), str(audio), error), paths
        assert primary.read_bytes() == TRACKS["video.mp4"]
        assert audio.read_bytes() == TRACKS["audio.m4a"]


def check_pause_restart(case):
    case.configure()
    case.server.first_request.clear()
    case.server.release.clear()
    try:
        with case.daemon("before-pause"), case.subscribe() as pipe:
            case.scan("clean")
            job = case.add("resume.m3u8")
            assert case.server.first_request.wait(8), "last segment was never requested"
            case.cli("pause", job)
            case.terminal(pipe, job, "PAUSED", "Paused")
            assert not case.marker.exists()
            assert case.requests() == {"resume.m3u8": 1, "first.ts": 1, "last.ts": 1}
    finally:
        case.server.release.set()
    case.server.requests.clear()

    with case.daemon("after-pause"), case.subscribe() as pipe:
        case.cli("resume", job)
        case.terminal(pipe, job)
        path = case.output / "resume.m3u8"
        assert case.state(job) == ("DONE", str(path), "", ""), case.state(job)
        assert path.read_bytes() == TRACKS["first.ts"] + TRACKS["last.ts"]
        assert case.requests() == {"resume.m3u8": 1, "last.ts": 1}
        assert case.scanned_path() == str(path)
    case.assert_history(job)


def check_sql_rollback(case):
    case.configure()
    # Fail the path/identity update after both staged files have been moved.
    with case.daemon("sql-failure"), case.subscribe() as pipe:
        case.scan("clean")
        with closing(sqlite3.connect(case.database)) as db, db:
            db.execute("CREATE TRIGGER reject_media BEFORE UPDATE OF windows_companion_identity "
                       "ON downloads BEGIN SELECT RAISE(ABORT, 'fixture'); END")
        job = case.add("sql.mpd")
        case.terminal(pipe, job, "ERROR", "Error")
        reservation = case.output / "sql.mpd"
        assert case.state(job) == ("ERROR", str(reservation), "", "")
        assert reservation.read_bytes() == b""
        assert not list(case.output.glob("*.mp4*"))
        assert not case.marker.exists()
    with closing(sqlite3.connect(case.database)) as db, db:
        assert db.execute("SELECT count(*) FROM windows_media_publications").fetchone() == (0,)
        db.execute("DROP TRIGGER reject_media")
    before = case.requests()
    with case.daemon("sql-retry"), case.subscribe() as pipe:
        case.cli("resume", job)
        case.terminal(pipe, job)
        primary = case.output / "sql.mp4"
        audio = case.output / "sql.mp4.audio.m4a"
        case.assert_tracks(job, "DONE", primary, audio)
        assert case.requests() - before == {"sql.mpd": 1}
        assert case.scanned_path() == str(audio)
    case.assert_history(job)


def crash_after_publication(case):
    case.configure()
    primary = case.output / "crash.mp4"
    occupied = case.output / "crash.mp4.audio.m4a"
    occupied.write_bytes(b"neighbor's audio")
    with case.daemon("crash-before-scan", expected_exit=33,
                     CDM_TEST_MEDIA_PUBLISH="crash-committed"):
        case.scan("gate-companion", case.gate)
        job = case.add("crash.mpd")
    state, path, audio, error = case.state(job)
    assert (state, path, error) == ("QUEUED", str(primary), ""), case.state(job)
    audio = Path(audio)
    assert audio.parent == case.output and audio != occupied
    case.assert_tracks(job, "QUEUED", primary, audio)
    assert not case.marker.exists()
    return job, primary, audio, occupied


def check_committed_recovery(case):
    job, primary, audio, occupied = crash_after_publication(case)
    before = case.requests()
    with case.daemon("recover-before-scan"), case.subscribe() as pipe:
        scan_args = [str(case.gate), str(primary), str(case.gate), str(audio)]
        until(lambda: case.scanned_path().splitlines() == scan_args,
              "the recovered companion did not reach the scanner")
        wait_for_state(case.executable, case.env, job, "ACTIVE")
        assert case.state(job)[0] == "QUEUED"
        buffer, events = bytearray(), []
        assert not status_events(pipe, job, buffer, events, "Done"), events
        case.gate.touch()
        case.terminal(pipe, job, received=(buffer, events))
        case.assert_tracks(job, "DONE", primary, audio)
        assert case.requests() == before
        assert occupied.read_bytes() == b"neighbor's audio"
        assert not list(case.output.glob(".cdm-media-*"))
    case.assert_history(job)


def check_missing_companion(case):
    job, primary, audio, occupied = crash_after_publication(case)
    audio.unlink()
    before = case.requests()
    # Hold recovery until the event subscription is connected.
    with closing(sqlite3.connect(case.database)) as db, db:
        db.execute("UPDATE downloads SET status='PAUSED' WHERE id=?", (job,))
    with case.daemon("recover-missing-companion"), case.subscribe() as pipe:
        case.cli("resume", job)
        case.terminal(pipe, job, "ERROR", "Error")
        assert case.state(job) == (
            "ERROR", str(primary), str(audio), "Cannot recover media publication safely",
        ), case.state(job)
        assert not case.marker.exists() and not audio.exists()
        assert primary.read_bytes() == TRACKS["video.mp4"]
        assert occupied.read_bytes() == b"neighbor's audio"
        assert case.requests() == before


def check_scanner_failures(case):
    case.configure()
    neighbor = case.output / "neighbor.mp4"
    neighbor.write_bytes(b"neighbor's video")
    quarantine = case.output / ".quarantine"
    with case.daemon("scan-failures", CDM_TEST_SHORT_SCANNER_TIMEOUT="1"), case.subscribe() as pipe:
        case.scan("companion")
        job = case.add("reject.mpd")
        case.terminal(pipe, job, "ERROR", "Blocked by scanner")
        primary = quarantine / "reject.mp4"
        audio = quarantine / "reject.mp4.audio.m4a"
        case.assert_tracks(job, "ERROR", primary, audio, "Blocked by scanner")
        assert case.scanned_path() == str(case.output / audio.name)
        assert not (case.output / primary.name).exists() and not (case.output / audio.name).exists()

        parent, child = case.root / "scanner-parent.pid", case.root / "scanner-child.pid"
        case.scan("hold", parent, child)
        job = case.add("timeout.mpd")
        case.terminal(pipe, job, "ERROR", "Blocked by scanner")
        assert_exited(parent)
        assert_exited(child)
        case.assert_tracks(job, "ERROR", quarantine / "timeout.mp4",
                           quarantine / "timeout.mp4.audio.m4a", "Scanner timed out")

        case.marker.unlink()
        case.scan("gate-reject", case.gate)
        job = case.add("locked.mpd")
        primary = case.output / "locked.mp4"
        until(lambda: case.scanned_path().splitlines()[-1:] == [str(primary)],
              "the published video did not reach the scanner")
        with primary.open("rb"):
            case.gate.touch()
            case.terminal(pipe, job, "ERROR", "Blocked by scanner")
            case.assert_tracks(job, "ERROR", primary, quarantine / "locked.mp4.audio.m4a",
                               "Quarantine failed because the output is locked")
        assert not (quarantine / primary.name).exists()
        assert neighbor.read_bytes() == b"neighbor's video"


def check_cancel_ffmpeg(case):
    case.configure(case.tool)
    neighbor = case.output / "cancel.mp4"
    neighbor.write_bytes(b"neighbor's video")
    with case.daemon("cancel-ffmpeg", CDM_FIXTURE_MODE="hold"), case.subscribe() as pipe:
        case.scan("clean")
        job = case.add("cancel.mpd")
        parent, child = case.root / "parent.pid", case.root / "child.pid"
        until(lambda: child.exists() and child.stat().st_size, "FFmpeg child never held the output")
        staged_output = Path((case.root / "argv.txt").read_text(encoding="utf-8").splitlines()[-1])
        assert staged_output.is_file() and staged_output.parent.parent == case.output
        case.cli("cancel", job)
        case.terminal(pipe, job, "CANCELED", "Canceled")
        assert_exited(parent)
        assert_exited(child)
        assert case.state(job)[0] == "CANCELED"
        assert not case.marker.exists()
        assert list(case.output.iterdir()) == [neighbor]
        assert neighbor.read_bytes() == b"neighbor's video"


def main():
    executable, scanner, tool = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm media \u6d4b ", dir=executable.parent) as tmp:
        with http_origin(MediaOrigin) as (server, origin):
            server.requests = []
            server.release.set()
            for check in (check_pause_restart, check_sql_rollback, check_committed_recovery,
                          check_missing_companion, check_scanner_failures, check_cancel_ffmpeg):
                print(check.__name__, flush=True)
                case = MediaCase(executable, scanner, tool, Path(tmp) / check.__name__,
                                 server, origin)
                check(case)


if __name__ == "__main__":
    main()
