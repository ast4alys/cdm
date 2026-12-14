# SPDX-License-Identifier: MIT
"""Exercise opt-in queue post-actions through the Windows daemon."""

from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time

from test_daemon_lifecycle_windows import isolated_environment
from test_windows_http import Origin, add, http_origin, until, update_default_queue, wait_for_state
from test_windows_state import command, running_daemon


def queue_state(database):
    with closing(sqlite3.connect(database)) as db:
        return db.execute(
            "SELECT post_action_pending_since, post_action_fired FROM queues WHERE id=1"
        ).fetchone()


def read(path):
    return path.read_text(encoding="utf-8") if path.exists() else ""


def check_actions(executable, fixture, root, server, origin):
    env = isolated_environment(root)
    env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1", CDM_TEST_DENY_POWER_ACTIONS="1")
    env["PATH"] = os.pathsep.join((str(root), str(executable.parent), env["PATH"]))
    output = Path(env["DOWNLOADMGR_ROOT"])
    output.mkdir()
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    transcript = root / "daemon.txt"
    log = Path(env["CDM_STATE_HOME"]) / "daemon.log"
    marker = root / "received argv.txt"
    tool = root / "queue tool \u6d4b.exe"
    shutil.copyfile(fixture, tool)
    arguments = ["", "two words", 'embedded"quote', "trailing slash \\",
                 r"C:\folder\another\file", "&|<>^;%PATH%"]
    # Quote the executable and marker as Windows paths, and use CRT argv syntax
    # for the rest. The same argv must also round-trip when found through PATH.
    command_line = f'"{tool}" post-action "{marker}" ' + subprocess.list2cmdline(arguments)
    expected = "".join(arg + "\n" for arg in arguments)
    assert len(command_line.encode()) < 512

    with running_daemon(executable, env, transcript, cwd=root):
        assert update_default_queue(executable, env, action=b"invalid") == b"\x03"
        assert update_default_queue(executable, env, action=b"command") == b"\x03"
        assert update_default_queue(executable, env, action=b"command",
                                    action_arg=command_line.encode()) == b"\0"
        first = add(executable, env, origin + "/first.bin", output)
        wait_for_state(executable, env, first, "DONE")
        time.sleep(6)
        assert not marker.exists() and queue_state(database) == (0, 0)

        active = add(executable, env, origin + "/gated.bin", output)
        assert server.first_request.wait(8), "queued download did not start"
        command(executable, env, "config", "set", "post_actions.allow_command", "true")
        time.sleep(6)
        wait_for_state(executable, env, active, "ACTIVE")
        assert not marker.exists() and queue_state(database) == (0, 0)

        server.release.set()
        wait_for_state(executable, env, active, "DONE")
        until(lambda: read(marker) == expected, "queue command did not receive the expected argv")
        assert queue_state(database)[1] == 1
        # The unchanged queue must not launch the command a second time.
        time.sleep(1)
        assert read(marker) == expected

    with running_daemon(executable, env, transcript, cwd=root):
        time.sleep(1)
        assert queue_state(database)[1] == 1 and read(marker) == expected
        added = add(executable, env, origin + "/another.bin", output)
        wait_for_state(executable, env, added, "DONE")
        until(lambda: read(marker) == expected * 2, "new queue cycle did not run the command")
        assert queue_state(database)[1] == 1

        path_command = f'"{tool.stem}" post-action "{marker}" ' + subprocess.list2cmdline(arguments)
        assert update_default_queue(executable, env, action=b"command",
                                    action_arg=path_command.encode()) == b"\0"
        until(lambda: read(marker) == expected * 3, "queue command was not found through PATH")

        missing = b'"missing queue fixture.exe" private-fixture-arg'
        assert update_default_queue(executable, env, action=b"command", action_arg=missing) == b"\0"
        missing_log = "Queue 1 post-action command failed (error 2)"
        until(lambda: missing_log in read(log), "missing executable diagnostic absent")

        for name in ("sleep", "shutdown"):
            command(executable, env, "config", "set", f"post_actions.allow_{name}", "true")
            assert update_default_queue(executable, env, action=name.encode()) == b"\0"
            failure = f"Queue 1 post-action {name} failed (error 5)"
            until(lambda: failure in read(log), f"mocked {name} denial was not reported")
            assert queue_state(database)[1] == 1
            time.sleep(1)
            assert read(log).count(failure) == 1

        content = read(log)
        assert content.count(missing_log) == 1
        assert "private-fixture-arg" not in content
        assert read(marker) == expected * 3
    assert "queue-command-fixture-" not in read(transcript)


def main():
    executable, fixture = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm actions \u6d4b ", dir=executable.parent) as tmp:
        with http_origin(Origin) as (server, origin):
            check_actions(executable, fixture, Path(tmp), server, origin)


if __name__ == "__main__":
    main()
