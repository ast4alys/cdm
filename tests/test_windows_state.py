# SPDX-License-Identifier: MIT
"""Exercise the state used by the production Windows daemon."""

import os
from contextlib import closing, contextmanager
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time


def command(executable, env, *args, success=True):
    result = subprocess.run(
        [executable, *args], env=env, capture_output=True, encoding="utf-8",
        errors="replace", timeout=12,
    )
    assert (result.returncode == 0) == success, (args, result)
    return result


def status(executable, env):
    return command(executable, env, "daemon", "status").stdout


@contextmanager
def running_daemon(executable, env, transcript, *, cwd=None, expected_exit=0):
    assert "Daemon: not running" in status(executable, env)
    with transcript.open("w+b") as output:
        daemon = subprocess.Popen(
            [executable, "daemon"], env=env, cwd=cwd, stdin=subprocess.DEVNULL,
            stdout=output, stderr=output,
        )
        try:
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if f"Daemon: running (pid {daemon.pid})" in status(executable, env):
                    break
                assert daemon.poll() is None, daemon.returncode
                time.sleep(0.05)
            else:
                raise AssertionError("Daemon did not start")
            yield daemon
            if expected_exit == 0:
                command(executable, env, "daemon", "stop")
            assert daemon.wait(timeout=8) == expected_exit
            assert "Daemon: not running" in status(executable, env)
        except Exception:
            output.seek(0)
            print(output.read().decode("utf-8", errors="replace"), file=sys.stderr)
            raise
        finally:
            if daemon.poll() is None:
                daemon.terminate()
                daemon.wait(timeout=8)


def check_db(path, expected_rows, *, legacy_checkpoint=False):
    with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("PRAGMA quick_check").fetchone() == ("ok",)
        assert db.execute("PRAGMA user_version").fetchone() == (19,)
        rows = db.execute("SELECT id, url, status FROM downloads ORDER BY id").fetchall()
        assert rows == expected_rows, rows
        if legacy_checkpoint:
            assert db.execute("SELECT bytes_done FROM chunks WHERE download_id = 77").fetchone() == (40,)
            assert db.execute(
                "SELECT strict_stream, stream_layout FROM downloads WHERE id = 77"
            ).fetchone() == (0, "")


def startup_failure(executable, env, path, expected_error):
    assert "Daemon: not running" in status(executable, env)
    quiet_env = env.copy()
    quiet_env.pop("CDM_FOREGROUND", None)
    result = command(executable, quiet_env, "daemon", success=False)
    assert expected_error in result.stderr and str(path) in result.stderr, result
    assert "Daemon: not running" in status(executable, env)


def main():
    executable = Path(sys.argv[1]).resolve()
    old_schema = Path(sys.argv[2]).read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory(prefix="cdm state \u6d4b\u8bd5 ", dir=executable.parent) as tmp:
        root = Path(tmp)
        env = {key: val for key, val in os.environ.items() if not key.startswith("CDM_")}
        env.update(CDM_FOREGROUND="1", CDM_DISABLE_KEYRING="1", USERPROFILE=str(root))
        locations = {kind: root / kind.lower() for kind in ("CONFIG", "DATA", "CACHE", "STATE")}
        for kind, location in locations.items():
            env[f"CDM_{kind}_HOME"] = str(location)
        downloads = root / "separate downloads"
        downloads.mkdir()
        env["DOWNLOADMGR_ROOT"] = str(downloads)

        config_path = locations["CONFIG"] / "config.toml"
        config_path.parent.mkdir()
        config_path.write_text(
            "[downloads]\nmax_concurrent = 3\n\n[extension]\nkeep = 'yes'\n",
            encoding="utf-8",
        )
        log_path = locations["STATE"] / "daemon.log"
        db_path = locations["DATA"] / "downloads.db"

        # A file masquerading as the state directory must not start a daemon.
        locations["STATE"].write_bytes(b"existing state sentinel")
        startup_failure(executable, env, locations["STATE"], "state directory")
        assert locations["STATE"].read_bytes() == b"existing state sentinel"
        assert not db_path.exists()
        locations["STATE"].unlink()

        with running_daemon(executable, env, root / "daemon-output.txt"):
            assert all(location.is_dir() for location in locations.values())
            assert command(executable, env, "config", "path").stdout.strip() == str(config_path)
            logs = command(executable, env, "log", "path").stdout
            assert f"daemon\t{log_path}\tpresent" in logs, logs
            doctor = command(executable, env, "doctor").stdout
            for path in (*locations.values(), config_path, log_path):
                assert str(path) in doctor, doctor
            assert "config: ok (schema version 3)" in doctor and "Loaded config" in doctor, doctor
            assert command(executable, env, "config", "get", "downloads.max_concurrent").stdout.strip() == "3"
            assert command(executable, env, "config", "get", "downloads.default_directory").stdout.strip() == str(downloads)

            # Deny rename/delete while allowing the daemon to read the source.
            before = config_path.read_bytes()
            with config_path.open("rb"):
                result = command(executable, env, "config", "set",
                                 "downloads.max_concurrent", "4", success=False)
                assert "Could not write config.toml" in result.stderr, result
            assert config_path.read_bytes() == before
            assert not list(config_path.parent.glob("config.toml.tmp.*"))
            assert command(executable, env, "config", "get", "downloads.max_concurrent").stdout.strip() == "3"
            command(executable, env, "config", "set", "downloads.max_concurrent", "4")
            saved = config_path.read_text(encoding="utf-8")
            assert "config_version = 3" in saved and "[extension]" in saved, saved
            assert not (downloads / "downloads.db").exists()

        check_db(db_path, [])
        with running_daemon(executable, env, root / "daemon-output.txt"):
            assert command(executable, env, "config", "get", "downloads.max_concurrent").stdout.strip() == "4"
            assert len(command(executable, env, "cli", "list").stdout.splitlines()) == 1
        check_db(db_path, [])

        # A corrupt pre-existing database must be preserved and startup must fail.
        legacy_data = root / "legacy data"
        legacy_data.mkdir()
        legacy_path = legacy_data / "downloads.db"
        env["CDM_DATA_HOME"] = str(legacy_data)
        corrupt = b"not a SQLite database" * 100
        legacy_path.write_bytes(corrupt)
        startup_failure(executable, env, legacy_path, "Failed to initialize database")
        assert legacy_path.read_bytes() == corrupt

        legacy_path.unlink()
        fixture = root / "pre-port fixture.db"
        with closing(sqlite3.connect(fixture)) as db:
            db.executescript(old_schema)
        shutil.copyfile(fixture, legacy_path)
        rows = [(77, "http://127.0.0.1/old", "PAUSED")]
        for _ in range(2):
            with running_daemon(executable, env, root / "daemon-output.txt"):
                listing = command(executable, env, "cli", "list").stdout
                assert "\n77\t" in listing, listing
            check_db(legacy_path, rows, legacy_checkpoint=True)

        portable_dir = root / "portable install"
        portable_dir.mkdir()
        portable_exe = portable_dir / executable.name
        shutil.copyfile(executable, portable_exe)
        for dll in executable.parent.glob("*.dll"):
            shutil.copyfile(dll, portable_dir / dll.name)
        (portable_dir / "cdm.portable").touch()
        portable_env = {key: val for key, val in env.items()
                        if key not in {f"CDM_{kind}_HOME" for kind in locations}}
        portable_state = portable_dir / "cdm-portable"
        portable_config = portable_state / "config" / "config.toml"
        assert command(portable_exe, portable_env, "config", "path").stdout.strip() == str(portable_config)
        with running_daemon(portable_exe, portable_env, root / "daemon-output.txt"):
            assert (portable_state / "state" / "daemon.log").is_file()
        check_db(portable_state / "data" / "downloads.db", [])
        portable_env["CDM_CONFIG_HOME"] = str(locations["CONFIG"])
        assert command(portable_exe, portable_env, "config", "path").stdout.strip() == str(config_path)
        print("Windows state, migration, and failure recovery passed.")


if __name__ == "__main__":
    main()
