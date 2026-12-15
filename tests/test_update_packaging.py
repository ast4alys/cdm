#!/usr/bin/env python3
"""Check the Windows and macOS package definitions.

Native package builds run separately.
"""

from __future__ import annotations

import pathlib
import plistlib
import sys
from xml.etree import ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parents[1]


def check_macos() -> None:
    template = (ROOT / "packaging" / "macos" / "Info.plist.in").read_text(
        encoding="utf-8"
    )
    rendered = (
        template.replace("@CDM_VERSION@", "0.4.0")
        .replace("@CDM_BUILD_VERSION@", "40501")
        .replace("@CDM_MINIMUM_SYSTEM_VERSION@", "11.0")
    )
    plist = plistlib.loads(rendered.encode("utf-8"))
    assert plist["CFBundleIdentifier"] == "io.github.opu_hossain.cdm"
    assert plist["CFBundleExecutable"] == "cdm-gui"
    assert plist["CFBundleShortVersionString"] == "0.4.0"
    assert plist["CFBundleVersion"] == "40501"
    assert plist["LSMinimumSystemVersion"] == "11.0"

    for name in ("build-bundle.sh", "build-pkg.sh", "notarize.sh"):
        script = ROOT / "packaging" / "macos" / name
        assert script.exists(), name
        assert script.stat().st_mode & 0o111, f"{name} is not executable"
        text = script.read_text(encoding="utf-8")
        assert "set -euo pipefail" in text, name
    assert "install-source" in (ROOT / "packaging" / "macos" / "build-pkg.sh").read_text(
        encoding="utf-8"
    )


def check_wix() -> None:
    directory = ROOT / "packaging" / "windows"
    path = directory / "cdm.wxs"
    root = ET.parse(path).getroot()
    namespace = "{http://wixtoolset.org/schemas/v4/wxs}"
    package = root.find(f"{namespace}Package")
    assert package is not None
    assert package.get("Scope") == "perUser"
    upgrade = package.get("UpgradeCode")
    assert upgrade and len(upgrade) == 36
    text = path.read_text(encoding="utf-8")
    assert "InstallSourceMarker" in text
    assert "$(var.MarkerSource)" in text
    assert root.find(f".//{namespace}ComponentGroupRef[@Id='DesktopPayload']") is not None
    bundle = ET.parse(directory / "bundle.wxs").getroot().find(f"{namespace}Bundle")
    assert bundle is not None and bundle.get("Compressed") == "yes"
    chain = bundle.find(f"{namespace}Chain")
    assert chain is not None and len(chain) == 1
    assert chain[0].tag == f"{namespace}MsiPackage"
    assert chain[0].get("Compressed") == "yes" and chain[0].get("Visible") == "no"
    assert "DownloadUrl" not in chain[0].attrib


def main() -> None:
    check_macos()
    check_wix()
    print("update packaging definitions are valid")


if __name__ == "__main__":
    sys.exit(main())
