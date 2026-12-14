# SPDX-License-Identifier: MIT
"""Exercise native Windows scanning and the daemon completion contract."""

from contextlib import closing, contextmanager
from datetime import datetime, timedelta
from pathlib import Path
import os
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile

from test_daemon_lifecycle_windows import (
    close_handle, isolated_environment, open_process, socket_path,
    wait_named_pipe, wait_process,
)
from test_windows_http import BODY, Origin, add, http_origin, until, update_default_queue, wait_for_state
from test_windows_http_recovery import status_events
from test_windows_state import command, running_daemon


def scanner_settings(executable, env, scanner, mode, *arguments):
    command(executable, env, "config", "set", "security.scanner_command", str(scanner))
    command(executable, env, "config", "set", "security.scanner_args",
            " ".join([mode, *(argument(value) for value in arguments)]))


def argument(value):
    return "'" + str(value).replace("\\", "\\\\").replace("'", "\\'") + "'"


def row(database, job):
    with closing(sqlite3.connect(database)) as db:
        return db.execute(
            "SELECT status, dest_path, companion_path, last_error FROM downloads WHERE id=?",
            (job,),
        ).fetchone()


def assert_exited(marker):
    pid = int(marker.read_text(encoding="ascii"))
    process = open_process(0x100000, False, pid)  # SYNCHRONIZE
    if process:
        try:
            assert wait_process(process, 2000) == 0, pid
        finally:
            close_handle(process)


def check_scanner_api(fixture, scanner, env, root):
    for expected in (124, -2):
        record, parent, child = [root / f"api-{expected}-{name}.txt"
                                 for name in ("args", "parent", "child")]
        args = "hold " + " ".join(argument(value) for value in (record, parent, child))
        result = subprocess.run(
            [fixture, "api", str(scanner), args, str(root / "api output.bin"),
             str(expected), str(child)],
            env=env, capture_output=True, encoding="utf-8", timeout=10,
        )
        assert result.returncode == 0 and result.stdout.strip() == str(expected), result
        assert_exited(parent)
        assert_exited(child)

    for program, args in ((scanner, "'unterminated"), (root / "missing.exe", "")):
        result = subprocess.run(
            [fixture, "api", str(program), args, str(root / "api output.bin"),
             "-1", str(root / "unused")],
            env=env, capture_output=True, encoding="utf-8", timeout=10,
        )
        assert result.returncode == 0, result


@contextmanager
def subscribe(executable, env):
    path = socket_path(command(executable, env, "doctor").stdout)
    assert wait_named_pipe(path, 3000)
    with open(path, "r+b", buffering=0) as pipe:
        assert pipe.write(struct.pack("<II", 0, 8)) == 8  # MSG_SUBSCRIBE
        yield pipe


def expect_terminal(executable, env, pipe, job, state, terminal):
    # Wait on the open subscription before querying the persisted state.
    buffer, events = bytearray(), []
    until(lambda: status_events(pipe, job, buffer, events, terminal),
          f"missing {terminal} event for job {job}")
    wait_for_state(executable, env, job, state)
    assert events.count("Done") == (1 if terminal == "Done" else 0), events
    return events


def check_cli_scans(executable, env, root, output, scanner, database, origin):
    args_file = root / "args \u6d4b.txt"
    quarantine = output / ".quarantine"
    transcript = root / "scan.txt"
    with running_daemon(executable, env, transcript), subscribe(executable, env) as pipe:
        special = ["two words", 'embedded"quote', "ends with \\", ""]
        scanner_settings(executable, env, scanner, "clean", args_file, *special)
        job = add(executable, env, origin + "/clean.bin", output)
        expect_terminal(executable, env, pipe, job, "DONE", "Done")
        assert args_file.read_text(encoding="utf-8").splitlines() == [
            *special, str(output / "clean.bin"),
        ]
        assert (output / "clean.bin").read_bytes() == BODY

        scanner_settings(executable, env, scanner, "reject", args_file)
        job = add(executable, env, origin + "/rejected.bin", output)
        events = expect_terminal(executable, env, pipe, job, "ERROR", "Blocked by scanner")
        rejected = quarantine / "rejected.bin"
        assert rejected.is_file(), (quarantine.is_dir(), row(database, job))
        assert rejected.read_bytes() == BODY and not (output / "rejected.bin").exists()
        assert row(database, job) == ("ERROR", str(rejected), "", "Blocked by scanner")
        print(f"Scanner verdict: job {job} ERROR, events={events}, Done=0")
        rejected.write_bytes(b"keep this previous quarantine entry")
        job = add(executable, env, origin + "/rejected.bin", output)
        expect_terminal(executable, env, pipe, job, "ERROR", "Blocked by scanner")
        assert rejected.read_bytes() == b"keep this previous quarantine entry"
        assert (quarantine / "rejected.bin.1").read_bytes() == BODY

        scanner_settings(executable, env, scanner, "timeout-verdict", args_file)
        job = add(executable, env, origin + "/timed-out.bin", output)
        expect_terminal(executable, env, pipe, job, "ERROR", "Blocked by scanner")
        assert row(database, job)[3] == "Scanner timed out"

        scanner_settings(executable, env, root / "missing.exe", "clean", args_file)
        job = add(executable, env, origin + "/missing-program.bin", output)
        expect_terminal(executable, env, pipe, job, "ERROR", "Blocked by scanner")
        assert row(database, job)[3] == "Scanner could not be started"

        gate = root / "release-scan"
        locked = output / "locked.bin"
        args_file.unlink()
        scanner_settings(executable, env, scanner, "gate-reject", args_file, gate)
        job = add(executable, env, origin + "/locked.bin", output)
        until(args_file.exists, "scanner did not reach the lock fixture")
        with locked.open("rb"):
            gate.touch()
            expect_terminal(executable, env, pipe, job, "ERROR", "Blocked by scanner")
            assert locked.read_bytes() == BODY
            assert row(database, job) == (
                "ERROR", str(locked), "", "Quarantine failed because the output is locked",
            )
        assert not (quarantine / "locked.bin").exists()

        for verb, state in (("pause", "PAUSED"), ("cancel", "CANCELED")):
            parent, child = root / f"{verb}-parent.pid", root / f"{verb}-child.pid"
            scanner_settings(executable, env, scanner, "hold", args_file, parent, child)
            job = add(executable, env, f"{origin}/{verb}.bin", output)
            until(child.exists, f"{verb} scanner did not start its child")
            command(executable, env, "cli", verb, job)
            expect_terminal(executable, env, pipe, job, state, state.capitalize())
            assert_exited(parent)
            assert_exited(child)
            path = output / f"{verb}.bin"
            if verb == "pause":
                assert path.read_bytes() == BODY
                scanner_settings(executable, env, scanner, "clean", args_file)
                command(executable, env, "cli", "resume", job)
                expect_terminal(executable, env, pipe, job, "DONE", "Done")
            else:
                assert not path.exists()
    log = transcript.read_bytes()
    assert b"scanner-fixture-stdout" not in log and b"scanner-fixture-stderr" not in log


def check_companions(executable, env, root, output, scanner, database, origin):
    later = datetime.now() + timedelta(minutes=5)
    start = later.strftime("%H:%M").encode("ascii")
    stop = (later + timedelta(minutes=1)).strftime("%H:%M").encode("ascii")
    companion = output / "companion.aac"
    missing = output / "missing.aac"
    companion.write_bytes(b"sample companion")
    with running_daemon(executable, env, root / "reserve-pairs.txt"):
        assert update_default_queue(executable, env, start, stop) == b"\0"
        pair = add(executable, env, origin + "/primary.bin", output)
        lost = add(executable, env, origin + "/missing-companion.bin", output)
        command(executable, env, "cli", "pause", lost)
    with closing(sqlite3.connect(database)) as db, db:
        db.executemany("UPDATE downloads SET companion_path=? WHERE id=?",
                       [(str(companion), pair), (str(missing), lost)])

    args_file = root / "pair-args.txt"
    quarantine = output / ".quarantine"
    with running_daemon(executable, env, root / "pairs.txt"), subscribe(executable, env) as pipe:
        scanner_settings(executable, env, scanner, "companion", args_file)
        assert update_default_queue(executable, env) == b"\0"
        expect_terminal(executable, env, pipe, pair, "ERROR", "Blocked by scanner")
        assert args_file.read_text(encoding="utf-8").splitlines() == [str(companion)]
        assert (quarantine / "primary.bin").read_bytes() == BODY
        assert (quarantine / "companion.aac").read_bytes() == b"sample companion"
        assert not (output / "primary.bin").exists() and not companion.exists()
        assert row(database, pair) == (
            "ERROR", str(quarantine / "primary.bin"), str(quarantine / "companion.aac"),
            "Blocked by scanner",
        )
        command(executable, env, "cli", "resume", lost)
        expect_terminal(executable, env, pipe, lost, "ERROR", "Blocked by scanner")
        assert row(database, lost) == (
            "ERROR", str(quarantine / "missing-companion.bin"), str(missing),
            "Scanner output is missing",
        )


def main():
    executable, fixture = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm scanner \u6d4b ", dir=executable.parent) as tmp:
        root = Path(tmp)
        output = root / "downloads"
        output.mkdir()
        scanner = root / "scanner \u6d4b.exe"
        shutil.copyfile(fixture, scanner)
        env = isolated_environment(root)
        env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1",
                   PATH=str(executable.parent) + os.pathsep + os.environ.get("PATH", ""))
        database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
        check_scanner_api(fixture, scanner, env, root)
        with http_origin(Origin) as (_, origin):
            check_cli_scans(executable, env, root, output, scanner, database, origin)
            check_companions(executable, env, root, output, scanner, database, origin)


if __name__ == "__main__":
    main()
