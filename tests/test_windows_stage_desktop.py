"""Exercise the staging entry point with a small native x64 build fixture."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zipfile


ROOT = Path(__file__).resolve().parents[1]
STAGER = ROOT / "packaging/windows/stage-desktop.ps1"
PROGRAMS = ("cdm.exe", "cdm-gui.exe", "cdm_native_host.exe")
BUNDLES = ("browser/cdm-chromium.zip", "browser/cdm-firefox.zip")
RUST_NOTICES = "desktop-rust-licenses.txt"


@unittest.skipUnless(sys.platform == "win32", "requires the Windows x64 developer tools")
class StageDesktopTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="cdm stage fixture ")
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.build = cls.root / "desktop build"
        cls.build.mkdir()
        cls.triplet = cls.build / "vcpkg_installed/x64-windows"
        runtime = cls.triplet / "bin"
        runtime.mkdir(parents=True)
        notice = cls.triplet / "share/fixture/copyright"
        notice.parent.mkdir(parents=True)
        notice.write_text("Fixture license")
        (cls.build / "browser").mkdir()
        for bundle in BUNDLES:
            with zipfile.ZipFile(cls.build / bundle, "w") as archive:
                archive.writestr("manifest.json", "{}")

        fields = dict(line.split("=", 1) for line in subprocess.check_output(
            [sys.executable, "-B", ROOT / "scripts/version.py", "show"], text=True
        ).splitlines())
        (cls.build / "fixture-leaf.c").write_text(
            "__declspec(dllexport) int fixture_protocol(void) { return 21; }\n"
        )
        cls.compile("/LD", "fixture-leaf.c", f"/Fe:{runtime / 'fixture-leaf.dll'}")
        (cls.build / "fixture-dll.c").write_text(
            "__declspec(dllimport) int fixture_protocol(void);\n"
            "__declspec(dllexport) int get_protocol(void) { return fixture_protocol(); }\n"
        )
        cls.compile("/LD", "fixture-dll.c", str(runtime / "fixture-leaf.lib"),
                    f"/Fe:{runtime / 'fixture.dll'}")
        (cls.build / "fixture-app.c").write_text(
            "#include <stdio.h>\n#include <string.h>\n"
            "__declspec(dllimport) int get_protocol(void);\n"
            "int main(int argc, char **argv) {\n"
            '  if (argc > 1 && !strcmp(argv[1], "--ipc-version"))\n'
            '    printf("%d\\n", get_protocol() + PROTOCOL_OFFSET);\n'
            '  else if (argc > 1 && !strcmp(argv[1], "--version"))\n'
            f'    puts("fixture {fields["product"]} (fixture)");\n'
            "  return 0;\n}\n"
        )
        for program in PROGRAMS:
            cls.compile_app(program)

        cls.receipt = cls.build / "desktop-stage.json"
        (cls.build / RUST_NOTICES).write_text("Fixture Rust licenses")
        dlls = tuple(p.relative_to(cls.build).as_posix() for p in runtime.glob("*.dll"))
        cls.receipt.write_text(json.dumps({
            name: hashlib.sha256((cls.build / name).read_bytes()).hexdigest()
            for name in (*PROGRAMS, *BUNDLES, RUST_NOTICES, *dlls)
        }), encoding="utf-8")
        for name in ("test_stray.exe", "cdm.pdb", "build.log", "config.toml", "stray.dll"):
            (cls.build / name).write_text("unrelated build output")
        (runtime / "stray.dll").write_text("unreferenced DLL")

    @classmethod
    def compile(cls, *args):
        result = subprocess.run(
            ["cl.exe", "/nologo", "/MD", *args], cwd=cls.build,
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    @classmethod
    def compile_app(cls, program, protocol_offset=0):
        cls.compile(f"/DPROTOCOL_OFFSET={protocol_offset}", "fixture-app.c",
                    str(cls.triplet / "bin/fixture.lib"), f"/Fe:{program}")

    def stage(self, name, expected_error=None, env=None):
        stage = self.root / name
        stage.mkdir()
        result = subprocess.run(
            ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
             STAGER, "-BuildDir", self.build, "-StageDir", stage],
            capture_output=True, text=True, timeout=60, env=env,
        )
        output = result.stdout + result.stderr
        if expected_error:
            self.assertNotEqual(result.returncode, 0, output)
            self.assertIn(expected_error, output)
            self.assertEqual(list(stage.iterdir()), [])
        else:
            self.assertEqual(result.returncode, 0, output)
        return stage

    def test_complete_stage_excludes_build_files(self):
        stage = self.stage("complete stage")
        self.assertEqual({p.name.lower() for p in stage.iterdir()},
                         {*PROGRAMS, "fixture.dll", "fixture-leaf.dll", "vcruntime140.dll",
                          "browser", "licenses"})
        self.assertEqual({p.relative_to(stage).as_posix() for p in (stage / "browser").iterdir()},
                         set(BUNDLES))
        self.assertTrue((stage / "licenses/vcpkg/fixture.txt").is_file())

    def test_stage_uses_configured_vcpkg_directory(self):
        dependency_root = self.root / "shared vcpkg"
        dependency_root.mkdir()
        moved = dependency_root / self.triplet.name
        cache = self.build / "CMakeCache.txt"
        self.triplet.rename(moved)
        try:
            cache.write_text(f"VCPKG_INSTALLED_DIR:PATH={dependency_root.as_posix()}\n",
                             encoding="utf-8")
            stage = self.stage("stage with shared dependencies")
            self.assertTrue((stage / "fixture.dll").is_file())
            self.assertTrue((stage / "licenses/vcpkg/fixture.txt").is_file())
        finally:
            cache.unlink(missing_ok=True)
            moved.rename(self.triplet)

    def test_stage_uses_configured_release_triplet(self):
        dependency_root = self.root / "release dependencies"
        dependency_root.mkdir()
        moved = dependency_root / "x64-windows-release"
        cache = self.build / "CMakeCache.txt"
        receipt = self.receipt.read_text(encoding="utf-8")
        self.triplet.rename(moved)
        try:
            cache.write_text(f"VCPKG_INSTALLED_DIR:PATH={dependency_root.as_posix()}\n"
                             "VCPKG_TARGET_TRIPLET:STRING=x64-windows-release\n",
                             encoding="utf-8")
            self.receipt.write_text(receipt.replace("vcpkg_installed/x64-windows/",
                                                    "vcpkg_installed/x64-windows-release/"),
                                    encoding="utf-8")
            stage = self.stage("release triplet stage")
            self.assertTrue((stage / "fixture-leaf.dll").is_file())
            self.assertTrue((stage / "licenses/vcpkg/fixture.txt").is_file())
        finally:
            cache.unlink(missing_ok=True)
            self.receipt.write_text(receipt, encoding="utf-8")
            moved.rename(self.triplet)

    def test_missing_inputs(self):
        for path in (self.build / PROGRAMS[0], self.build / BUNDLES[0],
                     self.triplet / "bin/fixture.dll", self.triplet / "bin/fixture-leaf.dll"):
            with self.subTest(path=path):
                backup = path.with_suffix(".saved")
                path.rename(backup)
                try:
                    self.stage(f"missing {path.name}", path.name)
                finally:
                    backup.rename(path)

    def test_missing_msvc_redistributable(self):
        self.stage("missing redistributable", "from the x64 MSVC redistributable",
                   env={**os.environ, "VCToolsRedistDir": str(self.root / "missing")})

    def test_mixed_binary(self):
        path = self.build / PROGRAMS[2]
        original = path.read_bytes()
        try:
            path.write_bytes(original + b"from another build")
            self.stage("mixed stage", "build manifest mismatch: cdm_native_host.exe")
        finally:
            path.write_bytes(original)

    def test_gui_protocol_mismatch(self):
        name = "cdm-gui.exe"
        path = self.build / name
        original = path.read_bytes()
        receipt = self.receipt.read_text(encoding="utf-8")
        try:
            self.compile_app(name, protocol_offset=-1)
            hashes = json.loads(receipt)
            hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest()
            self.receipt.write_text(json.dumps(hashes), encoding="utf-8")
            self.stage("old GUI protocol", "cdm-gui.exe reports IPC protocol '20'; expected 21")
        finally:
            path.write_bytes(original)
            self.receipt.write_text(receipt, encoding="utf-8")


if __name__ == "__main__":
    unittest.main()
