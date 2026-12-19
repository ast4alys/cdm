#!/usr/bin/env python3
"""Build an unpacked extension and a stable ZIP from shared and browser files."""

import argparse
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory
import zipfile


def bundle(shared: Path, overlay: Path, output: Path) -> None:
    files = {}
    for source in (shared, overlay):
        for path in source.iterdir():
            if path.is_file():
                if path.name in files:
                    raise ValueError(f"Duplicate extension file: {path.name}")
                files[path.name] = path

    directory = output / overlay.name
    if directory.resolve() in (shared.resolve(), overlay.resolve()):
        raise ValueError("The unpacked extension must be outside the source directories")
    target = output / f"cdm-{overlay.name}.zip"
    output.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output) as scratch:
        staging = Path(scratch) / directory.name
        staging.mkdir()
        staged_zip = Path(scratch) / target.name
        with zipfile.ZipFile(staged_zip, "w") as archive:
            for name, path in sorted(files.items()):
                data = path.read_bytes()
                (staging / name).write_bytes(data)
                entry = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
                entry.create_system = 3  # Store Unix file permissions on every platform.
                entry.external_attr = 0o100644 << 16
                archive.writestr(entry, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)

        # Replace the complete tree so removed source files cannot survive a rebuild.
        if directory.exists():
            shutil.rmtree(directory)
        staging.replace(directory)
        staged_zip.replace(target)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shared", type=Path)
    parser.add_argument("overlay", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        bundle(args.shared, args.overlay, args.output)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
