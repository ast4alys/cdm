# SPDX-License-Identifier: MIT
"""Exercise browser registration through the Windows dispatcher in a scratch key."""

from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid
import winreg


HOST = "org.cdm.browser"
KEYS = {
    "chrome": r"Software\Google\Chrome",
    "chromium": r"Software\Chromium",
    "firefox": r"Software\Mozilla",
    "edge": r"Software\Microsoft\Edge",
}
VIEWS = (winreg.KEY_WOW64_32KEY, winreg.KEY_WOW64_64KEY)
FIREFOX_ID = json.loads(
    (Path(__file__).resolve().parents[1] / "browser/firefox/manifest.json").read_text("utf-8")
)["browser_specific_settings"]["gecko"]["id"]


def delete_tree(path):
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, path) as key:
        for _ in range(winreg.QueryInfoKey(key)[0]):
            delete_tree(path + "\\" + winreg.EnumKey(key, 0))
    winreg.DeleteKey(winreg.HKEY_CURRENT_USER, path)


@contextmanager
def registry_fixture():
    fixture_id = uuid.uuid4().hex
    path = rf"Software\cdm\BrowserRegistrationTests\{fixture_id}"
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, path):
        try:
            yield fixture_id, path
        finally:
            delete_tree(path)


@contextmanager
def deny_file_replacement(path):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = (
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    )
    create.restype = wintypes.HANDLE
    close = kernel.CloseHandle
    close.argtypes = (wintypes.HANDLE,)
    close.restype = wintypes.BOOL
    # Allow the installer to read the current manifest, while blocking rename.
    handle = create(str(path), 0x80000000, 1, None, 3, 0, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        close(handle)


def exercise(cdm, host, root, fixture_id, registry):
    staged = root / "cdm 安装"
    staged.mkdir()
    for dll in cdm.parent.glob("*.dll"):
        shutil.copy2(dll, staged / dll.name)
    cdm = Path(shutil.copy2(cdm, staged / "cdm.exe"))
    sibling = staged / "cdm_native_host.exe"
    cwd = root / "browser cwd"
    cwd.mkdir()
    shutil.copy2(host, cwd / sibling.name)
    config = root / "配置 state"
    env = dict(os.environ, CDM_CONFIG_HOME=str(config),
               CDM_TEST_BROWSER_REGISTRY=fixture_id)

    def call(action, browser, extension=None, error=None, fixture=fixture_id):
        args = [cdm, "browser", action, f"--{browser}"]
        if extension is not None:
            args.extend(["--id", extension])
        environment = dict(env, CDM_TEST_BROWSER_REGISTRY=fixture)
        result = subprocess.run(args, cwd=cwd, env=environment, timeout=10,
                                capture_output=True)
        if error is None:
            assert result.returncode == 0, result
        else:
            assert result.returncode != 0 and error in result.stderr, result

    def key_path(browser):
        return registry + "\\" + KEYS[browser] + rf"\NativeMessagingHosts\{HOST}"

    def default_value(browser, view):
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path(browser),
                                access=winreg.KEY_READ | view) as key:
                return winreg.QueryValueEx(key, "")
        except FileNotFoundError:
            return None

    def manifest(browser):
        return config / "browser" / browser / (HOST + ".json")

    def check(browser, extension):
        path = manifest(browser)
        for view in VIEWS:
            assert default_value(browser, view) == (str(path), winreg.REG_SZ)
        data = json.loads(path.read_text("utf-8"))
        assert (data["name"], data["path"], data["type"]) == (HOST, str(sibling), "stdio")
        if browser == "firefox":
            assert data["allowed_extensions"] == [extension]
            assert "allowed_origins" not in data
        else:
            assert data["allowed_origins"] == [f"chrome-extension://{extension}/"]
            assert "allowed_extensions" not in data
        return path

    # Check that the supplied executable has the test adapter before installing.
    call("uninstall", "chrome", fixture="invalid",
         error=b"Invalid browser registration fixture ID")
    call("install", "chrome", "a" * 32, error=b"must be executable beside")
    assert not manifest("chrome").exists()
    assert default_value("chrome", VIEWS[0]) is None

    shutil.copy2(host, sibling)
    extensions = {"chrome": "a" * 32, "chromium": "b" * 32,
                  "firefox": FIREFOX_ID, "edge": "c" * 32}
    for browser, extension in extensions.items():
        call("install", browser, extension)
    for browser, extension in extensions.items():
        check(browser, extension)

    chrome = manifest("chrome")
    original = chrome.read_bytes()
    call("install", "chrome", extensions["chrome"])
    assert chrome.read_bytes() == original

    with deny_file_replacement(chrome):
        call("install", "chrome", "d" * 32, error=b"Could not write browser manifest")
    assert chrome.read_bytes() == original
    assert not list(chrome.parent.glob("*.tmp.*"))
    check("chrome", extensions["chrome"])

    # Repair a registration whose selected manifest is missing.
    chrome.unlink()
    call("install", "chrome", "d" * 32)
    check("chrome", "d" * 32)

    # Uninstall also clears an owned stale pointer and preserves other values.
    chrome.unlink()
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path("chrome"),
                        access=winreg.KEY_SET_VALUE) as key:
        winreg.SetValueEx(key, "Unrelated", 0, winreg.REG_SZ, "keep")
    call("uninstall", "chrome")
    call("uninstall", "chrome")
    assert default_value("chrome", VIEWS[0]) is None
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path("chrome")) as key:
        assert winreg.QueryValueEx(key, "Unrelated") == ("keep", winreg.REG_SZ)

    call("install", "chrome", "a" * 32)
    call("uninstall", "chrome")
    assert not chrome.exists()
    assert default_value("chrome", VIEWS[1]) is None
    for browser in ("chromium", "edge", "firefox"):
        check(browser, extensions[browser])

    # An unexpected target remains foreign even when the path goes stale.
    foreign = root / "foreign.json"
    foreign.write_text('{"name":"org.cdm.browser","path":"foreign.exe"}', encoding="utf-8")
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path("chrome"),
                        access=winreg.KEY_SET_VALUE) as key:
        winreg.SetValueEx(key, "", 0, winreg.REG_SZ, str(foreign))
    call("uninstall", "chrome", error=b"unrecognized --chrome registry value")
    assert foreign.is_file()
    foreign.unlink()
    call("install", "chrome", "a" * 32, error=b"unrecognized --chrome registry value")
    assert default_value("chrome", VIEWS[0]) == (str(foreign), winreg.REG_SZ)
    assert not chrome.exists()

    # Even a matching registry path requires an owned manifest before removal.
    edge = manifest("edge")
    edge.write_text('{"name":"org.cdm.browser","path":"foreign.exe"}', encoding="utf-8")
    call("uninstall", "edge", error=b"unrecognized manifest")
    assert edge.exists()
    assert default_value("edge", VIEWS[0]) == (str(edge), winreg.REG_SZ)
    for browser in ("brave", "opera", "vivaldi"):
        call("install", browser, "a" * 32, error=b"registration is unavailable")


if __name__ == "__main__":
    cdm_exe, host_exe = (Path(arg).resolve(strict=True) for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm-browser-install-") as temp:
        with registry_fixture() as (fixture_id, registry):
            exercise(cdm_exe, host_exe, Path(temp), fixture_id, registry)
