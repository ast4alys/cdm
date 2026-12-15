# SPDX-License-Identifier: MIT
"""Exercise Windows Native Messaging against the production named-pipe daemon."""

from contextlib import contextmanager
import json
from pathlib import Path
from queue import Empty, Queue
import struct
import subprocess
import sys
import tempfile
import threading
import time

from test_daemon_lifecycle_windows import close_handle, isolated_environment, open_process, wait_process
from test_native_host_protocol import check_frame_boundaries, decode_frames, frame
from test_windows_http import Origin, connect, exchange, http_origin, until, wait_for_state
from test_windows_state import command, status
from test_windows_youtube_context import confirm


HELLO = {"type": "hello", "protocol": 1, "browser": "chromium"}


def encode(message):
    return frame(json.dumps(message, ensure_ascii=False).encode())


@contextmanager
def browser(host, env, cwd):
    with subprocess.Popen([host], env=env, cwd=cwd, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def send(browser_process, data):
    browser_process.stdin.write(data)
    browser_process.stdin.flush()


def read_replies(stream, replies):
    try:
        while prefix := stream.read(4):
            assert len(prefix) == 4, "trailing bytes on protocol stdout"
            length, = struct.unpack("<I", prefix)
            assert 0 < length <= 1024 * 1024, prefix
            replies.put(decode_frames(prefix + stream.read(length))[0])
        replies.put(None)
    except Exception as error:
        replies.put(error)


def expect(replies, kind, **fields):
    seen = []
    deadline = time.monotonic() + 9
    while time.monotonic() < deadline:
        try:
            reply = replies.get(timeout=max(0, deadline - time.monotonic()))
        except Empty:
            break
        if isinstance(reply, Exception):
            raise reply
        assert reply is not None, seen
        if reply["type"] == kind and all(reply.get(key) == value for key, value in fields.items()):
            return reply
        seen.append(reply)
    raise AssertionError((kind, fields, seen))


@contextmanager
def messaging(host, env, root):
    with browser(host, env, root) as process:
        replies = Queue()
        output = threading.Thread(target=read_replies, args=(process.stdout, replies), daemon=True)
        output.start()
        send(process, encode(HELLO))
        expect(replies, "hello", daemon_version=21)
        yield process, replies

        process.stdin.close()
        assert process.wait(timeout=3) == 0, process.stderr.read()
        output.join(timeout=3)
        assert not output.is_alive(), "host stdout never closed"
        while (reply := replies.get_nowait()) is not None:
            assert isinstance(reply, dict), reply


def register(process, replies, request_id, url="https://example.invalid/file"):
    send(process, encode({"type": "download_offer", "request_id": request_id,
                          "url": url, "filename": "café.bin"}))
    return expect(replies, "offer_registered", request_id=request_id)["offer_id"]


def dismiss(executable, env, offer_id):
    with connect(executable, env) as pipe:
        assert exchange(pipe, 15, struct.pack("<I", offer_id), 1) == b"\x00"


def concurrent_input(executable, host, env, root):
    with messaging(host, env, root) as (process, replies):
        # Register through the host, then dismiss through a separate daemon connection.
        request_id = "offer-café"
        offer_id = register(process, replies, request_id)
        pending = encode({"type": "unsupported", "request_id": "after-event"})
        send(process, pending[:6])
        dismiss(executable, env, offer_id)
        expect(replies, "offer_state", request_id=request_id, state="dismissed")
        send(process, pending[6:])
        expect(replies, "error", request_id="after-event")


def popup_recovery(executable, host, env, root):
    cases = (("missing", {"CDM_GUI_BINARY": str(root / "missing.exe")}),
             ("mismatch", {"CDM_FIXTURE_PROBE": "mismatch"}),
             ("early", {"CDM_FIXTURE_POPUP": "early"}),
             ("timeout", {"CDM_FIXTURE_POPUP": "hold"}))
    for request_id, overrides in cases:
        with messaging(host, dict(env, **overrides), root) as (process, replies):
            register(process, replies, request_id)
            expect(replies, "error", request_id=request_id)
            expect(replies, "offer_state", request_id=request_id, state="dismissed")

    with http_origin(Origin) as (_, origin):
        with messaging(host, dict(env, CDM_FIXTURE_POPUP="hold"), root) as (process, replies):
            offer_id = register(process, replies, "confirmed", origin + "/confirmed.bin")
            dest = Path(env["DOWNLOADMGR_ROOT"]) / "confirmed.bin"
            with connect(executable, env) as pipe:
                download_id = confirm(pipe, offer_id, dest)
            expect(replies, "error", request_id="confirmed")
            # Offer GET still carries the confirmed job after popup failure.
            with connect(executable, env) as pipe:
                offer = exchange(pipe, 13, struct.pack("<I", offer_id), 4888)
            assert struct.unpack_from("<II8xi", offer) == (offer_id, download_id, 1)
            wait_for_state(executable, env, str(download_id), "DONE")


def reconnect(executable, host, env, root):
    with messaging(host, env, root) as (process, replies):
        offer_id = register(process, replies, "reconnect")
        send(process, encode({"type": "unsupported", "request_id": "popup-returned"}))
        expect(replies, "error", request_id="popup-returned")
    with messaging(host, env, root) as (process, replies):
        assert register(process, replies, "reconnect") == offer_id
        dismiss(executable, env, offer_id)
        expect(replies, "offer_state", request_id="reconnect", state="dismissed")


def check_desktop_launcher(executable, env, root):
    marker = root / "desktop.pid"
    for args in ([], ["gui"], ["ui"]):
        result = subprocess.run([executable, *args], cwd=root, env=env,
                                capture_output=True, timeout=5)
        assert result.returncode == 0 and result.stdout == b"", result
        until(lambda: marker.is_file() and marker.stat().st_size > 0,
              "normal desktop launch never entered the GUI fixture")
        process = open_process(0x100000, False, int(marker.read_bytes()))
        if process:
            try:
                assert wait_process(process, 3000) == 0
            finally:
                close_handle(process)
        marker.unlink()
    result = subprocess.run([executable, "gui"], cwd=root,
                            env=dict(env, CDM_GUI_BINARY=Path(env["CDM_GUI_BINARY"]).name),
                            capture_output=True, timeout=5)
    assert result.returncode != 0 and not marker.exists(), result


def check_expired_offer(executable, host, fixture, gui, env, root):
    with messaging(host, env, root) as (process, replies):
        offer_id = register(process, replies, "expired")
    # Restart discards the daemon's in-memory offers. Use that now-missing ID
    # to exercise the real UI's expired-offer error path without waiting for the TTL.
    command(executable, env, "daemon", "restart")
    with connect(executable, env) as pipe:
        assert not any(exchange(pipe, 13, struct.pack("<I", offer_id), 4888))
    start = time.monotonic()
    result = subprocess.run([fixture, "gui-popup", gui, str(offer_id)], cwd=root,
                            env=env, capture_output=True, timeout=8)
    assert result.returncode == 0 and int(result.stdout) == -1, result
    assert time.monotonic() - start < 5, "expired offer waited for readiness timeout"


def broken_stdout(host, env, root):
    with browser(host, env, root) as process:
        process.stdout.close()
        # Keep stdin open with a partial frame behind the request that writes stdout.
        send(process, encode({"type": "unsupported"}) + frame(b"{}")[:-1])
        assert process.wait(timeout=3) != 0, "host stayed alive after stdout broke"


def main(executable, host, fixture, gui=None):
    with tempfile.TemporaryDirectory(prefix="cdm-native-host-") as directory:
        root = Path(directory)
        env = isolated_environment(root)
        env.update(CDM_GUI_BINARY=fixture, CDM_FIXTURE_DESKTOP="1", CDM_FIXTURE_POPUP="ready")
        Path(env["DOWNLOADMGR_ROOT"]).mkdir()
        assert "Daemon: not running" in status(executable, env)
        try:
            # The first hello starts the sibling daemon from an unrelated cwd.
            # Strict decoding and captured pipe EOF also check child stdio isolation.
            concurrent_input(executable, host, env, root)
            check_frame_boundaries(host, env)
            broken_stdout(host, env, root)
            check_desktop_launcher(executable, env, root)
            popup_recovery(executable, host, env, root)
            reconnect(executable, host, env, root)
            if gui:
                check_expired_offer(executable, host, fixture, gui, env, root)
            with connect(executable, env) as pipe:
                assert exchange(pipe, 41, b"", 2) == struct.pack("<H", 21)
        finally:
            if "Daemon: running" in status(executable, env):
                command(executable, env, "daemon", "stop")


if __name__ == "__main__":
    main(*(str(Path(arg).resolve()) for arg in sys.argv[1:]))
