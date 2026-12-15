# SPDX-License-Identifier: MIT
"""Exercise the production Windows daemon and its detached launch paths."""

import csv
import ctypes as C
from ctypes import wintypes as W
import os
from contextlib import closing, contextmanager
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import tempfile

from test_windows_state import check_db, command, running_daemon, status


kernel = C.WinDLL("kernel32", use_last_error=True)


def win_function(name, result, *arguments):
    function = getattr(kernel, name)
    function.restype = result
    function.argtypes = arguments
    return function


close_handle = win_function("CloseHandle", W.BOOL, W.HANDLE)
open_process = win_function("OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
wait_process = win_function("WaitForSingleObject", W.DWORD, W.HANDLE, W.DWORD)
get_exit_code = win_function("GetExitCodeProcess", W.BOOL, W.HANDLE, C.POINTER(W.DWORD))
wait_named_pipe = win_function("WaitNamedPipeW", W.BOOL, W.LPCWSTR, W.DWORD)

WAIT_TIMEOUT = 258
ERROR_FILE_NOT_FOUND = 2
ERROR_ACCESS_DENIED = 5
INVALID_HANDLE = C.c_void_p(-1).value


class BasicJobLimits(C.Structure):
    _fields_ = [
        ("process_time", C.c_int64), ("job_time", C.c_int64),
        ("flags", W.DWORD), ("minimum_working_set", C.c_size_t),
        ("maximum_working_set", C.c_size_t), ("active_process_limit", W.DWORD),
        ("affinity", C.c_size_t), ("priority", W.DWORD),
        ("scheduling_class", W.DWORD),
    ]


class ExtendedJobLimits(C.Structure):
    _fields_ = [
        ("basic", BasicJobLimits), ("io_counters", C.c_uint64 * 6),
        ("process_memory_limit", C.c_size_t), ("job_memory_limit", C.c_size_t),
        ("peak_process_memory", C.c_size_t), ("peak_job_memory", C.c_size_t),
    ]


def supervise(executable, schema):
    """The job owns every process launched by the worker, including detached daemons."""
    create_job = win_function("CreateJobObjectW", W.HANDLE, W.LPVOID, W.LPCWSTR)
    set_job = win_function(
        "SetInformationJobObject", W.BOOL, W.HANDLE, C.c_int, W.LPVOID, W.DWORD,
    )
    assign = win_function("AssignProcessToJobObject", W.BOOL, W.HANDLE, W.HANDLE)
    job = create_job(None, None)
    if not job:
        raise C.WinError(C.get_last_error())
    worker = None
    try:
        limits = ExtendedJobLimits()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not set_job(job, 9, C.byref(limits), C.sizeof(limits)):
            raise C.WinError(C.get_last_error())
        with tempfile.TemporaryDirectory(prefix="cdm lifecycle \u6d4b\u8bd5 ") as root:
            worker = subprocess.Popen(
                [sys.executable, "-B", __file__, str(executable), str(schema),
                 "--worker", root],
                stdin=subprocess.PIPE,
            )
            try:
                # The worker waits before starting any child processes.
                process = open_process(0x0101, False, worker.pid)
                if not process:
                    raise C.WinError(C.get_last_error())
                try:
                    if not assign(job, process):
                        raise C.WinError(C.get_last_error())
                finally:
                    close_handle(process)
                worker.stdin.write(b"1")
                worker.stdin.close()
                return worker.wait(timeout=72)
            finally:
                close_handle(job)
                job = None
                if worker.poll() is None:
                    if not worker.stdin.closed:
                        worker.stdin.close()
                    worker.wait(timeout=5)
    finally:
        if job:
            close_handle(job)


def isolated_environment(root):
    env = {key: val for key, val in os.environ.items() if not key.startswith("CDM_")}
    env.update(CDM_DISABLE_KEYRING="1", USERPROFILE=str(root))
    for kind in ("CONFIG", "DATA", "CACHE", "STATE"):
        env[f"CDM_{kind}_HOME"] = str(root / kind.lower())
    env["DOWNLOADMGR_ROOT"] = str(root / "downloads")
    return env


def daemon_pid(executable, env):
    output = status(executable, env)
    match = re.search(r"^Daemon: running \(pid ([0-9]+)\)$", output, re.MULTILINE)
    if match:
        return int(match[1])
    assert "Daemon: not running" in output, output
    return None


def socket_path(doctor):
    match = re.search(r"^\s*socket\s+(\\\\\.\\pipe\\\S+)\s+\(listening\)$",
                      doctor, re.MULTILINE)
    assert match, doctor
    return match[1]


def assert_pipe_released(pipe):
    assert not wait_named_pipe(pipe, 0), pipe
    assert C.get_last_error() == ERROR_FILE_NOT_FOUND, pipe


def log_diagnostics(executable, env, pid):
    doctor = command(executable, env, "doctor").stdout
    assert f"daemon: running (pid {pid})" in doctor, doctor
    log = Path(env["CDM_STATE_HOME"]) / "daemon.log"
    logs = command(executable, env, "log", "path").stdout
    assert f"daemon\t{log}\tpresent" in logs, logs
    config = command(executable, env, "config", "path").stdout.strip()
    assert config == str(Path(env["CDM_CONFIG_HOME"]) / "config.toml"), config
    for name in ("CONFIG", "DATA", "STATE", "CACHE"):
        assert env[f"CDM_{name}_HOME"] in doctor, doctor
    return socket_path(doctor)


@contextmanager
def retain_daemon(pid):
    process = open_process(0x101000, False, pid)  # SYNCHRONIZE | QUERY_LIMITED_INFORMATION
    if not process:
        raise C.WinError(C.get_last_error())
    try:
        assert wait_process(process, 0) == WAIT_TIMEOUT, pid
        yield process
    finally:
        close_handle(process)


def assert_daemon_exited(process):
    assert wait_process(process, 8000) == 0, "Daemon process did not exit"
    code = W.DWORD()
    assert get_exit_code(process, C.byref(code)) and code.value == 0, code.value


def test_foreground(executable, schema, root):
    env = isolated_environment(root)
    env["CDM_FOREGROUND"] = "1"
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    database.parent.mkdir(parents=True)
    with closing(sqlite3.connect(database)) as db:
        db.executescript(schema.read_text(encoding="utf-8"))
    for _ in range(2):
        with running_daemon(executable, env, root / "foreground.log") as daemon:
            assert daemon_pid(executable, env) == daemon.pid
            listing = command(executable, env, "cli", "list").stdout
            assert "\n77\t" in listing, listing
            pipe = log_diagnostics(executable, env, daemon.pid)
        assert_pipe_released(pipe)
        check_db(database, [(77, "http://127.0.0.1/old", "PAUSED")], legacy_checkpoint=True)
    print("Foreground stop and reopen preserved fixture row 77 and its chunks.")


def race_lists(executable, env):
    clients = []
    try:
        for _ in range(2):
            clients.append(subprocess.Popen(
                [executable, "cli", "list"], env=env, stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, encoding="utf-8",
                errors="replace",
            ))
        for client in clients:
            output, error = client.communicate(timeout=12)
            assert client.returncode == 0 and output.splitlines() == [
                "id\tstatus\tpercent\tsize\tfilename"
            ], (client.returncode, output, error)
    finally:
        for client in clients:
            if client.poll() is None:
                client.kill()
            client.communicate(timeout=5)


def test_autostart(executable, root):
    env = isolated_environment(root)
    assert daemon_pid(executable, env) is None
    database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
    assert not database.exists()
    race_lists(executable, env)
    pid = daemon_pid(executable, env)
    assert pid is not None
    with retain_daemon(pid) as original:
        pipe = log_diagnostics(executable, env, pid)
        log = Path(env["CDM_STATE_HOME"]) / "daemon.log"
        launched = log.read_text(encoding="utf-8")
        assert launched.count("Daemon started") == 1 and f"pid={pid}" in launched, launched
        assert list(root.rglob("downloads.db")) == [database]
        identity = database.stat()

        command(executable, env, "daemon", "restart")
        assert_daemon_exited(original)
        replacement = daemon_pid(executable, env)
        assert replacement is not None and replacement != pid, (pid, replacement)
        with retain_daemon(replacement) as restarted:
            listing = command(executable, env, "cli", "list").stdout
            assert listing.splitlines() == ["id\tstatus\tpercent\tsize\tfilename"], listing
            assert log_diagnostics(executable, env, replacement) == pipe
            assert os.path.samestat(identity, database.stat())
            assert list(root.rglob("downloads.db")) == [database]
            command(executable, env, "daemon", "stop")
            assert_daemon_exited(restarted)
    assert daemon_pid(executable, env) is None
    assert_pipe_released(pipe)
    check_db(database, [])
    print(f"Racing clients shared daemon {pid}; restart used {replacement} and the same DB.")


def check_foreign_endpoint(pipe):
    prefix = "\\\\.\\pipe\\cdm-"
    suffix = "-00000000"
    assert pipe.startswith(prefix) and pipe.endswith(suffix), pipe
    sid = pipe[len(prefix):-len(suffix)]
    identity = subprocess.check_output(
        ["whoami", "/user", "/fo", "csv", "/nh"], text=True, timeout=5,
    )
    own_sid = next(csv.reader(identity.strip().splitlines()))[1]
    assert re.fullmatch(r"S-\d+(?:-\d+)+", sid) and sid != own_sid, (sid, own_sid)
    open_pipe = win_function("CreateFileW", W.HANDLE, W.LPCWSTR, W.DWORD,
                             W.DWORD, W.LPVOID, W.DWORD, W.DWORD, W.HANDLE)
    open_event = win_function("OpenEventW", W.HANDLE, W.DWORD, W.BOOL, W.LPCWSTR)
    pipe_handle = open_pipe(pipe, 0x120003, 0, None, 3, 0x110000, None)
    error = C.get_last_error()
    if pipe_handle != INVALID_HANDLE:
        close_handle(pipe_handle)
    assert pipe_handle == INVALID_HANDLE and error == ERROR_ACCESS_DENIED, (pipe, error)
    event = f"Global\\cdm-stop-{sid}{suffix}"
    event_handle = open_event(0x20002, False, event)
    error = C.get_last_error()
    if event_handle:
        close_handle(event_handle)
    assert not event_handle and error == ERROR_ACCESS_DENIED, (event, error)
    print(f"Windows denied {own_sid} access to {sid}'s pipe and shutdown event.")


def check_peer_session(executable, pid):
    """Run from the second session while the first session serves fixture row 77."""
    session_of = win_function("ProcessIdToSessionId", W.BOOL, W.DWORD,
                              C.POINTER(W.DWORD))
    first, second = W.DWORD(), W.DWORD()
    assert session_of(pid, C.byref(first)), f"Cannot query daemon PID {pid}"
    assert session_of(os.getpid(), C.byref(second)), "Cannot query test session"
    assert first.value != second.value, f"Both processes are in session {first.value}"
    with tempfile.TemporaryDirectory(prefix="cdm session peer ") as root:
        root = Path(root)
        env = isolated_environment(root)
        assert daemon_pid(executable, env) == pid
        duplicate = command(executable, env, "daemon", success=False)
        assert f"already running (pid {pid})" in duplicate.stderr, duplicate
        listing = command(executable, env, "cli", "list").stdout
        assert "\n77\t" in listing, listing
        assert daemon_pid(executable, env) == pid
        assert not list(root.rglob("downloads.db"))
    print(f"Sessions {first.value} and {second.value} shared daemon {pid} and fixture row 77.")


def main():
    executable = Path(sys.argv[1]).resolve()
    schema = Path(sys.argv[2]).resolve()
    args = sys.argv[3:]
    if len(args) == 2 and args[0] == "--worker":
        if sys.stdin.buffer.read(1) != b"1":
            return 1
        root = Path(args[1])
        test_foreground(executable, schema, root / "foreground")
        test_autostart(executable, root / "autostart")
        return 0
    if len(args) == 2 and args[0] == "--foreign-pipe":
        check_foreign_endpoint(args[1])
    elif len(args) == 2 and args[0] == "--peer-session":
        check_peer_session(executable, int(args[1]))
        return 0
    elif args:
        raise SystemExit("Expected [--foreign-pipe PIPE | --peer-session DAEMON_PID]")
    result = supervise(executable, schema)
    if result == 0 and args:
        check_foreign_endpoint(args[1])
    return result


if __name__ == "__main__":
    sys.exit(main())
