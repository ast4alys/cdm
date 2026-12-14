# SPDX-License-Identifier: MIT
"""Exercise Windows history and archive commands through the daemon."""

import base64
from contextlib import ExitStack, closing
from copy import deepcopy
import json
import os
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time

from test_daemon_lifecycle_windows import isolated_environment, socket_path, wait_named_pipe
from test_windows_http import Origin, add, http_origin, list_rows, until, wait_for_state
from test_windows_state import command, running_daemon

LEGACY_ID = 77
LARGE_SIZE = (1 << 63) - 1
BEARER = "archive-fixture-authorization"
COOKIE = "archive-fixture-cookie"
CUSTOM = "archive-fixture-custom-header"
USER = "archive-fixture-user"
PASSWORD = "archive-fixture-basic-password"
PROXY_PASSWORD = "archive-fixture-proxy-password"
BASIC = base64.b64encode(f"{USER}:{PASSWORD}".encode("ascii")).decode("ascii")


class ArchiveOrigin(Origin):
    def do_GET(self):
        self.server.received[self.path] = {
            key: self.headers.get(key) for key in ("Authorization", "Cookie", "X-Archive")
        }
        if self.path == "/denied.bin":
            self.send_error(403)
        else:
            super().do_GET()


def seed_old_database(database, sql, output):
    database.parent.mkdir()
    with closing(sqlite3.connect(database)) as db, db:
        db.executescript(sql.read_text(encoding="utf-8"))
        db.execute("UPDATE downloads SET dest_path=?, total_size=? WHERE id=?",
                   (str(output / "legacy.bin"), LARGE_SIZE, LEGACY_ID))


def export_archive(executable, env, destination, *options, success=True):
    return command(executable, env, "cli", "export", "--out", str(destination),
                   *options, success=success)


def import_archive(executable, env, source, *options, success=True):
    return command(executable, env, "cli", "import", "--in", str(source),
                   *options, success=success)


def read_archive(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_archive(path, content):
    path.write_text(json.dumps(content, ensure_ascii=False), encoding="utf-8")


def check_batch(executable, env, root, output, origin):
    batch = root / "batch \u6d4b.txt"
    batch.write_bytes(
        f"{origin}/one.bin\r\ninvalid URL\r\n{origin}/two.bin\r\n".encode("utf-8"),
    )
    result = command(executable, env, "cli", "add", "--file", str(batch), str(output),
                     success=False)
    assert result.stdout.count("Download added") == 2, result
    assert "Line 2: failed" in result.stdout, result
    until(lambda: len(list_rows(executable, env, "DONE")) == 2,
          "Unicode batch did not complete both URLs")


def add_basic_job(executable, env, output, origin):
    host = origin.removeprefix("http://")
    parts = (
        f"http://{USER}:{PASSWORD}@{host}/basic.bin?public=1",
        str(output / "basic.bin"),
        json.dumps({"auth_user": USER, "auth_password": PASSWORD}),
    )
    payload = bytearray()
    for part in parts:
        data = part.encode("utf-8")
        payload.extend(struct.pack("<I", len(data)) + data)
    request = struct.pack("<II", len(payload), 50) + payload  # MSG_ADD_DOWNLOAD_V3
    pipe = socket_path(command(executable, env, "doctor").stdout)
    assert wait_named_pipe(pipe, 3000)
    with open(pipe, "r+b", buffering=0) as connection:
        assert connection.write(request) == len(request)
        reply = bytearray()
        while len(reply) != 8:
            received = connection.read(8 - len(reply))
            assert received
            reply.extend(received)
    result, job = struct.unpack("<B3xI", reply)
    assert result == 0 and job > 0
    return str(job)


def check_secrets(executable, env, root, output, server, origin, archive):
    denied = add(executable, env, origin + "/denied.bin", output,
                 "--cookie", f"session={COOKIE}",
                 "--header", f"Authorization: Bearer {BEARER}",
                 "--header", f"X-Archive: {CUSTOM}")
    wait_for_state(executable, env, denied, "ERROR")
    assert server.received["/denied.bin"] == {
        "Authorization": f"Bearer {BEARER}", "Cookie": f"session={COOKIE}",
        "X-Archive": CUSTOM,
    }
    basic = add_basic_job(executable, env, output, origin)
    wait_for_state(executable, env, basic, "DONE")
    assert server.received["/basic.bin?public=1"]["Authorization"] == f"Basic {BASIC}"

    default = export_archive(executable, env, archive, "--include-history")
    private = root / "secret \u6d4b.json"
    warning = export_archive(executable, env, private, "--include-history", "--include-secrets")
    diagnostics = command(executable, env, "doctor")
    failed = command(executable, env, "cli", "list", "--status", "ERROR")
    log = Path(env["CDM_STATE_HOME"]) / "daemon.log"
    documents = (default.stdout, default.stderr, warning.stdout, warning.stderr,
                 diagnostics.stdout, diagnostics.stderr, failed.stdout, failed.stderr,
                 log.read_text(encoding="utf-8"), archive.read_text(encoding="utf-8"))
    for marker in (BEARER, COOKIE, CUSTOM, USER, PASSWORD, PROXY_PASSWORD, BASIC):
        assert all(marker not in text for text in documents), marker
    assert "warning" in warning.stderr.lower()
    secret = read_archive(private)
    private_jobs = {row["id"]: row for row in secret["downloads"]}
    assert secret["settings"]["proxy"]["password"] == PROXY_PASSWORD
    assert private_jobs[int(denied)]["cookie"] == f"session={COOKIE}"
    assert f"Authorization: Bearer {BEARER}" in private_jobs[int(denied)]["extra_headers"]
    assert f"X-Archive: {CUSTOM}" in private_jobs[int(denied)]["extra_headers"]
    assert private_jobs[int(basic)]["auth_user"] == USER
    assert private_jobs[int(basic)]["url"] == origin + "/basic.bin?public=1"
    assert PASSWORD not in private.read_text(encoding="utf-8")


def history(database):
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        return db.execute("SELECT id,status FROM downloads ORDER BY id").fetchall()


def check_active_replace(executable, env, server, origin, output, database, archive):
    config = Path(env["CDM_CONFIG_HOME"]) / "config.toml"
    previous = config.read_bytes()
    job = add(executable, env, origin + "/gated.bin", output)
    assert server.first_request.wait(5)
    result = import_archive(executable, env, archive, "--replace", "--yes", success=False)
    assert "active download" in result.stderr, result
    assert config.read_bytes() == previous
    assert not list(database.parent.glob("downloads.db.backup.*"))
    command(executable, env, "cli", "cancel", job)
    wait_for_state(executable, env, job, "CANCELED")
    server.release.set()


def check_replacement(executable, env, root, output, database, archive, doc):
    config = Path(env["CDM_CONFIG_HOME"]) / "config.toml"
    previous_config = config.read_bytes()
    original_history = history(database)
    invalid = root / "invalid \u6d4b.json"
    for name in ("/tmp/incompatible.bin", "C:relative.bin", str(root / "outside.bin"),
                 str(output / "NUL.txt")):
        broken = deepcopy(doc)
        broken["settings"]["downloads"]["max_concurrent"] = 5
        broken["downloads"][0]["dest_path"] = name
        write_archive(invalid, broken)
        import_archive(executable, env, invalid, "--replace", "--yes", success=False)
        assert config.read_bytes() == previous_config and history(database) == original_history
    invalid.write_bytes(archive.read_bytes() + b"\0ignored")
    import_archive(executable, env, invalid, "--replace", "--yes", success=False)
    link = root / "shortcut.json"
    try:
        os.symlink(archive, link)
    except OSError as error:
        if error.winerror != 1314:  # ERROR_PRIVILEGE_NOT_HELD
            raise
    else:
        import_archive(executable, env, link, "--replace", "--yes", success=False)
    assert not list(database.parent.glob("downloads.db.backup.*"))
    assert config.read_bytes() == previous_config and history(database) == original_history

    replacement = deepcopy(doc)
    replacement["settings"]["downloads"]["max_concurrent"] = 5
    replacement["settings"]["ui"]["theme"] = "dark"
    removed = next(row for row in replacement["downloads"] if row["status"] == "ERROR")
    replacement["downloads"].remove(removed)
    paused = next(row for row in replacement["downloads"] if row["status"] == "DONE")
    paused["status"] = "PAUSED"
    source = root / "replacement \u6d4b.json"
    write_archive(source, replacement)
    denied = subprocess.run([executable, "cli", "import", "--in", str(source), "--replace"],
                            env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=12)
    assert denied.returncode != 0 and b"--yes" in denied.stderr, denied
    assert not list(database.parent.glob("downloads.db.backup.*"))
    assert config.read_bytes() == previous_config and history(database) == original_history

    second = int(time.time())
    locked = []
    with ExitStack() as locks:
        for timestamp in range(second - 1, second + 15):
            path = database.with_name(f"downloads.db.backup.{timestamp}.0")
            path.write_bytes(b"existing backup sentinel")
            locked.append(path)
            locks.enter_context(path.open("rb"))
        import_archive(executable, env, source, "--replace", "--yes")
        assert all(path.read_bytes() == b"existing backup sentinel" for path in locked)
        backups = set(database.parent.glob("downloads.db.backup.*")) - set(locked)
        assert len(backups) == 1, backups
        backup = backups.pop()
        assert backup.suffix == ".1" and history(backup) == original_history
    desired = sorted((row["id"], row["status"]) for row in replacement["downloads"])
    assert history(database) == desired
    assert {(int(row[0]), row[1]) for row in list_rows(executable, env)} == set(desired)
    assert command(executable, env, "config", "get", "downloads.max_concurrent").stdout.strip() == "5"
    assert command(executable, env, "config", "get", "ui.theme").stdout.strip() == "dark"
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("SELECT count(*) FROM downloads WHERE windows_file_identity IS NOT NULL"
                          ).fetchone() == (0,)
    assert not list(database.parent.glob("*.tmp.*"))
    return desired


def check_archives(executable, env, root, output, database, server, origin):
    archive = root / "history \u6d4b.json"
    with running_daemon(executable, env, root / "initial.txt"):
        check_batch(executable, env, root, output, origin)
        locked_archive = root / "locked \u6d4b.json"
        locked_archive.write_bytes(b"previous archive")
        with locked_archive.open("rb"):
            export_archive(executable, env, locked_archive, "--include-history", success=False)
            assert locked_archive.read_bytes() == b"previous archive"
        assert not list(root.glob("*.tmp.*"))
        check_secrets(executable, env, root, output, server, origin, archive)
        doc = read_archive(archive)
        assert doc["version"] == 1
        assert len(doc["downloads"]) == 5
        legacy = next(row for row in doc["downloads"] if row["id"] == LEGACY_ID)
        assert legacy["status"] == "PAUSED"
        assert legacy["total_size_bytes"] == str(LARGE_SIZE)
        assert legacy["dest_path"] == str(output / "legacy.bin")

    with running_daemon(executable, env, root / "reopened.txt"):
        import_archive(executable, env, archive, "--merge")
        relative = subprocess.run(
            [executable, "cli", "import", "--in", archive.name, "--merge"],
            cwd=root, env=env, capture_output=True, timeout=12,
        )
        assert relative.returncode == 0, relative
        assert len(list_rows(executable, env)) == 5
        check_active_replace(executable, env, server, origin, output, database, archive)
        desired = check_replacement(executable, env, root, output, database, archive, doc)
    with running_daemon(executable, env, root / "replaced.txt"):
        assert {(int(row[0]), row[1]) for row in list_rows(executable, env)} == set(desired)
        assert history(database) == desired


def main():
    executable, schema = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm archive \u6d4b ", dir=executable.parent) as name:
        root = Path(name)
        output = root / "downloads"
        output.mkdir()
        env = isolated_environment(root)
        env.update(CDM_FOREGROUND="1", NO_PROXY="127.0.0.1")
        config = Path(env["CDM_CONFIG_HOME"])
        config.mkdir()
        (config / "config.toml").write_text(
            '[downloads]\nmax_concurrent = 3\n[retry]\nmax_attempts = 0\n'
            f'[proxy]\nmode = 0\npassword = "{PROXY_PASSWORD}"\n[log]\nlevel = "debug"\n',
            encoding="utf-8",
        )
        database = Path(env["CDM_DATA_HOME"]) / "downloads.db"
        seed_old_database(database, schema, output)
        with http_origin(ArchiveOrigin) as (server, origin):
            server.received = {}
            check_archives(executable, env, root, output, database, server, origin)


if __name__ == "__main__":
    main()
