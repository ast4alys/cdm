# SPDX-License-Identifier: MIT
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from test_daemon_lifecycle_windows import isolated_environment


def main():
    fixture, scanner = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="cdm media \u6d4b ", dir=fixture.parent) as tmp:
        for name in ("prepared", "primary", "sql", "locked", "conflict",
                     "committed", "collision", "replaced", "scanner"):
            root = Path(tmp) / name
            root.mkdir()
            if name == "scanner":
                transcript = (root / "scanner args.txt").as_posix()
                scanner_args = f"companion '{transcript}'"
                config = [
                    "[security]",
                    f"scanner_command = {json.dumps(scanner.as_posix())}",
                    f"scanner_args = {json.dumps(scanner_args)}",
                ]
                (root / "config.toml").write_text("\n".join(config), encoding="utf-8")
            result = subprocess.run([fixture, root, name], env=isolated_environment(root),
                                    capture_output=True, text=True, timeout=15)
            assert result.returncode == 0, (name, result.stdout, result.stderr)
        for point in ("primary", "committed"):
            root = Path(tmp) / f"crash-{point}"
            root.mkdir()
            for operation, code in (("crash", 33), ("recover", 0)):
                result = subprocess.run(
                    [fixture, root, f"{operation}-{point}"], env=isolated_environment(root),
                    capture_output=True, text=True, timeout=15,
                )
                assert result.returncode == code, (point, operation, result.stdout, result.stderr)


if __name__ == "__main__":
    main()
