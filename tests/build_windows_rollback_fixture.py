# SPDX-License-Identifier: MIT
"""Build a test bundle that fails after its file replacement script runs."""

import argparse
from pathlib import Path
import runpy
import shutil
import subprocess
import xml.etree.ElementTree as ET


WINDOWS = Path(__file__).resolve().parents[1] / "packaging" / "windows"
WIX = "http://wixtoolset.org/schemas/v4/wxs"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--numeric-version", required=True,
                        help="the MSI version of the newer fixture")
    parser.add_argument("--product-version", required=True,
                        help="the semantic version of the newer fixture")
    args = parser.parse_args()
    wix = shutil.which("wix")
    if not wix:
        parser.error("WiX 4.0.6 must be on PATH")
    stage = args.stage.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)

    prepare = runpy.run_path(str(WINDOWS / "prepare-msi.py"))
    payload = output / "payload.wxs"
    payload_bytes = prepare["write_payload"](stage, list(prepare["payload_files"](stage)), payload)
    marker = output / "install-source"
    marker.write_bytes(b"msi")
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                    WINDOWS / "build-lifecycle.ps1", "-Out", output, "-Test"], check=True)
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                    WINDOWS / "build-setup-wizard.ps1", "-Out", output], check=True)

    authoring = ET.parse(WINDOWS / "cdm.wxs")
    package = authoring.find(f"{{{WIX}}}Package")
    test_action = "CdmTestFailAfterInstallFiles"
    ET.SubElement(package, f"{{{WIX}}}CustomAction", Id=test_action,
                  BinaryRef="CdmLifecycle", DllEntry=test_action, Execute="deferred",
                  Impersonate="yes", Return="check")
    sequence = package.find(f"{{{WIX}}}InstallExecuteSequence")
    ET.SubElement(sequence, f"{{{WIX}}}Custom", Action=test_action,
                  After="InstallFiles", Condition="WIX_UPGRADE_DETECTED")
    fixture = output / "rollback.wxs"
    authoring.write(fixture, encoding="utf-8", xml_declaration=True)

    # Use the same UpgradeCodes and install path as the MSI under test.
    # Keep the faulty bundle and MSI outside all release output directories.
    msi = output / "rollback-fixture.msi"
    bundle = output / "rollback-fixture.exe"
    versions = ["-d", f"MsiVersion={args.numeric_version}",
                "-d", f"ProductVersion={args.product_version}",
                "-d", f"EstimatedSizeKiB={(payload_bytes + len(b'msi') + 1023) // 1024}",
                "-d", f"IconSource={WINDOWS.parents[1] / 'resources/cdm.ico'}"]
    # wix.cmd is also supported for the locally unpacked pinned WiX tool.
    subprocess.run([wix, "build", "-arch", "x64", *versions,
                    "-d", f"MarkerSource={marker}", "-d", f"LifecycleSource={output / 'cdm-lifecycle.dll'}",
                    fixture, payload, "-o", msi], check=True)
    subprocess.run([wix, "build", "-arch", "x64", "-ext", "WixToolset.Bal.wixext/4.0.6",
                    "-ext", "WixToolset.Util.wixext/4.0.6",
                    *versions, "-d", f"MsiSource={msi}",
                    "-d", f"SetupFileName={bundle.name}",
                    "-d", f"SetupTheme={WINDOWS / 'setup-theme.xml'}",
                    "-d", f"SetupLicense={output / 'setup-license.rtf'}",
                    "-d", f"SetupRail={output / 'setup-rail.png'}",
                    "-d", f"SetupWizard={output / 'cdm-setup-wizard.dll'}",
                    WINDOWS / "bundle.wxs",
                    "-o", bundle], check=True)
    print(bundle)


if __name__ == "__main__":
    main()
