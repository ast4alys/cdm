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
        default = root / "ffmpeg.exe"
        override = root / "configured \u6d4b.exe"
        shutil.copyfile(fixture, default)
        shutil.copyfile(fixture, override)
        source = str(root / "video \u6d4b.ts")
        audio = str(root / "audio \u6d4b.webm")
        output = root / "output \u6d4b.mp4"
        config = root / "config.toml"
        local_app_data = root / "Local AppData"
        env = dict(os.environ, PATH=str(root), LOCALAPPDATA=str(local_app_data),
                   CDM_STATE_HOME=str(root / "state"), CDM_CACHE_HOME=str(root / "cache"))
        env.pop("CDM_FIXTURE_ACCEPT_FFMPEG", None)

        def run(api, expected, available=1, tool=None, mode="", timeout=5):
            config.write_text(
                "[tools]\n" + (f"ffmpeg_path = '{tool}'\n" if tool is not None else ""),
                encoding="utf-8",
            )
            result = subprocess.run(
                [fixture, api, config, source, audio, output, str(timeout)],
                cwd=root, env=dict(env, CDM_FIXTURE_MODE=mode),
                capture_output=True, text=True, timeout=12,
            )
            assert result.returncode == 0, result
            assert result.stdout.strip() == f"{available} {available} {expected}", result
            record = root / "argv.txt"
            if not record.exists():
                return None
            args = record.read_text(encoding="utf-8").splitlines()
            record.unlink()
            expected_args = [
                "-nostdin", "-hide_banner", "-v", "error", "-y",
                "-protocol_whitelist", "file,pipe", "-format_whitelist",
                "mpegts,mov,aac,mp3", "-i", source,
            ]
            if api in ("merge", "opus"):
                formats = ("matroska,webm,opus" if api == "opus"
                           else "mpegts,mov,aac,mp3,matroska,webm,opus")
                expected_args += [
                    "-protocol_whitelist", "file,pipe", "-format_whitelist", formats,
                    "-i", audio, "-map", "0:v:0", "-map", "1:a:0",
                ]
            if api == "opus":
                expected_args += ["-c:v", "copy", "-c:a", "aac", "-b:a", "160k"]
            elif api == "merge":
                expected_args += ["-c", "copy"]
            else:
                expected_args += ["-c", "copy", "-bsf:a", "aac_adtstoasc"]
            assert args[1:] == [*expected_args, "-f", "mp4", str(output)]
            return args

        assert Path(run("cache", 0)[0]) == default
        assert Path(run("remux", 0, tool="")[0]) == default
        assert Path(run("merge", 0, tool=override)[0]) == override
        assert Path(run("opus", 0, tool=override)[0]) == override
        winget_tool = local_app_data / "Microsoft" / "WinGet" / "Links" / "ffmpeg.exe"
        winget_tool.parent.mkdir(parents=True)
        shutil.copyfile(fixture, winget_tool)
        assert Path(run("remux", 0)[0]) == default
        assert run("remux", -1, available=0, tool=root / "missing.exe") is None
        assert run("remux", -1, available=0, tool="ffmpeg.exe") is None
        assert run("remux", -1, available=0, tool=str(root) + "\\" + "x" * 4096) is None
        assert run("launch-failure", -1) is None
        (root / "previous-ffmpeg.exe").rename(default)
        env["PATH"] = ""
        assert Path(run("opus", 0)[0]) == winget_tool
        assert run("prepare", 0) is None
        winget_tool.unlink()
        assert run("remux", -1, available=0) is None
        prompt = root / "ffmpeg-prompt.txt"
        assert run("prepare", -1, available=0, tool=root / "missing.exe") is None
        assert not prompt.exists()
        assert run("prepare", -1, available=0) is None
        assert (root / "state" / "ffmpeg-consent").read_text() == "no"
        prompt.unlink()
        assert run("prepare", -1, available=0) is None
        assert not prompt.exists()
        env["PATH"] = str(root)
        assert run("remux", 7, mode="failure")
        assert run("pre-cancel", -2) is None
        for api, code, mode, timeout in (
            ("cancel", -2, "hold", 5), ("pause", -2, "hold", 5),
            ("remux", 124, "hold", 2), ("remux", 0, "exit", 5),
        ):
            assert run(api, code, mode=mode, timeout=timeout)
            output.unlink()
            for name in ("parent.pid", "child.pid"):
                marker = root / name
                pid = int(marker.read_text(encoding="ascii"))
                process = open_process(0x100000, False, pid)  # SYNCHRONIZE
                if process:
                    try:
                        assert wait_process(process, 0) == 0, pid
                    finally:
                        close_handle(process)
                marker.unlink()

        args = ["", "quoted \"text\"", "trailing\\", "\u6d4b with spaces"]
        record = root / "scanner argv.txt"
        command = " ".join(["clean", argument(record), *(argument(value) for value in args)])
        result = subprocess.run(
            [scanner_fixture, "api", scanner_fixture, command, output, "0", root / "unused"],
            cwd=root, capture_output=True, text=True, timeout=10,
        )
        assert result.returncode == 0, result
        assert record.read_text(encoding="utf-8").splitlines() == [*args, str(output)]
        check_gui(fixture, override, root)


if __name__ == "__main__":
    main()
