#!/usr/bin/env python3
"""Check extension assembly and the source overlay rules."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[1]


class BrowserBundles(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.shared = self.root / "shared"
        self.overlay = self.root / "chromium"
        self.output = self.root / "build" / "browser"
        self.shared.mkdir()
        self.overlay.mkdir()
        (self.shared / "background.js").write_bytes(b"// shared\n")
        (self.overlay / "manifest.json").write_bytes(b"{}\n")

    def bundle(self):
        return subprocess.run(
            [sys.executable, ROOT / "cmake/BundleBrowserExtension.py",
             self.shared, self.overlay, self.output],
            capture_output=True, text=True, check=False,
        )

    def test_reproducible_archive_and_unpacked_directory(self):
        archive = self.output / "cdm-chromium.zip"
        unpacked = self.output / "chromium"
        expected = {"background.js": b"// shared\n", "manifest.json": b"{}\n"}
        result = self.bundle()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual({p.name: p.read_bytes() for p in unpacked.iterdir()}, expected)
        with ZipFile(archive) as bundle:
            self.assertEqual(bundle.namelist(), sorted(expected))
            self.assertEqual({name: bundle.read(name) for name in bundle.namelist()}, expected)
        original = archive.read_bytes()

        os.utime(self.shared / "background.js", (1700000000, 1700000000))
        result = self.bundle()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(archive.read_bytes(), original)

        (self.shared / "background.js").unlink()
        result = self.bundle()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(unpacked.iterdir()), [unpacked / "manifest.json"])
        with ZipFile(archive) as bundle:
            self.assertEqual(bundle.namelist(), ["manifest.json"])

    def test_overlay_cannot_shadow_shared_file(self):
        (self.overlay / "background.js").write_bytes(b"// duplicate\n")
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Duplicate extension file: background.js", result.stderr)
        self.assertFalse(self.output.exists())

    def test_validation_rejects_a_new_file_copied_into_both_overlays(self):
        shutil.copytree(ROOT / "browser", self.root / "browser")
        for browser in ("chromium", "firefox"):
            (self.root / "browser" / browser / "extra.js").write_bytes(b"// duplicate\n")
        result = subprocess.run(
            [CMAKE_COMMAND, f"-DROOT={self.root}", "-P", ROOT / "cmake/ValidateBrowserExtensions.cmake"],
            capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Duplicate browser overlay file: extra.js", result.stderr)


if __name__ == "__main__":
    CMAKE_COMMAND = sys.argv.pop(1)
    unittest.main()
