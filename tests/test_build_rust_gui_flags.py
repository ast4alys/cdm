#!/usr/bin/env python3
"""Regression test for cmake/BuildRustGui.cmake.

Arch's makepkg enables LTO by default and exports `-flto` through CFLAGS. The
`cc` crate would then compile wayland-backend's C log shim as GCC LTO bitcode,
which rust-lld cannot consume, so linking `cdm-gui` fails with an undefined
`wl_log_trampoline_to_rust_client`. The build helper must drop those flags
before invoking cargo while preserving the rest.
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> int:
    cmake = sys.argv[1]
    root = Path(__file__).resolve().parent.parent

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        env_file = tmp / "cargo-env.txt"
        args_file = tmp / "cargo-args.txt"
        fake_cargo = tmp / "cargo"
        fake_cargo.write_text(
            "#!/bin/sh\n"
            f"printf '%s\\n%s\\n' \"$CFLAGS\" \"$CXXFLAGS\" > '{env_file}'\n"
            f"printf '%s\\n' \"$@\" > '{args_file}'\n"
            "echo 'cargo stdout'\n"
            "echo 'cargo progress' >&2\n"
            "exit 0\n"
        )
        fake_cargo.chmod(0o755)

        source = tmp / "cdm-gui"
        source.write_bytes(b"fake binary")
        destination = tmp / "installed-cdm-gui"

        env = os.environ.copy()
        env["CFLAGS"] = "-O2 -pipe -flto=auto -fno-plt"
        env["CXXFLAGS"] = "-O2 -flto=auto"

        command = [
            cmake,
            f"-DCARGO_EXECUTABLE={fake_cargo}",
            f"-DMANIFEST={root / 'cdm-gui' / 'Cargo.toml'}",
            f"-DCARGO_TARGET_DIR={tmp / 'cargo-target'}",
            "-DCARGO_PROFILE=dev",
            f"-DSOURCE_BINARY={source}",
            f"-DDESTINATION={destination}",
            f"-DLOG_DIR={tmp}",
            "-P",
            str(root / "cmake" / "BuildRustGui.cmake"),
        ]
        result = subprocess.run(command, env=env, text=True, capture_output=True)
        if result.returncode != 0:
            sys.stderr.write(result.stdout)
            sys.stderr.write(result.stderr)
            return result.returncode

        cflags, cxxflags = env_file.read_text().splitlines()
        assert "-flto" not in cflags, cflags
        assert "-flto" not in cxxflags, cxxflags
        assert "-fno-plt" in cflags, cflags
        assert args_file.read_text().splitlines() == [
            "build", "--locked", "--profile", "dev",
            "--manifest-path", str(root / "cdm-gui" / "Cargo.toml"),
            "--target-dir", str(tmp / "cargo-target"),
        ]
        assert destination.read_bytes() == b"fake binary"
        assert "cargo stdout" in result.stdout, result.stdout
        assert "cargo progress" in result.stderr, result.stderr
        assert (tmp / "cargo-gui.log").read_text() == "cargo stdout\n"
        assert (tmp / "cargo-gui.err").read_text() == "cargo progress\n"

    return 0


if __name__ == "__main__":
    sys.exit(main())
