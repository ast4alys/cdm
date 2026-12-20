"""Windows Installer versions sort release candidates before their stable release."""

from pathlib import Path
import base64
import hashlib
import json
import runpy
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile


VERSION_SCRIPT = Path(__file__).resolve().parents[1] / "scripts/version.py"
sys.path.insert(0, str(VERSION_SCRIPT.parent))


class WindowsPackageVersionTest(unittest.TestCase):
    def test_uninstall_state_cleanup_requires_explicit_opt_in(self):
        root = VERSION_SCRIPT.parents[1]
        prepare = runpy.run_path(str(root / "packaging/windows/prepare-msi.py"))
        with tempfile.TemporaryDirectory() as directory:
            temporary = Path(directory)
            stage = temporary / "stage"
            stage.mkdir()
            (stage / "cdm.exe").write_bytes(b"fixture")
            (stage / "browser").mkdir()
            for browser in ("chromium", "firefox"):
                with zipfile.ZipFile(stage / f"browser/cdm-{browser}.zip", "w") as archive:
                    archive.writestr("background.js", 'const HOST_NAME = "org.cdm.browser";')
                    archive.writestr("manifest.json", json.dumps({
                        "browser_specific_settings": {"gecko": {"id": "test@example.com"}},
                    }))

            payload = temporary / "payload.wxs"
            installed_bytes = prepare["write_payload"](stage, [Path("cdm.exe")], payload)
            self.assertGreater(installed_bytes, (stage / "cdm.exe").stat().st_size)
            ns = {"w": prepare["WIX_NS"]}
            xml = ET.parse(payload)
            properties = {node.attrib["Id"]: node.attrib for node in xml.findall(".//w:SetProperty", ns)}
            removals = {node.attrib["Name"]: properties[node.attrib["Property"]]
                        for node in xml.findall(".//w:RemoveFile", ns)}
            final_removal = 'Installed AND REMOVE~="ALL" AND NOT UPGRADINGPRODUCTCODE'
            for name in ("downloads.db", "downloads.db-wal", "config.toml", "gui.log"):
                self.assertEqual(removals[name]["Condition"],
                                 final_removal + ' AND CDM_REMOVE_USER_DATA = "1"')
            self.assertEqual(removals["cdm.exe"]["Condition"], final_removal)
            self.assertEqual(removals["cdm.lnk"]["Value"], "[DesktopFolder]")
            self.assertEqual(removals["cdm.lnk"]["Condition"],
                             final_removal + ' AND CDM_REGISTERED_DESKTOP_SHORTCUT = "#1"')

    def encode(self, version, channel, rc=1):
        with tempfile.TemporaryDirectory() as directory:
            release = Path(directory) / ".release.toml"
            release.write_text(
                f'version = "{version}"\nchannel = "{channel}"\nrc = {rc}\npublish = false\n',
                encoding="utf-8",
            )
            return subprocess.run(
                [sys.executable, "-B", VERSION_SCRIPT, "--release-file", release, "windows-msi"],
                text=True, capture_output=True, check=False,
            )

    def test_upgrade_order(self):
        cases = (
            ("0.4.2", "rc", 1, "0.4.513"),
            ("0.4.2", "rc", 2, "0.4.514"),
            ("0.4.2", "stable", 2, "0.4.767"),
            ("0.4.3", "rc", 1, "0.4.769"),
            ("0.4.3", "stable", 1, "0.4.1023"),
        )
        encodings = []
        for version, channel, rc, expected in cases:
            with self.subTest(version=version, channel=channel, rc=rc):
                result = self.encode(version, channel, rc)
                self.assertEqual(result.returncode, 0, result.stderr)
                actual = result.stdout.strip()
                self.assertEqual(actual, expected)
                encodings.append(tuple(map(int, actual.split("."))))
        self.assertTrue(all(old < new for old, new in zip(encodings, encodings[1:])))

    def test_numeric_limits(self):
        for channel, rc, expected in (("rc", 254, "255.255.65534"),
                                      ("stable", 254, "255.255.65535")):
            with self.subTest(channel=channel, rc=rc):
                result = self.encode("255.255.255", channel, rc)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), expected)

    def test_out_of_range_components(self):
        for version in ("256.0.0", "0.256.0", "0.0.256"):
            with self.subTest(version=version):
                result = self.encode(version, "stable")
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("0 through 255", result.stderr)

    def test_out_of_range_rc(self):
        for rc, message in ((0, "positive integer"), (255, "1 through 254"),
                            (256, "1 through 254")):
            with self.subTest(rc=rc):
                result = self.encode("0.4.2", "rc", rc)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(message, result.stderr)

    def test_describe_windows_setup_and_linux_assets(self):
        root = VERSION_SCRIPT.parents[1]
        generator = runpy.run_path(str(root / "scripts/gen-update-manifest.py"))
        describe = generator["describe_asset"]
        schema = json.loads((root / "packaging/update-manifest.schema.json").read_bytes())
        asset_schema = schema["properties"]["assets"]["items"]
        with tempfile.TemporaryDirectory() as directory:
            for name, expected in (
                ("cdm-0.4.2-rc1-windows-x86_64-setup.exe", ("windows", "x86_64", "setup")),
                ("cdm-0.4.2-rc1-linux-x86_64.AppImage", ("linux", "x86_64", "appimage")),
                ("cdm-0.4.2-rc1-windows-aarch64-setup.exe", None),
                ("cdm-0.4.2-rc1-windows-x64-setup.exe", None),
                ("cdm-0.4.2-rc1-windows-x86_64.exe", None),
            ):
                with self.subTest(name=name):
                    path = Path(directory) / name
                    path.write_bytes(b"fixture")
                    if expected is None:
                        with self.assertRaises(generator["ManifestError"]):
                            describe(path, "0.4.2-rc1", "https://example.test")
                    else:
                        asset = describe(path, "0.4.2-rc1", "https://example.test")
                        self.assertEqual(tuple(asset[key] for key in ("os", "arch", "format")),
                                         expected)
                        self.assertFalse(generator["validate"](asset, asset_schema))
                        if asset["format"] == "setup":
                            asset["arch"] = "aarch64"
                            self.assertTrue(generator["validate"](asset, asset_schema))

    def test_release_binds_qualification_and_feed_to_exact_setup(self):
        gate = runpy.run_path(str(VERSION_SCRIPT.parent / "verify-windows-release.py"))
        version = "0.4.2-rc1"
        commit = "a" * 40
        update_public_key = "c" * 64
        build = {"version": version, "commit": commit, "msi_version": "0.4.513",
                 "update_public_key": update_public_key}
        payload = b"synthetic signed setup stand-in"
        sha256 = hashlib.sha256(payload).hexdigest()
        name = f"cdm-{version}-windows-x86_64-setup.exe"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            candidate = root / "candidate"
            public = root / "dist"
            candidate.mkdir()
            public.mkdir()
            setup = candidate / name
            setup.write_bytes(payload)
            (candidate / "build.json").write_text(json.dumps(build), encoding="utf-8")
            (candidate / "candidate.json").write_text(json.dumps({
                **build, "file": name, "sha256": sha256,
                "publisher": "CN=Fixture", "thumbprint": "B" * 40,
            }), encoding="utf-8")
            record = {
                **build, "sha256": sha256, "tester": "fixture", "windows_build": "fixture",
                "linux_environment": "fixture",
                "checks": {check: {"result": "pass", "evidence": "fixture"} for check in gate["CHECKS"]},
            }
            verify = gate["verify_candidate"]
            self.assertEqual(verify(candidate, commit, version, record, update_public_key), setup)
            with self.assertRaisesRegex(ValueError, "update verification key"):
                verify(candidate, commit, version, record, "d" * 64)
            missing_path_check = record["checks"].pop("path_opt_in_and_cleanup")
            with self.assertRaisesRegex(KeyError, "path_opt_in_and_cleanup"):
                verify(candidate, commit, version, record, update_public_key)
            record["checks"]["path_opt_in_and_cleanup"] = missing_path_check
            record["checks"]["rollback"]["result"] = "pending"
            with self.assertRaisesRegex(ValueError, "rollback"):
                verify(candidate, commit, version, record, update_public_key)
            record["checks"]["rollback"]["result"] = "pass"
            setup.write_bytes(payload + b"!")
            with self.assertRaisesRegex(ValueError, "exact setup"):
                verify(candidate, commit, version, record, update_public_key)
            setup.write_bytes(payload)

            (public / name).write_bytes(payload)
            feed = root / "manifest.json"
            asset = {
                "os": "windows", "arch": "x86_64", "format": "setup",
                "url": f"https://github.com/example/cdm/releases/download/v{version}/{name}",
                "size": len(payload), "sha256": sha256,
            }
            feed.write_text(json.dumps({"assets": [asset]}), encoding="utf-8")
            gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")
            # Per-OS update manifests share the release directory and must not
            # count as a second Windows installer.
            (public / "update-rc-windows-x86_64.json").write_text("{}", encoding="utf-8")
            (public / f"cdm-{version}-linux-x86_64.pkg.tar.zst.sig").write_bytes(b"sig")
            gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")
            asset["signature"] = base64.b64encode(b"s" * 64).decode("ascii")
            feed.write_text(json.dumps({"assets": [asset]}), encoding="utf-8")
            gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")
            asset["signature"] = base64.b64encode(b"s" * 63).decode("ascii")
            feed.write_text(json.dumps({"assets": [asset]}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "base64 Ed25519"):
                gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")
            del asset["signature"]
            feed.write_text(json.dumps({"assets": [asset]}), encoding="utf-8")
            (public / "unexpected.msi").touch()
            with self.assertRaisesRegex(ValueError, "only one Windows installer"):
                gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")
            (public / "unexpected.msi").unlink()
            asset["sha256"] = "0" * 64
            feed.write_text(json.dumps({"assets": [asset]}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "release feed"):
                gate["verify_feed"](feed, public, setup, f"v{version}", "example/cdm")

    def test_release_accepts_an_explicitly_unsigned_candidate(self):
        gate = runpy.run_path(str(VERSION_SCRIPT.parent / "verify-windows-release.py"))
        version = "0.4.2-rc1"
        commit = "a" * 40
        update_public_key = "c" * 64
        build = {"version": version, "commit": commit, "msi_version": "0.4.513",
                 "update_public_key": update_public_key}
        payload = b"synthetic unsigned setup stand-in"
        sha256 = hashlib.sha256(payload).hexdigest()
        name = f"cdm-{version}-windows-x86_64-setup.exe"
        with tempfile.TemporaryDirectory() as directory:
            candidate = Path(directory) / "candidate"
            candidate.mkdir()
            setup = candidate / name
            setup.write_bytes(payload)
            (candidate / "build.json").write_text(json.dumps(build), encoding="utf-8")
            (candidate / "candidate.json").write_text(json.dumps({
                **build, "file": name, "sha256": sha256,
                "publisher": "unsigned", "thumbprint": "",
            }), encoding="utf-8")
            verify = gate["verify_candidate"]

            # A qualification record is required unless the caller opts in.
            with self.assertRaisesRegex(ValueError, "allow-unsigned"):
                verify(candidate, commit, version, None, update_public_key)
            self.assertEqual(
                verify(candidate, commit, version, None, update_public_key, True), setup)

            # A signed candidate cannot silently skip its qualification record.
            signed = json.loads((candidate / "candidate.json").read_text(encoding="utf-8"))
            signed.update(publisher="CN=Fixture", thumbprint="B" * 40)
            (candidate / "candidate.json").write_text(json.dumps(signed), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "must not claim a publisher"):
                verify(candidate, commit, version, None, update_public_key, True)

            # The binding checks still apply without Authenticode.
            signed.update(publisher="unsigned", thumbprint="")
            (candidate / "candidate.json").write_text(json.dumps(signed), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "update verification key"):
                verify(candidate, commit, version, None, "d" * 64, True)
            with self.assertRaisesRegex(ValueError, "release commit and version"):
                verify(candidate, "b" * 40, version, None, update_public_key, True)
            setup.write_bytes(payload + b"!")
            with self.assertRaisesRegex(ValueError, "exact setup"):
                verify(candidate, commit, version, None, update_public_key, True)
            setup.write_bytes(payload)

            # A qualification record cannot be combined with --allow-unsigned.
            result = subprocess.run(
                [sys.executable, "-B", str(VERSION_SCRIPT.parent / "verify-windows-release.py"),
                 "--candidate", str(candidate), "--commit", commit, "--version", version,
                 "--record", str(candidate / "record.json"), "--allow-unsigned",
                 "--update-public-key", update_public_key],
                text=True, capture_output=True, check=False,
            )
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn("cannot be combined", result.stderr)
            self.assertNotIn("Traceback", result.stderr)


if __name__ == "__main__":
    unittest.main()
