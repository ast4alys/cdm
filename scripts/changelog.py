#!/usr/bin/env python3
"""Keep a Changelog helpers for cdm releases.

Version bumps snapshot the `[Unreleased]` section in `CHANGELOG.md`.
GitHub release bodies are generated separately by release-commits.py.

    changelog.py notes VERSION       print the body of one release section
    changelog.py check [VERSION]     verify the file and the current section
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHANGELOG = "CHANGELOG.md"
REPO_URL = "https://github.com/ast4alys/cdm"
PLACEHOLDER = "_No changes recorded._"

_SECTION_RE = re.compile(
    r"(?m)^## \[(?P<version>[^\]]+)\](?: - (?P<date>[0-9]{4}-[0-9]{2}-[0-9]{2}))?[ \t]*$"
)
_LINK_RE = re.compile(r"(?m)^\[[^\]]+\]:[ \t]*\S+")
_UNRELEASED_LINK_RE = re.compile(r"(?m)^\[Unreleased\]:.*$")


class ChangelogError(ValueError):
    """A malformed changelog or a missing release section."""


def _sections(text: str) -> list[dict[str, object]]:
    matches = list(_SECTION_RE.finditer(text))
    link = _LINK_RE.search(text)
    link_start = link.start() if link else len(text)
    sections: list[dict[str, object]] = []
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else link_start
        sections.append(
            {
                "version": match.group("version"),
                "date": match.group("date"),
                "heading_start": match.start(),
                "body_start": match.end(),
                "body_end": end,
                "body": text[match.end() : end],
            }
        )
    return sections


def find_section(text: str, version: str) -> dict[str, object] | None:
    for section in _sections(text):
        if section["version"] == version:
            return section
    return None


def release_body(text: str, version: str) -> str:
    """Return the Markdown body of one release section."""
    section = find_section(text, version)
    if section is None:
        raise ChangelogError(f"missing release section [{version}]")
    return str(section["body"]).strip()


def ensure_release_section(text: str, version: str, date: str) -> str:
    """Add a release section for `version`, snapshotting `[Unreleased]`.

    Existing release sections are never rewritten.  If the version already has
    a section the text is returned unchanged so the operation is idempotent.
    """
    sections = _sections(text)
    unreleased = next(
        (section for section in sections if section["version"] == "Unreleased"), None
    )
    if unreleased is None:
        raise ChangelogError("missing [Unreleased] section")
    if any(section["version"] == version for section in sections):
        return text

    body = str(unreleased["body"]).strip() or PLACEHOLDER
    new_section = f"## [{version}] - {date}\n\n{body}\n\n"

    prefix = text[: int(unreleased["heading_start"])]
    heading = text[
        int(unreleased["heading_start"]) : int(unreleased["body_start"])
    ].rstrip()
    suffix = text[int(unreleased["body_end"]) :]
    updated = f"{prefix}{heading}\n\n{new_section}{suffix}"

    tag = f"v{version}"
    unreleased_link = f"[Unreleased]: {REPO_URL}/compare/{tag}...HEAD"
    release_link = f"[{version}]: {REPO_URL}/releases/tag/{tag}"
    match = _UNRELEASED_LINK_RE.search(updated)
    if match is not None:
        updated = f"{updated[: match.start()]}{unreleased_link}{updated[match.end() :]}"
        insert_at = match.start() + len(unreleased_link)
        if not updated[insert_at :].startswith("\n"):
            insert_at = updated.find("\n", insert_at)
            if insert_at == -1:
                insert_at = len(updated)
            else:
                insert_at += 1
        else:
            insert_at += 1
        updated = f"{updated[:insert_at]}{release_link}\n{updated[insert_at:]}"
    else:
        updated = (
            f"{updated.rstrip()}\n\n{unreleased_link}\n{release_link}\n"
        )
    return updated


def check_text(text: str, product: str) -> list[str]:
    errors: list[str] = []
    if not text.startswith("# Changelog"):
        errors.append(f"{CHANGELOG}: must start with '# Changelog'")
    if "Keep a Changelog" not in text:
        errors.append(f"{CHANGELOG}: must reference Keep a Changelog")

    sections = _sections(text)
    versions = [str(section["version"]) for section in sections]
    if "Unreleased" not in versions:
        errors.append(f"{CHANGELOG}: missing [Unreleased] section")

    matches = [section for section in sections if section["version"] == product]
    if not matches:
        errors.append(f"{CHANGELOG}: missing release section [{product}]")
    elif len(matches) > 1:
        errors.append(f"{CHANGELOG}: duplicate release section [{product}]")
    elif not matches[0]["date"]:
        errors.append(f"{CHANGELOG}: release section [{product}] needs a date")
    return errors


def check_tree(root: Path = ROOT, product: str | None = None) -> list[str]:
    path = root / CHANGELOG
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        return [f"{CHANGELOG}: cannot read: {error}"]
    if product is None:
        # Import lazily so version.py can import this module without a cycle.
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import version as version_service  # noqa: PLC0415

        product = version_service.load_release(root / ".release.toml").product
    return check_text(text, product)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--file", default=str(ROOT / CHANGELOG), help="changelog path")
    sub = parser.add_subparsers(dest="command", required=True)

    notes_parser = sub.add_parser("notes", help="print one release section body")
    notes_parser.add_argument("version", help="product version without a leading v")

    check_parser = sub.add_parser("check", help="verify the changelog")
    check_parser.add_argument("version", nargs="?", help="product version to verify")

    args = parser.parse_args(argv)
    path = Path(args.file)
    try:
        text = path.read_text(encoding="utf-8")
        if args.command == "notes":
            body = release_body(text, args.version)
            if body:
                sys.stdout.write(body + "\n")
        else:
            product = args.version
            if product is None:
                sys.path.insert(0, str(Path(__file__).resolve().parent))
                import version as version_service  # noqa: PLC0415

                product = version_service.load_release(
                    Path(args.file).resolve().parent / ".release.toml"
                ).product
            errors = check_text(text, product)
            if errors:
                for error in errors:
                    print(f"changelog check: {error}", file=sys.stderr)
                return 1
            print(f"changelog check: {product} is documented")
    except (OSError, ChangelogError) as error:
        print(f"changelog: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
