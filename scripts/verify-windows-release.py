"""Bind a reviewed qualification record and the update feed to one Windows setup.

Signed releases require a qualification record and a verified publisher.  Releases
that predate the Authenticode certificate pass ``--allow-unsigned`` instead; the
candidate must then declare itself unsigned, and the commit, version, MSI
version, update verification key, and setup SHA-256 are still enforced.
"""

import argparse
import base64
import binascii
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys


CHECKS = (
    "offline_install",
    "running_upgrade_resume",
    "rc_to_stable_and_downgrade",
    "rollback",
    "uninstall_and_second_account",
    "path_opt_in_and_cleanup",
    "missing_and_modified_payload",
    "windows_ctest_rust_protocol",
    "staged_desktop",
    "installed_desktop_login_tray",
    "browser_staged_and_installed",
    "linux_full_ctest_and_rust",
    "windows_sleep_and_shutdown",
)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify_candidate(directory, commit, version, record, update_public_key,
                     allow_unsigned=False):
    name = f"cdm-{version}-windows-x86_64-setup.exe"
    setup = directory / name
    expected = {name, "candidate.json", "build.json"}
    require({entry.name for entry in directory.iterdir()} == expected,
            "the candidate artifact must contain one setup and its two records")
    require(record is not None or allow_unsigned,
            "an unsigned candidate must opt in with --allow-unsigned")
    candidate = json.loads((directory / "candidate.json").read_text(encoding="utf-8"))
    build = json.loads((directory / "build.json").read_text(encoding="utf-8"))
    with setup.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    for data in [build, candidate] + ([record] if record is not None else []):
        require(data["commit"] == commit and data["version"] == version,
                "qualification, signing, and build records must identify the release commit and version")
    require(candidate["file"] == name and candidate["sha256"] == digest,
            "the candidate must identify the exact setup SHA-256")
    if record is not None:
        require(record["sha256"] == digest,
                "qualification must identify the exact setup SHA-256")
        require(candidate["msi_version"] == build["msi_version"] == record["msi_version"],
                "MSI versions differ across the build, signed candidate and test record")
    else:
        require(candidate["msi_version"] == build["msi_version"],
                "MSI versions differ across the build and candidate records")
    require(re.fullmatch(r"[0-9a-f]{64}", update_public_key)
            and candidate["update_public_key"] == build["update_public_key"] == update_public_key,
            "the candidate must use the current release update verification key")
    if allow_unsigned:
        require(candidate["publisher"] == "unsigned" and candidate["thumbprint"] == "",
                "an unsigned candidate must not claim a publisher or thumbprint")
    else:
        require(re.fullmatch(r"[A-Fa-f0-9]{40}", candidate["thumbprint"])
                and candidate["publisher"].strip(), "missing verified publisher")
    if record is not None:
        for field in ("tester", "windows_build", "linux_environment"):
            require(isinstance(record[field], str) and record[field].strip(), f"missing {field}")
        for check in CHECKS:
            result = record["checks"][check]
            require(result["result"] == "pass" and result["evidence"].strip(),
                    f"{check} needs a passing result and evidence")
    return setup


def verify_feed(feed_path, public_dir, setup, tag, repository):
    feed = json.loads(feed_path.read_text(encoding="utf-8"))
    windows = [asset for asset in feed["assets"] if asset["os"] == "windows"]
    public = public_dir / setup.name
    with setup.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    expected = {
        "os": "windows",
        "arch": "x86_64",
        "format": "setup",
        "url": f"https://github.com/{repository}/releases/download/{tag}/{setup.name}",
        "sha256": digest,
        "size": setup.stat().st_size,
    }
    # Signed feeds add an Ed25519 signature over the setup SHA-256 digest.
    allowed = set(expected) | {"signature"}
    asset = windows[0] if len(windows) == 1 else {}
    require(set(expected) <= set(asset) <= allowed
            and all(asset.get(key) == value for key, value in expected.items()),
            "the release feed must identify the exact setup as its sole Windows asset")
    if "signature" in asset:
        try:
            signature = base64.b64decode(asset["signature"], validate=True)
        except (TypeError, binascii.Error, ValueError):
            signature = b""
        require(len(signature) == 64,
                "the Windows setup signature must be a base64 Ed25519 signature")
    sidecars = {".json", ".sig", ".txt"}
    installers = {path for path in public_dir.iterdir()
                  if path.is_file()
                  and path.suffix.lower() not in sidecars
                  and ("-windows-" in path.name.lower()
                       or path.suffix.lower() in (".exe", ".msi", ".msix", ".zip"))}
    require(installers == {public},
            "the release directory must contain only one Windows installer")
    with public.open("rb") as stream:
        require(hashlib.file_digest(stream, "sha256").hexdigest() == digest,
                "the public setup differs from the candidate setup")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate", type=Path, required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--record", type=Path,
                        help="qualification record; required unless --allow-unsigned")
    parser.add_argument("--allow-unsigned", action="store_true",
                        help="accept a candidate that is not Authenticode-signed")
    parser.add_argument("--update-public-key", required=True)
    parser.add_argument("--copy-to", type=Path)
    parser.add_argument("--feed", type=Path)
    parser.add_argument("--public-dir", type=Path)
    parser.add_argument("--tag")
    parser.add_argument("--repository")
    args = parser.parse_args()
    if args.record is None and not args.allow_unsigned:
        parser.error("--record is required unless --allow-unsigned is set")
    if args.record is not None and args.allow_unsigned:
        parser.error("--allow-unsigned cannot be combined with --record")
    try:
        record = (json.loads(args.record.read_text(encoding="utf-8"))
                  if args.record is not None else None)
        setup = verify_candidate(args.candidate, args.commit, args.version, record,
                                 args.update_public_key, args.allow_unsigned)
        if args.copy_to:
            shutil.copy2(setup, args.copy_to / setup.name)
        if args.feed:
            verify_feed(args.feed, args.public_dir, setup, args.tag, args.repository)
    except (AttributeError, KeyError, OSError, TypeError, ValueError) as error:
        sys.exit(f"Windows release qualification: {error}")
    state = "unsigned" if args.allow_unsigned else "qualified"
    print(f"Verified {state} Windows installer {setup.name}")


if __name__ == "__main__":
    main()
