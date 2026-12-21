#!/usr/bin/env python3
"""Apply one release bump to the metadata and its checked-in references.

All version parsing and formatting lives in scripts/version.py; this script only
mutates the files that carry the resolved values.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import sys
import tempfile

# Import the version service from this directory.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import changelog  # noqa: E402
import version as version_service  # noqa: E402


ROOT = Path(__file__).resolve().parent.parent
DOCS = version_service.DOC_FILES
FILES = (
    ".release.toml",
    "packaging/arch/PKGBUILD",
    "packaging/aur/cdm-bin/PKGBUILD",
    "packaging/aur/cdm-bin/.SRCINFO",
    "packaging/fedora/cdm.spec",
    "packaging/flatpak/io.github.opu_hossain.cdm.yml",
    "install.sh",
    "browser/chromium/manifest.json",
    "browser/firefox/manifest.json",
    "cdm-gui/Cargo.toml",
    "cdm-gui/Cargo.lock",
    changelog.CHANGELOG,
    version_service.SECURITY_POLICY,
    *DOCS,
)


def one(text, pattern, replacement, name):
    changed, count = re.subn(pattern, replacement, text, count=1, flags=re.MULTILINE)
    if count != 1:
        raise ValueError(f"{name}: expected one matching version field")
    return changed


def replace_value(text, old, new, name):
    if old != new:
        if old not in text:
            raise ValueError(f"{name}: current version {old} is missing")
        return text.replace(old, new)
    return text


def next_release(kind, current, requested):
    version = current.version
    rc = current.rc
    channel = current.channel

    if kind == "rc":
        if requested is not None and (
            not requested.isascii() or not requested.isdecimal() or int(requested) < 1
        ):
            raise ValueError("RC number must be a positive decimal integer")
        rc = int(requested) if requested is not None else rc + 1
        channel = "rc"
    elif kind == "rcreset":
        rc, channel = 1, "rc"
    elif kind == "stable":
        channel = "stable"
    elif kind in ("major", "minor", "patch"):
        major, minor, patch = map(int, version.split("."))
        if kind == "major":
            major, minor, patch = major + 1, 0, 0
        elif kind == "minor":
            minor, patch = minor + 1, 0
        else:
            patch += 1
        version, rc, channel = f"{major}.{minor}.{patch}", 1, "rc"
    else:
        raise ValueError("usage: bump rc [N] | rcreset | stable | patch | minor | major")
    if kind != "rc" and requested is not None:
        raise ValueError(f"{kind} does not accept an RC number")

    return version_service.Release(
        channel=channel,
        version=version,
        rc=rc,
        publish=current.publish,
    )


def bump(kind, requested=None):
    original = {name: (ROOT / name).read_text(encoding="utf-8") for name in FILES}
    current = version_service.load_release(ROOT / ".release.toml")
    new = next_release(kind, current, requested)
    msi_version = new.windows_msi

    updated = dict(original)
    updated[".release.toml"] = version_service.update_release_text(
        original[".release.toml"], new, ".release.toml"
    )
    security = version_service.SECURITY_POLICY
    updated[security] = version_service.update_security_policy(original[security], new)

    pkgbuild = original["packaging/arch/PKGBUILD"]
    updated["packaging/arch/PKGBUILD"] = one(
        pkgbuild, r"^pkgver=.*$", f"pkgver={new.arch}", "packaging/arch/PKGBUILD"
    )
    updated["packaging/arch/PKGBUILD"] = one(
        updated["packaging/arch/PKGBUILD"],
        r"^pkgrel=.*$",
        "pkgrel=1",
        "packaging/arch/PKGBUILD",
    )

    aur = original["packaging/aur/cdm-bin/PKGBUILD"]
    updated["packaging/aur/cdm-bin/PKGBUILD"] = one(
        aur, r"^pkgver=.*$", f"pkgver={new.arch}", "packaging/aur/cdm-bin/PKGBUILD"
    )
    updated["packaging/aur/cdm-bin/PKGBUILD"] = one(
        updated["packaging/aur/cdm-bin/PKGBUILD"],
        r"^pkgrel=.*$",
        "pkgrel=1",
        "packaging/aur/cdm-bin/PKGBUILD",
    )

    srcinfo = original["packaging/aur/cdm-bin/.SRCINFO"]
    srcinfo = one(
        srcinfo,
        r"^\tpkgver = .*$",
        f"\tpkgver = {new.arch}",
        "packaging/aur/cdm-bin/.SRCINFO",
    )
    srcinfo = re.sub(
        r"^(\tsource_[^=]+ = .*)$",
        lambda match: match.group(1).replace(current.product, new.product),
        srcinfo,
        flags=re.MULTILINE,
    )
    updated["packaging/aur/cdm-bin/.SRCINFO"] = srcinfo

    spec = original["packaging/fedora/cdm.spec"]
    spec = one(
        spec, r"^Version:\s+.*$", f"Version:        {new.version}",
        "packaging/fedora/cdm.spec",
    )
    spec = one(
        spec, r"^Release:\s+.*$", f"Release:        {new.rpm_release}%{{?dist}}",
        "packaging/fedora/cdm.spec",
    )
    spec = replace_value(spec, f"v{current.product}", f"v{new.product}",
                         "packaging/fedora/cdm.spec")
    spec = replace_value(spec, f"cdm-{current.product}", f"cdm-{new.product}",
                         "packaging/fedora/cdm.spec")
    updated["packaging/fedora/cdm.spec"] = spec

    flatpak = original["packaging/flatpak/io.github.opu_hossain.cdm.yml"]
    updated["packaging/flatpak/io.github.opu_hossain.cdm.yml"] = replace_value(
        flatpak,
        f"tag: v{current.product}",
        f"tag: v{new.product}",
        "packaging/flatpak/io.github.opu_hossain.cdm.yml",
    )

    install_script = original["install.sh"]
    updated["install.sh"] = one(
        install_script,
        r'^CDM_VERSION_DEFAULT="[^"]+"$',
        f'CDM_VERSION_DEFAULT="{new.product}"',
        "install.sh",
    )

    for browser in ("chromium", "firefox"):
        name = f"browser/{browser}/manifest.json"
        updated[name] = one(
            original[name], r'^(\s*"version": )"[^"]+"(,\s*)$',
            rf'\g<1>"{new.extension}"\g<2>', name,
        )

    cargo = original["cdm-gui/Cargo.toml"]
    updated["cdm-gui/Cargo.toml"] = one(
        cargo, r'^version\s*=\s*"[^"]+"$', f'version = "{new.product}"',
        "cdm-gui/Cargo.toml",
    )
    lock = original["cdm-gui/Cargo.lock"]
    updated["cdm-gui/Cargo.lock"] = one(
        lock,
        r'(?ms)(^\[\[package\]\]\nname = "cdm-gui"\nversion = ")[^"]+(")',
        rf'\g<1>{new.product}\g<2>',
        "cdm-gui/Cargo.lock",
    )

    # Snapshot [Unreleased] into the new version's section. Older changelog
    # sections and historical version strings are never rewritten.
    updated[changelog.CHANGELOG] = changelog.ensure_release_section(
        original[changelog.CHANGELOG],
        new.product,
        version_service.build_date(),
    )

    for name in DOCS:
        text = original[name]
        if (name == "docs/RELEASE_CHECKLIST.md"
                and current.package == current.product
                and current.package != new.package):
            text = text.replace(f"internal version `{current.package}`",
                                "internal version `__CDM_PACKAGE_VERSION__`")
        text = replace_value(text, current.product, new.product, name)
        if name == "docs/RELEASE_CHECKLIST.md":
            if current.package != current.product and current.package != new.package:
                text = replace_value(text, current.package, new.package, name)
            text = text.replace("__CDM_PACKAGE_VERSION__", new.package)
            if current.product != new.product:
                text = text.replace("- [x] ", "- [ ] ")
                text = re.sub(r"(^- \[ \] Verify local CPack package names[^\n]*?) \(2026-\d\d-\d\d\)",
                              r"\1", text, flags=re.MULTILINE)
        updated[name] = text

    # Validate all expected files and patterns before writing any of them.
    pending = []
    try:
        for name, contents in updated.items():
            if contents == original[name]:
                continue
            target = ROOT / name
            with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8",
                                             dir=target.parent, delete=False) as output:
                output.write(contents)
                pending.append((Path(output.name), target))
            os.chmod(pending[-1][0], target.stat().st_mode)
        for temporary, target in pending:
            os.replace(temporary, target)
    finally:
        for temporary, _ in pending:
            temporary.unlink(missing_ok=True)
    print(f"release version: {new.product} (package {new.package}, Windows MSI {msi_version})")


if __name__ == "__main__":
    try:
        if len(sys.argv) not in (2, 3):
            raise ValueError("usage: sync-release-version.py KIND [RC_NUMBER]")
        bump(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None)
    except (OSError, ValueError) as error:
        print(f"release bump: {error}", file=sys.stderr)
        sys.exit(1)
