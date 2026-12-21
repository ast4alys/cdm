# SPDX-License-Identifier: MIT
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from test_daemon_lifecycle_windows import close_handle, open_process, wait_process
from test_windows_scanner import argument


def check_gui(fixture, gui, root):
    env = dict(os.environ)
    # This stale value must be replaced in the popup's environment only.
    env["CDM_BROWSER_READY_HANDLE"] = "bogus"

    def invoke(api, number, **overrides):
        start = time.monotonic()
        result = subprocess.run([fixture, api, gui, str(number)], cwd=root,
                                env=dict(env, **overrides), capture_output=True,
                                text=True, timeout=10)
        assert result.returncode == 0 and result.stderr == "", result
        return int(result.stdout.strip()), time.monotonic() - start

    for mode, expected in (("valid", 21), ("mismatch", 20), ("malformed", -1),
                           ("bad-exit", -1), ("large", -1), ("timeout", -1)):
        code, elapsed = invoke("gui-probe", 1000, CDM_FIXTURE_PROBE=mode)
        assert code == expected, (mode, code)
        if mode == "timeout":
            assert elapsed < 3, elapsed

    code, elapsed = invoke("gui-popup", 7, CDM_FIXTURE_POPUP="early")
    assert code != 0 and elapsed < 3, (code, elapsed)
    (root / "popup.pid").unlink()
    code, elapsed = invoke("gui-popup", 7, CDM_FIXTURE_POPUP="hold")
    assert code != 0 and 4.8 <= elapsed < 8, (code, elapsed)
    for name in ("popup.pid", "child.pid"):
        marker = root / name
        pid = int(marker.read_text(encoding="ascii"))
        process = open_process(0x100000, False, pid)
        if process:
            try:
                assert wait_process(process, 0) == 0, pid
            finally:
                close_handle(process)
        marker.unlink()

    code, elapsed = invoke("gui-popup", 7, CDM_FIXTURE_POPUP="ready-hold")
    assert code == 0 and elapsed < 3, (code, elapsed)
    process = open_process(0x100000, False, int((root / "popup.pid").read_bytes()))
    assert process, "ready popup did not outlive launcher"
    try:
        assert wait_process(process, 0) == 258
        assert wait_process(process, 5000) == 0
    finally:
        close_handle(process)


def main():
    fixture = Path(sys.argv[1]).resolve()
    scanner_fixture = Path(sys.argv[2]).resolve()
    with tempfile.TemporaryDirectory(prefix="cdm tools \u6d4b ", dir=fixture.parent) as tmp:
        root = Path(tmp)
        output = root / "output \u6d4b.mp4"

        args = ["", "quoted \"text\"", "trailing\\", "\u6d4b with spaces"]
        record = root / "scanner argv.txt"
        command = " ".join(["clean", argument(record), *(argument(value) for value in args)])
        result = subprocess.run(
            [scanner_fixture, "api", scanner_fixture, command, output, "0", root / "unused"],
            cwd=root, capture_output=True, text=True, timeout=10,
        )
        assert result.returncode == 0, result
        assert record.read_text(encoding="utf-8").splitlines() == [*args, str(output)]
        unicode_gui = root / "popup \u6d4b.exe"
        shutil.copyfile(fixture, unicode_gui)
        check_gui(fixture, unicode_gui, root)


if __name__ == "__main__":
    main()
