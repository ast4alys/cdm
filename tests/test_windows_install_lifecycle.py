# SPDX-License-Identifier: MIT
"""Exercise installer actions with a real daemon and isolated registrations."""

from contextlib import closing
import ctypes
from pathlib import Path
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import uuid
import winreg
from unittest import TestCase

from test_daemon_lifecycle_windows import isolated_environment
from test_windows_browser_install import (
    FIREFOX_ID, HOST, KEYS, delete_tree, deny_file_replacement, registry_fixture,
)
from test_windows_desktop_integration import RUN_KEY, RUN_VALUE
from test_windows_http import add, http_origin, list_rows, until, wait_for_state
from test_windows_http_recovery import ETAG, SEGMENTED, RecoveryOrigin, chunks, configure_origin
from test_windows_state import command, running_daemon


def copy_install(cdm, host, target):
    target.mkdir()
    for dll in cdm.parent.glob("*.dll"):
        shutil.copy2(dll, target)
    shutil.copy2(host, target / "cdm_native_host.exe")
    return Path(shutil.copy2(cdm, target / "cdm.exe"))


def test_quiesce(quiesce, installed, foreign, root, env):
    for name in ("cdm-gui.exe", "cdm_native_host.exe"):
        path = installed.parent / name
        if not path.exists():
            shutil.copy2(installed, path)
        with deny_file_replacement(path):
            assert quiesce(str(installed.parent)) != 0, name
    host = installed.with_name("cdm_native_host.exe")
    with subprocess.Popen([host], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as process:
        # A native host with a live browser pipe stays mapped even when it has
        # no open handle denying DELETE sharing.
        assert quiesce(str(installed.parent)) != 0
        assert process.poll() is None
        process.communicate(timeout=5)
    assert quiesce(str(installed.parent)) == 0

    with running_daemon(foreign, env, root / "foreign.log") as process:
        assert quiesce(str(installed.parent)) == 0
        assert process.poll() is None

    downloads = Path(env["DOWNLOADMGR_ROOT"])
    downloads.mkdir(exist_ok=True)
    config = Path(env["CDM_CONFIG_HOME"]) / "config.toml"
    config.parent.mkdir(exist_ok=True)
    config.write_text("[downloads]\nmax_concurrent = 2\n", encoding="utf-8")
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    with http_origin(RecoveryOrigin) as (server, origin):
        server.request_lock = threading.Lock()
        server.requests = []
        with running_daemon(installed, env, root / "installed.log") as process:
            configure_origin(server)
            completed = add(installed, env, origin + "/complete.bin", downloads)
            wait_for_state(installed, env, completed, "DONE")
            configure_origin(server, gate=True)
            pending = add(installed, env, origin + "/gated.bin", downloads)
            until(lambda: any(row[0] == pending and row[2] not in ("0%", "?")
                              for row in list_rows(installed, env, "ACTIVE")),
                  "no progress in the active upgrade fixture")
            assert quiesce(str(installed.parent)) == 0
            assert process.wait(timeout=2) == 0
            assert not server.release.is_set()

        # Exercise the same checkpoint/reopen path after replacing cdm.exe.
        checkpoint = {start + done for start, _, done in chunks(database, pending)
                      if done and start + done < len(SEGMENTED)}
        assert checkpoint
        shutil.copy2(foreign, installed)
        with server.request_lock:
            server.requests.clear()
        server.release.set()
        with running_daemon(installed, env, root / "reopened.log"):
            command(installed, env, "cli", "resume", pending)
            wait_for_state(installed, env, pending, "DONE")
        assert checkpoint <= {request[0] for request, tag in server.requests
                              if request and tag == ETAG}, server.requests
        for name in ("complete.bin", "gated.bin"):
            assert (downloads / name).read_bytes() == SEGMENTED
        with closing(sqlite3.connect(database)) as db:
            assert db.execute("SELECT id,status FROM downloads ORDER BY id").fetchall() == [
                (int(completed), "DONE"), (int(pending), "DONE"),
            ]
    assert config.is_file()


def test_cleanup(cleanup, installed, foreign, root, env):
    login_id = uuid.uuid4().hex
    login_root = rf"Software\cdm\AutostartTests\{login_id}"
    with registry_fixture() as (browser_id, browser_root):
        clean_env = dict(env, CDM_TEST_AUTOSTART_REGISTRY=login_id,
                         CDM_TEST_BROWSER_REGISTRY=browser_id)
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, login_root):
            try:
                for browser, extension in (("chrome", "a" * 32), ("firefox", FIREFOX_ID)):
                    command(installed, clean_env, "browser", "install", f"--{browser}",
                            "--id", extension)
                command(installed, clean_env, "daemon", "enable")
                config = Path(env["CDM_CONFIG_HOME"])
                chrome = config / "browser" / "chrome" / (HOST + ".json")
                firefox = config / "browser" / "firefox" / (HOST + ".json")
                with (winreg.OpenKey(winreg.HKEY_CURRENT_USER, login_root + "\\" + RUN_KEY,
                                     access=winreg.KEY_READ | winreg.KEY_WRITE) as login,
                      winreg.OpenKey(winreg.HKEY_CURRENT_USER, browser_root + "\\" + KEYS["chrome"]
                                     + rf"\NativeMessagingHosts\{HOST}",
                                     access=winreg.KEY_READ | winreg.KEY_WRITE) as chrome_key,
                      winreg.OpenKey(winreg.HKEY_CURRENT_USER, browser_root + "\\" + KEYS["firefox"]
                                     + rf"\NativeMessagingHosts\{HOST}",
                                     access=winreg.KEY_READ | winreg.KEY_WRITE) as firefox_key):
                    owned_login = winreg.QueryValueEx(login, RUN_VALUE)
                    original = firefox.read_bytes()
                    changed = json.loads(original)
                    changed["path"] = str(foreign.with_name("cdm_native_host.exe"))
                    firefox.write_text(json.dumps(changed), encoding="utf-8")
                    winreg.SetValueEx(login, RUN_VALUE, 0, winreg.REG_SZ, f'"{foreign}" daemon')
                    winreg.SetValueEx(chrome_key, "Unrelated", 0, winreg.REG_SZ, "keep")
                    os.environ.update(CDM_TEST_AUTOSTART_REGISTRY=login_id,
                                      CDM_TEST_BROWSER_REGISTRY=browser_id)
                    try:
                        assert cleanup(str(installed.parent)) == 0
                        assert firefox.is_file()
                        assert winreg.QueryValueEx(firefox_key, "")[0] == str(firefox)
                        assert winreg.QueryValueEx(login, RUN_VALUE)[0] == f'"{foreign}" daemon'
                        assert not chrome.exists()
                        with TestCase().assertRaises(FileNotFoundError):
                            winreg.QueryValueEx(chrome_key, "")
                        assert winreg.QueryValueEx(chrome_key, "Unrelated")[0] == "keep"

                        firefox.write_bytes(original)
                        foreign_manifest = root / "foreign.json"
                        foreign_manifest.write_bytes(original)
                        winreg.SetValueEx(firefox_key, "", 0, winreg.REG_SZ, str(foreign_manifest))
                        winreg.SetValueEx(login, RUN_VALUE, 0, owned_login[1], owned_login[0])
                        assert cleanup(str(installed.parent)) == 0
                        assert firefox.is_file() and foreign_manifest.is_file()
                        assert winreg.QueryValueEx(firefox_key, "")[0] == str(foreign_manifest)
                        assert "Autostart: disabled" in command(
                            installed, clean_env, "daemon", "status").stdout
                    finally:
                        del os.environ["CDM_TEST_AUTOSTART_REGISTRY"]
                        del os.environ["CDM_TEST_BROWSER_REGISTRY"]
            finally:
                delete_tree(login_root)


def main(cdm, host):
    script = Path(__file__).resolve().parents[1] / "packaging/windows/build-lifecycle.ps1"
    with tempfile.TemporaryDirectory(prefix="cdm setup ") as temporary:
        root = Path(temporary)
        helper = root / "cdm-lifecycle.dll"
        subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                        "-File", script, "-Out", root, "-Test"], check=True, timeout=45)
        dll = ctypes.WinDLL(str(helper))
        try:
            quiesce, cleanup = dll.CdmTestQuiesce, dll.CdmTestCleanup
            for function in (quiesce, cleanup):
                function.argtypes = [ctypes.c_wchar_p]
                function.restype = ctypes.c_int
            installed = copy_install(cdm, host, root / "installed ü")
            foreign = copy_install(cdm, host, root / "foreign")
            env = isolated_environment(root)
            test_quiesce(quiesce, installed, foreign, root, env)
            test_cleanup(cleanup, installed, foreign, root, env)
        finally:
            ctypes.windll.kernel32.FreeLibrary(ctypes.c_void_p(dll._handle))


if __name__ == "__main__":
    main(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
