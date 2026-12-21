#!/usr/bin/env python3
"""Phase 7 hardening checks: SBOM, rollout controls, policy docs, automation."""

from __future__ import annotations

import json
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
VERSION = ROOT / "scripts" / "version.py"
MANIFEST = ROOT / "scripts" / "gen-update-manifest.py"
SBOM = ROOT / "scripts" / "gen-sbom.py"


def read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8")


def check_docs() -> None:
    security = read("SECURITY.md")
    for needle in ("Supported versions", "min_supported", "3 business days",
                   "Triage and severity", "Disclosure", "Dependabot"):
        assert needle in security, f"SECURITY.md missing {needle!r}"

    key_rotation = read("docs/key-rotation.md")
    for needle in ("Rotating a tag key", "Compromised tag key",
                   "Rotating the manifest key", "Revoke"):
        assert needle in key_rotation, f"key rotation runbook missing {needle!r}"

    deprecation = read("docs/deprecation-policy.md")
    for needle in ("two minor", "min_supported", "IPC", "Database", "kill_switch"):
        assert needle in deprecation, f"deprecation policy missing {needle!r}"

    reproducible = read("docs/reproducible-builds.md")
    for needle in ("SOURCE_DATE_EPOCH", "scripts/gen-sbom.py",
                   "check-reproducible-build.sh", "SLSA"):
        assert needle in reproducible, f"reproducible docs missing {needle!r}"


def check_automation() -> None:
    dependabot = read(".github/dependabot.yml")
    assert "github-actions" in dependabot
    assert "/cdm-gui" in dependabot
    assert "weekly" in dependabot
    try:
        import yaml  # noqa: PLC0415
    except ImportError:
        pass
    else:
        parsed = yaml.safe_load(dependabot)
        assert parsed["version"] == 2
        ecosystems = {item["package-ecosystem"] for item in parsed["updates"]}
        assert ecosystems == {"github-actions", "cargo"}


def check_release_workflow() -> None:
    workflow = read(".github/workflows/release.yml")
    for needle in (
        "scripts/verify-release-tag.py",
        "gen-sbom.py",
        "uses: actions/attest@",
        "SOURCE_DATE_EPOCH",
        "DOWNLOADMGR_REPRODUCIBLE_BUILD",
        "--kill-switch",
        "windows-package.yml",
        "windows-unsigned-setup",
        "--allow-unsigned",
    ):
        assert needle in workflow, f"release workflow missing {needle!r}"
    assert "stage-unsigned-windows" not in workflow, (
        "the unsigned release workflow should assemble the Windows candidate in publish"
    )
    assert "sign-windows:" not in workflow, (
        "signed Windows jobs belong in release-signed.yml"
    )
    assert '--min-supported "$RELEASE_VERSION"' not in workflow, (
        "the workflow must let gen-update-manifest.py apply the support policy"
    )

    for release in (workflow, read(".github/workflows/release-signed.yml")):
        for needle in (
            "RELEASE_GPG_PRIVATE_KEY",
            "scripts/sign-linux-release.sh packages",
            "scripts/sign-linux-release.sh checksums",
            "SHA256SUMS.txt.asc",
        ):
            assert needle in release, f"release workflow missing {needle!r}"
    signer = read("scripts/sign-linux-release.sh")
    for needle in ("--detach-sign", "--verify", 'deb tar.gz AppImage'):
        assert needle in signer, f"Linux release signer missing {needle!r}"

    cmake = read("CMakeLists.txt")
    assert "DOWNLOADMGR_REPRODUCIBLE_BUILD" in cmake
    assert (ROOT / "scripts/check-reproducible-build.sh").stat().st_mode & 0o111


def check_version_policy() -> None:
    cases = {
        "0.4.1": "0.3.0",
        "0.3.1": "0.2.0",
        "0.1.9": "0.0.0",
        "0.0.1": "0.0.0",
        "1.4.2": "1.3.0",
        "2.0.1": "2.0.0",
        "0.4.0-rc1": "0.3.0",
        "1.4.2-rc1+build.5": "1.3.0",
        "2.0.0-rc1": "2.0.0",
    }
    for version, expected in cases.items():
        result = subprocess.run(
            [sys.executable, "-c",
             "import sys; sys.path.insert(0, 'scripts'); "
             "import version; print(version.minimum_supported(sys.argv[1]))",
             version],
            cwd=ROOT,
            text=True,
            capture_output=True,
            check=True,
        )
        assert result.stdout.strip() == expected, (version, result.stdout)


def check_manifest_controls() -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-hardening-") as temp:
        directory = pathlib.Path(temp)
        assets = directory / "dist"
        assets.mkdir()
        (assets / "cdm-0.4.1-linux-x86_64.AppImage").write_bytes(b"image")
        (assets / "install.sh").write_text("#!/bin/sh\n", encoding="utf-8")
        out = directory / "manifests"
        result = subprocess.run(
            [sys.executable, "-B", str(MANIFEST),
             "--release-file", str(ROOT / ".release.toml"),
             "--assets", str(assets), "--out-dir", str(out),
             "--channel", "stable", "--version", "0.4.1",
             "--tag", "v0.4.1",
             "--notes-url", "https://example.invalid/releases/v0.4.1",
             "--base-url", "https://example.invalid/assets",
             "--rollout", "25", "--kill-switch",
             "--released-at", "2026-12-04T00:00:00Z"],
            text=True,
            capture_output=True,
            check=False,
        )
        assert result.returncode == 0, result.stdout + result.stderr
        manifest = json.loads((out / "update-stable.json").read_text())
        assert manifest["kill_switch"] is True
        assert manifest["rollout"] == 25
        assert manifest["min_supported"] == "0.3.0"
        assert manifest["assets"][0]["format"] == "appimage"
        assert subprocess.run(
            [sys.executable, "-B", str(MANIFEST), "--check",
             str(out / "update-stable.json")],
            capture_output=True,
            check=False,
        ).returncode == 0
        check_release_feeds(directory, out)


def check_release_feeds(directory: pathlib.Path, published: pathlib.Path) -> None:
    mock_gh = directory / "gh"
    mock_gh.write_text("""#!/usr/bin/env python3
import os
import shutil
import sys
from pathlib import Path

assets = Path(os.environ["PUBLISHED_ASSETS"])
assert sys.argv[1] == "release"
command = sys.argv[2]
if command == "list":
    if list(assets.iterdir()):
        print("v0.4.1")
elif command == "view":
    print(*(path.name for path in assets.iterdir()), sep="\\n")
elif command == "download":
    pattern = sys.argv[sys.argv.index("--pattern") + 1]
    destination = Path(sys.argv[sys.argv.index("--dir") + 1])
    matches = list(assets.glob(pattern))
    assert matches, pattern
    for path in matches:
        shutil.copyfile(path, destination / path.name)
else:
    sys.exit(f"Unexpected command: {sys.argv}")
""", encoding="utf-8")
    mock_gh.chmod(0o700)
    destination = directory / "next-release"
    destination.mkdir()
    env = dict(os.environ, PATH=f"{directory}{os.pathsep}{os.environ['PATH']}",
               PUBLISHED_ASSETS=str(published), RELEASE_ROLLOUT="100",
               RELEASE_KILL_SWITCH="false")

    def preserve(channel, version, **controls):
        return subprocess.run(
            ["bash", str(ROOT / "scripts/preserve-update-feeds.sh"),
             channel, version, str(destination)],
            env=dict(env, **controls), capture_output=True, text=True,
        )

    rc = preserve("rc", "0.4.2-rc1")
    assert rc.returncode == 0 and rc.stdout.strip() == "true", rc
    for source in published.glob("update-stable*.json"):
        assert (destination / source.name).read_bytes() == source.read_bytes()

    backfill = preserve("stable", "0.4.0")
    assert backfill.returncode == 0 and backfill.stdout.strip() == "false", backfill
    withdrawn = preserve("stable", "0.4.0", RELEASE_KILL_SWITCH="true")
    assert withdrawn.returncode != 0 and "active release" in withdrawn.stderr
    active = preserve("stable", "0.4.1", RELEASE_KILL_SWITCH="true")
    assert active.returncode == 0 and active.stdout.strip() == "true", active

    rc_manifest = published / "update-rc.json"
    manifest = json.loads((published / "update-stable.json").read_bytes())
    manifest.update(channel="rc", version="0.4.2-rc1", tag="v0.4.2-rc1")
    rc_manifest.write_text(json.dumps(manifest), encoding="utf-8")
    stable = preserve("stable", "0.4.2")
    assert stable.returncode == 0 and stable.stdout.strip() == "true", stable
    assert (destination / rc_manifest.name).read_bytes() == rc_manifest.read_bytes()

    stable_manifest = published / "update-stable.json"
    original = stable_manifest.read_bytes()
    manifest = json.loads(original)
    manifest["assets"][0]["signature"] = "A" * 86 + "=="
    stable_manifest.write_text(json.dumps(manifest), encoding="utf-8")
    missing_signature = preserve("rc", "0.4.2-rc1")
    assert missing_signature.returncode != 0
    assert "require a detached feed signature" in missing_signature.stderr
    detached = stable_manifest.with_suffix(".json.sig")
    detached.write_text("invalid", encoding="ascii")
    assert preserve("rc", "0.4.2-rc1").returncode != 0
    detached.write_text("A" * 86 + "==\n", encoding="ascii")
    assert preserve("rc", "0.4.2-rc1").returncode == 0
    assert (destination / detached.name).read_bytes() == detached.read_bytes()
    detached.unlink()
    manifest = json.loads(original)
    del manifest["assets"]
    stable_manifest.write_text(json.dumps(manifest), encoding="utf-8")
    assert preserve("rc", "0.4.2-rc1").returncode != 0


def check_sbom() -> None:
    with tempfile.TemporaryDirectory(prefix="cdm-sbom-test-") as temp:
        directory = pathlib.Path(temp)
        assets = directory / "dist"
        assets.mkdir()
        (assets / "cdm-0.4.1-linux-x86_64.tar.gz").write_bytes(b"tarball")
        (assets / "install.sh").write_text("#!/bin/sh\n", encoding="utf-8")
        first = directory / "first.json"
        second = directory / "second.json"
        for output in (first, second):
            result = subprocess.run(
                [sys.executable, "-B", str(SBOM),
                 "--assets", str(assets), "--out", str(output),
                 "--version", "0.4.1", "--commit", "abc1234",
                 "--timestamp", "2026-12-04T00:00:00Z"],
                text=True,
                capture_output=True,
                check=False,
            )
            assert result.returncode == 0, result.stdout + result.stderr
        assert first.read_bytes() == second.read_bytes()
        document = json.loads(first.read_text())
        assert document["bomFormat"] == "CycloneDX"
        assert document["metadata"]["component"]["version"] == "0.4.1"
        names = {component["name"] for component in document["components"]}
        assert names == {"cdm-0.4.1-linux-x86_64.tar.gz", "install.sh"}
        assert subprocess.run(
            [sys.executable, "-B", str(SBOM), "--check", str(first)],
            capture_output=True,
            check=False,
        ).returncode == 0

        document["components"][0]["hashes"][0]["content"] = "not-a-hash"
        first.write_text(json.dumps(document), encoding="utf-8")
        assert subprocess.run(
            [sys.executable, "-B", str(SBOM), "--check", str(first)],
            capture_output=True,
            check=False,
        ).returncode != 0


def main() -> None:
    check_docs()
    check_automation()
    check_release_workflow()
    check_version_policy()
    check_manifest_controls()
    check_sbom()
    print("Phase 7 hardening checks passed")


if __name__ == "__main__":
    sys.exit(main())
