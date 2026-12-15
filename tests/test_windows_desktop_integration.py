# SPDX-License-Identifier: MIT
"""Exercise login and daemon-owned desktop integration without changing the shell."""

import ctypes as C
from ctypes import wintypes as W
from pathlib import Path
import msvcrt
import shutil
import struct
import sys
import tempfile
import uuid
import winreg

from test_daemon_lifecycle_windows import isolated_environment, win_function
from test_windows_browser_install import delete_tree
from test_windows_http import BODY, Origin, add, http_origin, until, wait_for_state
from test_windows_state import check_db, command, running_daemon
from test_windows_youtube_context import connect, exchange


RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
RUN_VALUE = "cdm-daemon"
TRAY_WINDOW_CLASS = "cdm.daemon.tray"
TRAY_TEST_SELECT = 0x8002  # WM_APP + 2, enabled only by the shell fixture
MSG_HELLO = 41
MSG_SUBSCRIBE_V2 = 34
MSG_STATUS_EVENT_V2 = 33

user = C.WinDLL("user32", use_last_error=True)
user.FindWindowExW.argtypes = W.HWND, W.HWND, W.LPCWSTR, W.LPCWSTR
user.FindWindowExW.restype = W.HWND
user.GetWindowThreadProcessId.argtypes = W.HWND, C.POINTER(W.DWORD)
user.GetWindowThreadProcessId.restype = W.DWORD
user.RegisterWindowMessageW.argtypes = (W.LPCWSTR,)
user.RegisterWindowMessageW.restype = W.UINT
user.PostMessageW.argtypes = W.HWND, W.UINT, W.WPARAM, W.LPARAM
user.PostMessageW.restype = W.BOOL
peek_pipe = win_function(
    "PeekNamedPipe", W.BOOL, W.HANDLE, W.LPVOID, W.DWORD,
    C.POINTER(W.DWORD), C.POINTER(W.DWORD), C.POINTER(W.DWORD),
)


def test_autostart(executable, env):
    fixture_id = uuid.uuid4().hex
    root = rf"Software\cdm\AutostartTests\{fixture_id}"
    env = dict(env, CDM_TEST_AUTOSTART_REGISTRY=fixture_id)
    # Fail closed if the executable was built without the registry fixture.
    invalid = command(executable, dict(env, CDM_TEST_AUTOSTART_REGISTRY="invalid"),
                      "daemon", "status", success=False)
    assert "Invalid login registry fixture ID" in invalid.stderr, invalid

    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, root):
        try:
            assert "Autostart: disabled" in command(executable, env, "daemon", "status").stdout
            assert "Autostart: disabled" in command(executable, env, "daemon", "disable").stdout
            key_path = root + "\\" + RUN_KEY
            with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key_path) as key:
                winreg.SetValueEx(key, "Unrelated", 0, winreg.REG_SZ, "keep")
            for _ in range(2):
                assert "Autostart: enabled" in command(executable, env, "daemon", "enable").stdout
                with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path) as key:
                    assert winreg.QueryValueEx(key, RUN_VALUE) == (
                        f'"{executable}" daemon', winreg.REG_SZ,
                    )
            assert "Autostart: enabled" in command(executable, env, "daemon", "status").stdout
            for _ in range(2):
                assert "Autostart: disabled" in command(executable, env, "daemon", "disable").stdout
                with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path) as key:
                    assert winreg.QueryInfoKey(key)[1] == 1
                    assert winreg.QueryValueEx(key, "Unrelated") == ("keep", winreg.REG_SZ)
            assert "Autostart: disabled" in command(executable, env, "daemon", "status").stdout
        finally:
            delete_tree(root)


def find_tray_window(pid):
    window = None
    while window := user.FindWindowExW(None, window, TRAY_WINDOW_CLASS, None):
        owner = W.DWORD()
        if user.GetWindowThreadProcessId(window, C.byref(owner)) and owner.value == pid:
            return window
    return None


def post(window, message, item=0):
    if not user.PostMessageW(window, message, item, 0):
        raise C.WinError(C.get_last_error())


def wait_for_completion_event(pipe, job):
    handle = msvcrt.get_osfhandle(pipe.fileno())
    buffer = bytearray()

    def read_events():
        ready = W.DWORD()
        if not peek_pipe(handle, None, 0, None, C.byref(ready), None):
            raise C.WinError(C.get_last_error())
        if ready.value:
            buffer.extend(pipe.read(ready.value))
        while len(buffer) >= 8:
            length, kind = struct.unpack_from("<II", buffer)
            assert length <= 32768, length
            if len(buffer) < 8 + length:
                break
            payload = bytes(buffer[8:8 + length])
            del buffer[:8 + length]
            if kind == MSG_STATUS_EVENT_V2:
                download_id, _, _, _, _, _, status = struct.unpack_from("<I4xQQQQf24s", payload)
                if str(download_id) == job and status.split(b"\0", 1)[0].lower() == b"done":
                    return True
        return False

    until(read_events, f"no IPC completion event for tray fixture job {job}")


def test_tray(executable, root, mode, notification_log):
    root.mkdir()
    env = dict(isolated_environment(root), CDM_TEST_TRAY=mode)
    downloads = Path(env["DOWNLOADMGR_ROOT"])
    downloads.mkdir()
    log = Path(env["CDM_STATE_HOME"]) / "daemon.log"

    def read_log():
        return log.read_text(encoding="utf-8", errors="replace")

    with http_origin(Origin) as (server, origin):
        with running_daemon(executable, env, root / "foreground.log") as daemon:
            window = until(lambda: find_tray_window(daemon.pid), "daemon tray window missing")
            until(lambda: read_log().count("Tray fixture: icon added") == 1,
                  "initial tray icon missing")
            taskbar = user.RegisterWindowMessageW("TaskbarCreated")
            assert taskbar
            for expected in (2, 3):
                post(window, taskbar)
                until(lambda: read_log().count("Tray fixture: icon added") == expected,
                      f"tray icon was not restored on taskbar recreation {expected - 1}")
            with connect(executable, env) as pipe:
                assert exchange(pipe, MSG_HELLO, b"", 2) == struct.pack("<H", 21)
                assert pipe.write(struct.pack("<II", 0, MSG_SUBSCRIBE_V2)) == 8
                url = origin + "/gated.bin"
                job = add(executable, env, url, downloads)
                assert server.first_request.wait(8), "download did not reach the HTTP origin"
                wait_for_state(executable, env, job, "ACTIVE")
                post(window, TRAY_TEST_SELECT, 0)  # Pause all through the tray callback.
                wait_for_state(executable, env, job, "PAUSED")
                server.release.set()
                post(window, TRAY_TEST_SELECT, 1)  # Resume all.
                wait_for_state(executable, env, job, "DONE")
                wait_for_completion_event(pipe, job)
                until(lambda: notification_log in read_log(), "notification policy was skipped")
                assert (downloads / "gated.bin").read_bytes() == BODY
            post(window, TRAY_TEST_SELECT, 2)  # Quit without a GUI client.
            assert daemon.wait(timeout=8) == 0
            assert read_log().count("Tray fixture: icon removed") == 3
    check_db(Path(env["CDM_DATA_HOME"]) / "downloads.db", [(int(job), url, "DONE")])


def main(executable):
    with tempfile.TemporaryDirectory(prefix="cdm desktop ") as temporary:
        root = Path(temporary)
        staged = root / "安装 tray"
        staged.mkdir()
        for dll in executable.parent.glob("*.dll"):
            shutil.copy2(dll, staged / dll.name)
        executable = Path(shutil.copy2(executable, staged / "cdm.exe"))
        test_autostart(executable, isolated_environment(root))
        test_tray(executable, root / "quiet", "quiet",
                  "Tray fixture: quiet time suppressed notification")
        test_tray(executable, root / "reject", "reject",
                  "Tray fixture: shell rejected notification")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True))
