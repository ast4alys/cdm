#!/usr/bin/env python3
"""Daemon-side media catalogs and selected HLS download, using loopback only."""

import http.server
import json
import os
from pathlib import Path
import pty
import shutil
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time

REQUESTS = []
PAIRED = {}
LOW = b"not-a-real-ts-low-quality" * 512
HIGH = b"not-a-real-ts-high-quality" * 512
MASTER = b"""#EXTM3U
#EXT-X-STREAM-INF:BANDWIDTH=1000,RESOLUTION=640x360,CODECS=\"avc1.42e01e\"
/low.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=2000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f\"
/high.m3u8
"""
LOW_PLAYLIST = b"""#EXTM3U
#EXT-X-VERSION:3
#EXT-X-TARGETDURATION:2
#EXT-X-MEDIA-SEQUENCE:0
#EXTINF:1.0,
/low.ts
#EXT-X-ENDLIST
"""
HIGH_PLAYLIST = LOW_PLAYLIST.replace(b"/low.ts", b"/high.ts")
LOW_PLAYLIST = LOW_PLAYLIST.replace(
    b"#EXT-X-ENDLIST", b"#EXTINF:1.0,\n/low-part-two.ts\n#EXT-X-ENDLIST"
)
MPD = b"""<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" mediaPresentationDuration=\"PT2S\">
 <Period><AdaptationSet contentType=\"video\" mimeType=\"video/mp4\">
  <Representation id=\"low\" bandwidth=\"1000\" width=\"640\" height=\"360\" codecs=\"avc1.42e01e\">
   <SegmentTemplate timescale=\"1\" duration=\"1\" initialization=\"/low-init.mp4\" media=\"/low-$Number$.m4s\"/>
  </Representation>
  <Representation id=\"high\" bandwidth=\"2000\" width=\"1280\" height=\"720\" codecs=\"avc1.4d401f\">
   <SegmentTemplate timescale=\"1\" duration=\"1\" initialization=\"/high-init.mp4\" media=\"/high-$Number$.m4s\"/>
  </Representation>
 </AdaptationSet><AdaptationSet contentType=\"audio\" mimeType=\"audio/mp4\" lang=\"en\">
  <Representation id=\"audio\" bandwidth=\"128000\" codecs=\"mp4a.40.2\">
   <SegmentTemplate timescale=\"1\" duration=\"1\" initialization=\"/audio-init.mp4\" media=\"/audio-$Number$.m4s\"/>
  </Representation>
 </AdaptationSet><AdaptationSet contentType="text" mimeType="text/vtt" lang="fr">
  <Representation id="captions" bandwidth="100"><BaseURL>/captions.vtt</BaseURL><SegmentBase/></Representation>
 </AdaptationSet></Period>
</MPD>
"""
CLI_MPD = b"""<MPD type="static" mediaPresentationDuration="PT1S"><Period>
  <AdaptationSet mimeType="video/mp4">
    <Representation bandwidth="1000"><SegmentList><SegmentURL media="/selected.mp4"/></SegmentList></Representation>
    <Representation bandwidth="2000"><SegmentList><SegmentURL media="/other.mp4"/></SegmentList></Representation>
  </AdaptationSet>
  <AdaptationSet mimeType="audio/mp4" lang="en">
    <Representation bandwidth="128000"><SegmentList><SegmentURL media="/selected.m4a"/></SegmentList></Representation>
  </AdaptationSet>
  <AdaptationSet mimeType="application/x-srt" lang="fr">
    <Representation bandwidth="100"><SegmentList><SegmentURL media="/captions.srt"/></SegmentList></Representation>
  </AdaptationSet>
</Period></MPD>"""


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def payload(self):
        path = self.path.split("?", 1)[0]
        return {
            **PAIRED,
            "/master.m3u8": MASTER,
            "/low.m3u8": LOW_PLAYLIST,
            "/high.m3u8": HIGH_PLAYLIST,
            "/low.ts": LOW,
            "/low-part-two.ts": LOW,
            "/high.ts": HIGH,
            "/manifest.mpd": MPD,
        }.get(path)

    def do_HEAD(self):
        data = self.payload()
        if data is None:
            self.send_response(404)
            self.end_headers()
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Accept-Ranges", "bytes")
        self.end_headers()

    def do_GET(self):
        if self.path.startswith("/cli.mpd") and self.headers.get("X-Manifest-Test") != "allowed":
            self.send_error(403)
            return
        if self.path == "/embedded.m3u8":
            if self.headers.get("Referer") != "https://geo.dailymotion.com/":
                self.send_error(403)
                return
            self.send_response(302)
            self.send_header("Location", "/master.m3u8?embedded")
            self.end_headers()
            return
        data = self.payload()
        if data is None:
            self.send_response(404)
            self.end_headers()
            return
        REQUESTS.append(self.path)
        start, end = 0, len(data) - 1
        requested = self.headers.get("Range")
        if requested and requested.startswith("bytes="):
            bounds = requested[6:].split("-", 1)
            start = int(bounds[0])
            if bounds[1]:
                end = min(int(bounds[1]), end)
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
        else:
            self.send_response(200)
        payload = data[start:end + 1]
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Accept-Ranges", "bytes")
        self.end_headers()
        if self.path == "/low-part-two.ts":
            # Keep one segment in flight while its parallel batch reports progress.
            midpoint = len(payload) // 2
            self.wfile.write(payload[:midpoint])
            self.wfile.flush()
            time.sleep(0.8)
            payload = payload[midpoint:]
        self.wfile.write(payload)


def exact(peer, length):
    data = b""
    while len(data) < length:
        chunk = peer.recv(length - len(data))
        assert chunk, "unexpected IPC EOF"
        data += chunk
    return data


def request(peer, kind, payload):
    peer.sendall(struct.pack("=II", len(payload), kind) + payload)


def offer(peer, url, request_id, cookie, video="", referrer="", audio_url=""):
    payload = json.dumps({"request_id": request_id, "url": url,
                          "filename": request_id + ".m3u8", "kind": "hls" if url.endswith("m3u8") else "dash",
                          "cookie": cookie, "referrer": referrer, "hls_audio_url": audio_url, "selection": {"video": video, "audio": "", "subtitle": ""}}).encode()
    request(peer, 80, payload)
    raw = exact(peer, 4888)
    offer_id = struct.unpack_from("=I", raw, 0)[0]
    assert offer_id, raw[:32]
    return offer_id


def media_info(peer, offer_id):
    request(peer, 79, struct.pack("=I", offer_id))
    return json_reply(peer)


def json_reply(peer):
    length = struct.unpack("=I", exact(peer, 4))[0]
    assert 0 < length <= 32768
    return json.loads(exact(peer, length))


def check_direct_manifest(runtime, base, root_path):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
        peer.settimeout(15)
        peer.connect(str(runtime / "cdm.sock"))
        url = base + "/manifest.mpd?direct=1#player"
        request(peer, 98, json.dumps({"url": url}).encode())
        info = json_reply(peer)
        assert info["status"] == "ready", info
        assert [track["id"] for track in info["variants"]] == ["v0.1000", "v1.2000"], info
        assert [track["id"] for track in info["audio"]] == ["a0"], info
        assert [track["id"] for track in info["subtitles"]] == ["s0"], info
        assert "-init.mp4" not in json.dumps(info), info

        selected = {"video": info["variants"][0]["id"], "audio": info["audio"][0]["id"],
                    "subtitle": info["subtitles"][0]["id"]}
        request(peer, 98, json.dumps({"url": url, "selection": selected}).encode())
        validated = json_reply(peer)
        assert validated["status"] == "ready", validated
        assert validated["selection"] == "v0.1000|a0|s0", validated

        destination = root_path / "invalid-selection.mkv"
        request(peer, 99, json.dumps({"url": url, "dest_path": str(destination),
                "selection": {**selected, "video": "v0.999"}}).encode())
        assert struct.unpack("=II", exact(peer, 8)) == (2, 0)
        assert not destination.exists()


def check_cli_manifest(cdm, environment, base, root_path):
    def cli(*args):
        return subprocess.run([cdm, "cli", *args], env=environment, text=True,
                              capture_output=True, timeout=15)

    url = base + "/master.m3u8?cli=1"
    probe = cli("probe", url)
    assert probe.returncode == 0, probe.stderr
    assert "v0.1000" in probe.stdout and "v1.2000" in probe.stdout, probe.stdout
    bad = cli("add", url, str(root_path), "--video", "v0.999")
    assert bad.returncode != 0, bad.stdout
    assert "selection" in bad.stderr.lower(), bad.stderr
    assert not list(root_path.glob("master.*"))

    outcome = cli("add", url, str(root_path), "--video", "v0.1000")
    assert outcome.returncode == 0, outcome.stderr
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if any(path.read_bytes() == LOW * 2 for path in root_path.glob("master.*")
               if path.is_file()):
            break
        time.sleep(0.1)
    else:
        raise AssertionError(f"Selected HLS video never completed: {REQUESTS}")
    assert "/high.m3u8" not in REQUESTS and "/high.ts" not in REQUESTS, REQUESTS

    fixtures = Path(__file__).parent / "fixtures" / "sabr"
    PAIRED.update({"/cli.mpd": CLI_MPD, "/selected.mp4": (fixtures / "video.mp4").read_bytes(),
                   "/selected.m4a": (fixtures / "audio.m4a").read_bytes(),
                   "/captions.srt": b"1\n00:00:00,000 --> 00:00:00,200\nCaption fixture\n"})
    dash = base + "/cli.mpd"
    headers = ("--header", "X-Manifest-Test: allowed")
    assert cli("probe", dash).returncode != 0
    probe = cli("probe", dash, *headers)
    assert probe.returncode == 0, probe.stderr
    assert all(track_id in probe.stdout for track_id in ("v0.1000", "a0", "s0")), probe.stdout
    outcome = cli("add", dash, str(root_path), *headers,
                  "--video", "v0.1000", "--audio", "a0", "--subtitle", "s0")
    assert outcome.returncode == 0, outcome.stderr
    deadline = time.monotonic() + 15
    output = root_path / "cli.mkv"
    while not output.exists() and time.monotonic() < deadline:
        time.sleep(0.1)
    assert output.read_bytes().startswith(b"\x1a\x45\xdf\xa3"), REQUESTS
    assert all(path in REQUESTS for path in ("/selected.mp4", "/selected.m4a", "/captions.srt")), REQUESTS
    assert "/other.mp4" not in REQUESTS, REQUESTS


def main(cdm, cli_only=False):
    with tempfile.TemporaryDirectory(prefix="cdm-media-selection-") as root:
        root_path = Path(root)
        runtime = root_path / "runtime"
        runtime.mkdir(mode=0o700)
        environment = os.environ.copy()
        environment.update({"HOME": root, "XDG_RUNTIME_DIR": str(runtime),
                            "DOWNLOADMGR_ROOT": root})
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        master, slave = pty.openpty()
        daemon = subprocess.Popen([cdm, "daemon"], stdin=slave,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  env=environment)
        os.close(slave)
        try:
            deadline = time.monotonic() + 10
            while not (runtime / "cdm.sock").exists() and time.monotonic() < deadline:
                assert daemon.poll() is None, "daemon exited"
                time.sleep(0.05)
            base = f"http://127.0.0.1:{server.server_port}"
            if cli_only:
                check_cli_manifest(cdm, environment, base, root_path)
                return
            check_direct_manifest(runtime, base, root_path)
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
                peer.settimeout(15)
                peer.connect(str(runtime / "cdm.sock"))
                offer_id = offer(peer, base + "/master.m3u8", "selected-low",
                                 "secret-cookie-value", video="v0.1000")
                info = media_info(peer, offer_id)
                assert info["status"] == "ready", info
                assert info["selection"] == "v0.1000", info
                assert len(info["variants"]) == 2, info
                assert info["variants"][0]["height"] == 360, info
                encoded = json.dumps(info)
                assert "low.m3u8" not in encoded and "secret-cookie-value" not in encoded
                assert all("url" not in track and "uri" not in track
                           for group in ("variants", "audio", "subtitles")
                           for track in info[group]), info
                destination = root_path / "selected-low.ts"
                confirmation = json.dumps({"offer_id": offer_id, "dest_path": str(destination),
                    "selection": {"video": "v0.1000", "audio": "", "subtitle": ""}}).encode()
                request(peer, 81, confirmation)
                result, download_id = struct.unpack("=II", exact(peer, 8))
                assert result == 0 and download_id, (result, download_id)
                request(peer, 16, struct.pack("=I", download_id))  # Browser progress
                exact(peer, 1336)
                request(peer, 34, b"")  # Rich progress
                while True:
                    size, kind = struct.unpack("=II", exact(peer, 8))
                    payload = exact(peer, size)
                    if kind != 33:
                        continue
                    identifier, received, total, speed, eta, fraction = struct.unpack_from(
                        "=I4xQQQQf", payload
                    )
                    assert identifier == download_id
                    assert received < 2 * len(LOW), "transfer finished before showing an estimate"
                    if speed > 0 and 0 < eta < 60 and 0 < fraction < 1:
                        assert total == 0
                        break
            deadline = time.monotonic() + 15
            status = None
            while time.monotonic() < deadline:
                with sqlite3.connect(root_path / ".local/share/cdm/downloads.db") as db:
                    row = db.execute("SELECT status,cookie FROM downloads WHERE id=?",
                                     (download_id,)).fetchone()
                    status = row[0] if row else None
                    assert row[1] == "", row
                if status in ("DONE", "ERROR", "CANCELED"):
                    break
                time.sleep(0.1)
            assert status == "DONE", status
            assert destination.read_bytes() == LOW * 2
            assert "/low.m3u8" in REQUESTS and "/low.ts" in REQUESTS, REQUESTS
            assert "/high.m3u8" not in REQUESTS and "/high.ts" not in REQUESTS, REQUESTS

            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
                peer.settimeout(15)
                peer.connect(str(runtime / "cdm.sock"))
                offer_id = offer(peer, base + "/manifest.mpd", "dash-info",
                                 "another-secret", video="v1.2000")
                info = media_info(peer, offer_id)
                assert info["status"] == "ready", info
                assert info["selection"] == "v1.2000", info
                assert len(info["variants"]) == 2 and len(info["audio"]) == 1, info
                assert info["audio"][0]["supported"] is True, info
                assert all(track["supported"] for track in info["variants"])
                assert "high-$Number$.m4s" not in json.dumps(info)
                assert "another-secret" not in json.dumps(info)
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
                peer.settimeout(15)
                peer.connect(str(runtime / "cdm.sock"))
                offer_id = offer(peer, base + "/embedded.m3u8", "embed", "")
                rejected = media_info(peer, offer_id)
                assert rejected["status"] == "error", rejected
                offer_id = offer(peer, base + "/embedded.m3u8", "embed-public-origin",
                                 "", referrer="https://geo.dailymotion.com/")
                info = media_info(peer, offer_id)
                assert info["status"] == "ready", info
                assert [track["height"] for track in info["variants"]] == [360, 720]
                assert "geo.dailymotion" not in json.dumps(info)
            fixtures = Path(__file__).parent / "fixtures" / "sabr"
            for name, filename in (("picture", "video.mp4"), ("sound", "audio.m4a")):
                data = (fixtures / filename).read_bytes()
                moof = data.index(b"moof") - 4
                PAIRED[f"/{name}-init.mp4"] = data[:moof]
                PAIRED[f"/{name}.m4s"] = data[moof:]
                PAIRED[f"/{name}.m3u8"] = (
                    f'#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n'
                    f'#EXT-X-MAP:URI="{name}-init.mp4"\n#EXTINF:1,\n'
                    f'{name}.m4s\n#EXT-X-ENDLIST\n').encode()
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
                peer.settimeout(15)
                peer.connect(str(runtime / "cdm.sock"))
                offer_id = offer(peer, base + "/picture.m3u8", "paired", "",
                                 audio_url=base + "/sound.m3u8")
                info = media_info(peer, offer_id)
                assert info["mp4_output"] and info["status"] == "automatic", info
                output = root_path / "Embedded episode.mp4"
                request(peer, 81, json.dumps({"offer_id": offer_id, "dest_path": str(output),
                        "selection": {"video": "", "audio": "", "subtitle": ""}}).encode())
                result, download_id = struct.unpack("=II", exact(peer, 8))
                assert result == 0 and download_id
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                if output.is_file() and output.stat().st_size:
                    break
                time.sleep(0.1)
            assert output.read_bytes()[4:8] == b"ftyp"
            if shutil.which("ffprobe"):
                streams = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries",
                            "stream=codec_type,height", "-of", "json", str(output)])
                tracks = json.loads(streams)["streams"]
                assert [(t["codec_type"], t.get("height")) for t in tracks] == [
                    ("video", 16), ("audio", None)], tracks
        finally:
            daemon.send_signal(signal.SIGTERM)
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=3)
            os.close(master)
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:] == ["--cli"])
