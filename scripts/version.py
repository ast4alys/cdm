#!/usr/bin/env python3
"""Single source of truth for cdm release versions.

`.release.toml` is parsed only here. Every build file, release script, and
package manifest consumes the resolved values through this module or its CLI:

    version.py show                 key=value view of every resolved field
    version.py get KEY              one resolved field (used by shell/CMake)
    version.py check                fail if any checked-in reference drifts
    version.py emit-c PATH          generated cdm_version.h
    version.py emit-rust PATH       generated cdm_version.rs constants
    version.py emit-json PATH       build metadata for CI/SBOM
    version.py windows-msi          numeric MSI and Burn version
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path

import changelog

ROOT = Path(__file__).resolve().parent.parent
RELEASE_FILE = ROOT / ".release.toml"

RELEASE_KEYS = ("channel", "version", "rc", "publish")
DOC_FILES = (
    "README.md",
    "CONTRIBUTING.md",
    "docs/RELEASE_CHECKLIST.md",
)
SECURITY_POLICY = "SECURITY.md"
CHECKS = (
    ("CMakeLists.txt", ("scripts/version.py", "emit-c", "cdm_version.h")),
    (".github/workflows/release.yml", ("scripts/version.py",)),
    ("scripts/cdm-release", ("scripts/version.py",)),
    ("scripts/generate_release_artifacts.sh", ("scripts/version.py",)),
    ("scripts/gen-update-manifest.py", ("import version",)),
    ("scripts/sync-release-version.py", ("import version",)),
    ("cdm-gui/build.rs", ("version.py",)),
)

_BASE_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
# The product version may carry an RC or build suffix (`0.4.0-rc1`); the
# support window is still derived from its MAJOR.MINOR line.
_PRODUCT_RE = re.compile(
    r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)"
    r"(?:-[0-9A-Za-z.-]+)?(?:\+[0-9A-Za-z.-]+)?$"
)
_FIELD_LINE_RE = re.compile(
    r"^(?P<indent>\s*)(?P<key>channel|version|rc|publish)(?P<sep>\s*=\s*)(?P<value>.*)$"
)


class VersionError(ValueError):
    """A malformed release file or a version reference mismatch."""


def minimum_supported(version: str) -> str:
    """Oldest version that still receives updates.

    The project supports the current minor line and the one before it. For a
    ``0.x`` product, the minor component is the compatibility boundary, so the
    same rule applies to ``0.MINOR`` releases.
    """
    match = _PRODUCT_RE.match(version)
    if not match:
        raise VersionError("version must be MAJOR.MINOR.PATCH")
    major, minor, _patch = (int(part) for part in match.groups())
    if minor > 0:
        return f"{major}.{minor - 1}.0"
    return f"{major}.0.0"


@dataclass(frozen=True)
class Release:
    channel: str
    version: str
    rc: int
    publish: bool = True

    def __post_init__(self) -> None:
        if self.channel not in ("rc", "stable"):
            raise VersionError('channel must be "rc" or "stable"')
        if not _BASE_RE.match(self.version):
            raise VersionError("version must be MAJOR.MINOR.PATCH")
        if not isinstance(self.rc, int) or self.rc < 1:
            raise VersionError("rc must be a positive integer")
        if not isinstance(self.publish, bool):
            raise VersionError("publish must be true or false")

    @property
    def is_rc(self) -> bool:
        return self.channel == "rc"

    @property
    def product(self) -> str:
        """SemVer product version used for display, tags, and comparison."""
        return f"{self.version}-rc{self.rc}" if self.is_rc else self.version

    @property
    def tag(self) -> str:
        return f"v{self.product}"

    @property
    def package(self) -> str:
        """Debian/RPM ordering form (`~` sorts before the final release)."""
        return f"{self.version}~rc{self.rc}" if self.is_rc else self.version

    @property
    def arch(self) -> str:
        """pacman's pre-release form."""
        return f"{self.version}rc{self.rc}" if self.is_rc else self.version

    @property
    def extension(self) -> str:
        """Chromium/Firefox version: 1-4 numeric components, RC in the fourth."""
        return f"{self.version}.{self.rc if self.is_rc else 0}"

    @property
    def rpm_release(self) -> str:
        """RPM Release field: RC sorts before the final release."""
        return f"0.1.rc{self.rc}" if self.is_rc else "1"

    @property
    def windows_msi(self) -> str:
        """Pack the patch and release slot into MSI's 16-bit third field."""
        major, minor, patch = (int(part) for part in self.version.split("."))
        if max(major, minor, patch) > 255:
            raise VersionError("Windows MSI major, minor and patch must be 0 through 255")
        if self.is_rc and self.rc > 254:
            raise VersionError("Windows MSI release candidates must be 1 through 254")
        slot = self.rc if self.is_rc else 255
        return f"{major}.{minor}.{patch * 256 + slot}"

    @property
    def min_supported(self) -> str:
        """Oldest product version the update feed supports (last two lines)."""
        return minimum_supported(self.version)

    def fields(self) -> dict[str, str]:
        return {
            "channel": self.channel,
            "version": self.version,
            "base": self.version,
            "rc": str(self.rc),
            "publish": str(self.publish).lower(),
            "is_rc": str(self.is_rc).lower(),
            "product": self.product,
            "tag_version": self.product,
            "tag": self.tag,
            "package": self.package,
            "arch": self.arch,
            "extension": self.extension,
            "rpm_release": self.rpm_release,
            "min_supported": self.min_supported,
            "build_commit": build_commit(),
            "build_date": build_date(),
        }


def _split_value(raw: str) -> str:
    value = raw.split("#", 1)[0].strip()
    if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
        value = value[1:-1]
    return value


def parse_release(text: str, name: str = ".release.toml") -> Release:
    values: dict[str, str] = {}
    for lineno, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        match = _FIELD_LINE_RE.match(line)
        if not match:
            raise VersionError(f"{name}:{lineno}: unexpected line {line!r}")
        key = match.group("key")
        if key in values:
            raise VersionError(f"{name}:{lineno}: duplicate {key}")
        values[key] = _split_value(match.group("value"))
    missing = [key for key in RELEASE_KEYS if key not in values]
    if missing:
        raise VersionError(f"{name}: missing {', '.join(missing)}")

    try:
        rc = int(values["rc"])
    except ValueError as error:
        raise VersionError(f"{name}: rc must be an integer") from error
    publish = values["publish"].lower()
    if publish not in ("true", "false"):
        raise VersionError(f"{name}: publish must be true or false")
    return Release(
        channel=values["channel"],
        version=values["version"],
        rc=rc,
        publish=publish == "true",
    )


def load_release(path: Path = RELEASE_FILE) -> Release:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise VersionError(f"cannot read {path}: {error}") from error
    return parse_release(text, str(path))


def update_release_text(text: str, release: Release, name: str = ".release.toml") -> str:
    """Rewrite the four known fields, leaving comments and layout intact."""
    updates = {
        "channel": f'"{release.channel}"',
        "version": f'"{release.version}"',
        "rc": str(release.rc),
        "publish": str(release.publish).lower(),
    }
    seen: set[str] = set()
    lines: list[str] = []
    for lineno, line in enumerate(text.splitlines(), 1):
        match = _FIELD_LINE_RE.match(line)
        if match and not line.lstrip().startswith("#"):
            key = match.group("key")
            if key in seen:
                raise VersionError(f"{name}:{lineno}: duplicate {key}")
            seen.add(key)
            lines.append(f"{match.group('indent')}{key}{match.group('sep')}{updates[key]}")
        else:
            lines.append(line)
    missing = [key for key in RELEASE_KEYS if key not in seen]
    if missing:
        raise VersionError(f"{name}: missing {', '.join(missing)}")
    return "\n".join(lines) + "\n"


def _git(*args: str) -> str:
    try:
        result = subprocess.run(
            ["git", "-C", str(ROOT), *args],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return ""
    return result.stdout.strip()


def build_commit() -> str:
    override = os.environ.get("CDM_BUILD_COMMIT")
    if override is not None:
        return override.strip()
    return _git("rev-parse", "--short=7", "HEAD")


def build_date() -> str:
    override = os.environ.get("CDM_BUILD_DATE")
    if override is not None:
        return override.strip()
    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    if epoch:
        try:
            stamp = datetime.fromtimestamp(int(epoch), tz=timezone.utc)
            return stamp.strftime("%Y-%m-%d")
        except (ValueError, OSError):
            pass
    return datetime.now(timezone.utc).strftime("%Y-%m-%d")


def show(release: Release) -> str:
    return "".join(f"{key}={value}\n" for key, value in release.fields().items())


def emit_c(release: Release) -> str:
    return f"""/* Generated by scripts/version.py; do not edit. */
#ifndef CDM_VERSION_H
#define CDM_VERSION_H

#define CDM_VERSION         "{release.product}"
#define CDM_VERSION_BASE    "{release.version}"
#define CDM_CHANNEL         "{release.channel}"
#define CDM_RC              {release.rc}
#define CDM_PACKAGE_VERSION "{release.package}"
#define CDM_ARCH_VERSION    "{release.arch}"
#define CDM_EXTENSION_VERSION "{release.extension}"
#define CDM_MIN_SUPPORTED   "{release.min_supported}"
#define CDM_BUILD_COMMIT    "{build_commit()}"
#define CDM_BUILD_DATE      "{build_date()}"

#endif /* CDM_VERSION_H */
"""


def emit_rust(release: Release) -> str:
    return f"""// Generated by scripts/version.py; do not edit.
pub const CDM_VERSION: &str = "{release.product}";
pub const CDM_VERSION_BASE: &str = "{release.version}";
pub const CDM_CHANNEL: &str = "{release.channel}";
pub const CDM_RC: u64 = {release.rc};
pub const CDM_PACKAGE_VERSION: &str = "{release.package}";
pub const CDM_ARCH_VERSION: &str = "{release.arch}";
pub const CDM_EXTENSION_VERSION: &str = "{release.extension}";
pub const CDM_MIN_SUPPORTED: &str = "{release.min_supported}";
pub const CDM_BUILD_COMMIT: &str = "{build_commit()}";
pub const CDM_BUILD_DATE: &str = "{build_date()}";
"""


def emit_json(release: Release) -> str:
    payload = {
        "schema": 1,
        "channel": release.channel,
        "version": release.product,
        "base_version": release.version,
        "rc": release.rc,
        "package_version": release.package,
        "arch_version": release.arch,
        "extension_version": release.extension,
        "min_supported": release.min_supported,
        "tag": release.tag,
        "publish": release.publish,
        "build_commit": build_commit(),
        "build_date": build_date(),
    }
    return json.dumps(payload, indent=2) + "\n"


def _read(root: Path, name: str, errors: list[str]) -> str | None:
    path = root / name
    try:
        return path.read_text(encoding="utf-8")
    except OSError as error:
        errors.append(f"{name}: cannot read: {error}")
        return None


def _expect(
    name: str,
    needle: str,
    text: str | None,
    errors: list[str],
    label: str | None = None,
) -> None:
    if text is not None and needle not in text:
        errors.append(f"{name}: missing {label or repr(needle)}")


def _expect_regex(
    name: str, pattern: str, text: str | None, errors: list[str], label: str
) -> None:
    if text is not None and not re.search(pattern, text, re.MULTILINE):
        errors.append(f"{name}: missing {label}")


def _package_version(text: str) -> str | None:
    section = text.split("[package]", 1)
    if len(section) != 2:
        return None
    match = re.search(r'^version\s*=\s*"([^"]+)"', section[1], re.MULTILINE)
    return match.group(1) if match else None


def update_security_policy(text: str, release: Release) -> str:
    """Render the supported-versions table from the update feed boundary."""
    major, minor, _ = map(int, release.version.split("."))
    _, oldest_minor, _ = map(int, release.min_supported.split("."))
    rows = [
        "| Version line | Security fixes | Feature fixes |",
        "| --- | --- | --- |",
        f"| `{major}.{minor}.x` (current) | Yes | Yes |",
    ]
    if oldest_minor < minor:
        rows.append(f"| `{major}.{oldest_minor}.x` (previous) | Yes | No |")
    older = (f"`{major}.{oldest_minor - 1}.x` and older" if oldest_minor
             else "All earlier versions")
    rows.append(f"| {older} | No | No |")

    section = re.search(r"(?ms)^## Supported versions\n.*?(?=^## |\Z)", text)
    table = re.search(r"(?m)^\|[^\n]+(?:\n\|[^\n]+)*",
                      section[0] if section else "")
    if section is None or table is None:
        raise VersionError(f"{SECURITY_POLICY}: missing supported versions table")
    start = section.start() + table.start()
    end = section.start() + table.end()
    return text[:start] + "\n".join(rows) + text[end:]


def check_tree(root: Path = ROOT) -> list[str]:
    errors: list[str] = []
    try:
        release = load_release(root / ".release.toml")
        _ = release.windows_msi
    except VersionError as error:
        return [str(error)]

    for name, needles in CHECKS:
        text = _read(root, name, errors)
        for needle in needles:
            _expect(name, needle, text, errors)

    pkgbuild = _read(root, "packaging/arch/PKGBUILD", errors)
    _expect_regex(
        "packaging/arch/PKGBUILD",
        rf"^pkgver={re.escape(release.arch)}$",
        pkgbuild,
        errors,
        f"pkgver={release.arch}",
    )
    _expect_regex(
        "packaging/arch/PKGBUILD",
        r"^pkgrel=1$",
        pkgbuild,
        errors,
        "pkgrel=1",
    )
    _expect(
        "packaging/arch/PKGBUILD",
        '_upstream_version="${pkgver/rc/-rc}"',
        pkgbuild,
        errors,
        "upstream version derivation",
    )

    install_script = _read(root, "install.sh", errors)
    _expect_regex(
        "install.sh",
        rf'^CDM_VERSION_DEFAULT="{re.escape(release.product)}"$',
        install_script,
        errors,
        f"pinned version {release.product}",
    )

    aur = _read(root, "packaging/aur/cdm-bin/PKGBUILD", errors)
    _expect_regex(
        "packaging/aur/cdm-bin/PKGBUILD",
        rf"^pkgver={re.escape(release.arch)}$",
        aur,
        errors,
        f"pkgver={release.arch}",
    )
    _expect_regex(
        "packaging/aur/cdm-bin/PKGBUILD",
        r"^pkgrel=1$",
        aur,
        errors,
        "pkgrel=1",
    )
    _expect(
        "packaging/aur/cdm-bin/PKGBUILD",
        f"cdm-${{_upstream_version}}-linux-x86_64.pkg.tar.zst",
        aur,
        errors,
        "binary asset source",
    )

    aur_srcinfo = _read(root, "packaging/aur/cdm-bin/.SRCINFO", errors)
    _expect(
        "packaging/aur/cdm-bin/.SRCINFO",
        f"pkgver = {release.arch}",
        aur_srcinfo,
        errors,
        f"pkgver {release.arch}",
    )
    _expect(
        "packaging/aur/cdm-bin/.SRCINFO",
        f"v{release.product}",
        aur_srcinfo,
        errors,
        f"tag v{release.product}",
    )

    spec = _read(root, "packaging/fedora/cdm.spec", errors)
    _expect_regex(
        "packaging/fedora/cdm.spec",
        rf"^Version:\s+{re.escape(release.version)}$",
        spec,
        errors,
        f"Version {release.version}",
    )
    _expect_regex(
        "packaging/fedora/cdm.spec",
        rf"^Release:\s+{re.escape(release.rpm_release)}%\{{\?dist\}}$",
        spec,
        errors,
        f"Release {release.rpm_release}",
    )
    _expect(
        "packaging/fedora/cdm.spec",
        f"v{release.product}.tar.gz",
        spec,
        errors,
        f"tag v{release.product}",
    )

    flatpak = _read(root, "packaging/flatpak/io.github.opu_hossain.cdm.yml", errors)
    _expect(
        "packaging/flatpak/io.github.opu_hossain.cdm.yml",
        f"tag: v{release.product}",
        flatpak,
        errors,
        f"tag v{release.product}",
    )

    cargo = _read(root, "cdm-gui/Cargo.toml", errors)
    if cargo is not None:
        actual = _package_version(cargo)
        if actual != release.product:
            errors.append(
                f"cdm-gui/Cargo.toml: version is {actual!r}, expected {release.product!r}"
            )

    lock = _read(root, "cdm-gui/Cargo.lock", errors)
    if lock is not None:
        match = re.search(
            r'^name = "cdm-gui"\nversion = "([^"]+)"',
            lock,
            re.MULTILINE,
        )
        actual = match.group(1) if match else None
        if actual != release.product:
            errors.append(
                f"cdm-gui/Cargo.lock: cdm-gui version is {actual!r}, "
                f"expected {release.product!r}"
            )

    for browser in ("chromium", "firefox"):
        name = f"browser/{browser}/manifest.json"
        text = _read(root, name, errors)
        if text is None:
            continue
        try:
            manifest = json.loads(text)
        except json.JSONDecodeError as error:
            errors.append(f"{name}: invalid JSON: {error}")
            continue
        actual = manifest.get("version")
        if actual != release.extension:
            errors.append(
                f"{name}: version is {actual!r}, expected {release.extension!r}"
            )

    for name in DOC_FILES:
        text = _read(root, name, errors)
        _expect(name, release.product, text, errors, f"product {release.product}")
    changelog_text = _read(root, changelog.CHANGELOG, errors)
    if changelog_text is not None:
        errors.extend(changelog.check_text(changelog_text, release.product))
    security = _read(root, SECURITY_POLICY, errors)
    if security is not None:
        try:
            if security != update_security_policy(security, release):
                errors.append(
                    f"{SECURITY_POLICY}: supported versions table is out of sync "
                    f"for {release.product}"
                )
        except VersionError as error:
            errors.append(str(error))
    checklist = _read(root, "docs/RELEASE_CHECKLIST.md", errors)
    _expect(
        "docs/RELEASE_CHECKLIST.md",
        release.package,
        checklist,
        errors,
        f"package {release.package}",
    )
    _expect(
        "docs/RELEASE_CHECKLIST.md",
        release.tag,
        checklist,
        errors,
        f"tag {release.tag}",
    )
    return errors


def _write(path: str, text: str) -> None:
    if path == "-":
        sys.stdout.write(text)
        return
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(text, encoding="utf-8")


def _load_for_args(args: argparse.Namespace) -> Release:
    release = load_release(Path(args.release_file))
    if getattr(args, "channel", None):
        release = Release(
            channel=args.channel,
            version=release.version,
            rc=release.rc,
            publish=release.publish,
        )
    return release


def _add_channel_override(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--channel",
        choices=("rc", "stable"),
        help="resolve as this channel instead of the .release.toml channel",
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--release-file",
        default=str(RELEASE_FILE),
        help="release metadata path (defaults to the repository .release.toml)",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    show_parser = sub.add_parser("show", help="print resolved key=value fields")
    _add_channel_override(show_parser)

    get_parser = sub.add_parser("get", help="print one resolved field")
    get_parser.add_argument("key")
    _add_channel_override(get_parser)

    sub.add_parser("check", help="verify checked-in version references")
    sub.add_parser("windows-msi", help="print the numeric MSI and Burn version")

    for name in ("emit-c", "emit-rust", "emit-json"):
        emit_parser = sub.add_parser(name, help=f"write the {name[5:]} encoding")
        emit_parser.add_argument("path", help="output path, or - for stdout")

    args = parser.parse_args(argv)
    try:
        release = _load_for_args(args)
        if args.command == "show":
            sys.stdout.write(show(release))
        elif args.command == "get":
            fields = release.fields()
            if args.key not in fields:
                raise VersionError(
                    f"unknown field {args.key!r}; choose from {', '.join(fields)}"
                )
            print(fields[args.key])
        elif args.command == "check":
            errors = check_tree(Path(args.release_file).resolve().parent)
            if errors:
                for error in errors:
                    print(f"version check: {error}", file=sys.stderr)
                return 1
            print(f"version check: {release.tag} is consistent")
        elif args.command == "emit-c":
            _write(args.path, emit_c(release))
        elif args.command == "emit-rust":
            _write(args.path, emit_rust(release))
        elif args.command == "emit-json":
            _write(args.path, emit_json(release))
        elif args.command == "windows-msi":
            print(release.windows_msi)
    except (OSError, VersionError) as error:
        print(f"version: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
