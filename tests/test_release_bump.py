"""Release bumps must keep shipped version references together."""

import hashlib
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile


SOURCE = pathlib.Path(__file__).resolve().parents[1]
FILES = (
    ".release.toml",
    "CMakeLists.txt",
    "CHANGELOG.md",
    "scripts/version.py",
    "scripts/changelog.py",
    "scripts/cdm-release",
    "scripts/generate_release_artifacts.sh",
    "scripts/gen-update-manifest.py",
    "scripts/sync-release-version.py",
    "packaging/arch/PKGBUILD",
    "packaging/aur/cdm-bin/PKGBUILD",
    "packaging/aur/cdm-bin/.SRCINFO",
    "packaging/fedora/cdm.spec",
    "packaging/flatpak/io.github.opu_hossain.cdm.yml",
    "packaging/update-manifest.schema.json",
    "packaging/windows/prepare-msi.py",
    "packaging/windows/browser-setup.html",
    "install.sh",
    "browser/chromium/README.md",
    "browser/chromium/manifest.json",
    "browser/chromium/service_worker.js",
    "browser/firefox/README.md",
    "browser/firefox/manifest.json",
    "cdm-gui/Cargo.toml",
    "cdm-gui/Cargo.lock",
    "cdm-gui/build.rs",
    "README.md",
    "CONTRIBUTING.md",
    "SECURITY.md",
    "docs/RELEASE_CHECKLIST.md",
    ".github/workflows/release.yml",
)


def fixture(root):
    for name in FILES:
        source = SOURCE / name
        if not source.exists():
            continue
        target = root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)


def version(root, key):
    result = subprocess.run(
        [sys.executable, "-B", "scripts/version.py", "get", key],
        cwd=root, text=True, capture_output=True, check=True,
    )
    return result.stdout.strip()


def check(root):
    return subprocess.run(
        [sys.executable, "-B", "scripts/version.py", "check"],
        cwd=root, text=True, capture_output=True, check=False,
    )


def bump(root, *args, success=True):
    result = subprocess.run(
        ["bash", "scripts/cdm-release", "bump", *args],
        cwd=root, text=True, capture_output=True, check=False,
    )
    assert (result.returncode == 0) == success, result.stdout + result.stderr
    return result


def changelog_section(text, version):
    match = re.search(
        r"(?ms)^## \[" + re.escape(version) + r"\][^\n]*\n(.*?)(?=^## \[|^\[Unreleased\]:|\Z)",
        text,
    )
    assert match, f"CHANGELOG.md: missing section [{version}]"
    return match.group(1).strip()


def check_versions(root, product, package, arch, extension):
    read = lambda name: (root / name).read_text(encoding="utf-8")
    assert f"pkgver={arch}" in read("packaging/arch/PKGBUILD")
    assert "pkgrel=1" in read("packaging/arch/PKGBUILD")
    assert "_upstream_version=\"${pkgver/rc/-rc}\"" in read("packaging/arch/PKGBUILD")
    assert f"pkgver={arch}" in read("packaging/aur/cdm-bin/PKGBUILD")
    assert f"pkgver = {arch}" in read("packaging/aur/cdm-bin/.SRCINFO")
    assert f"v{product}" in read("packaging/aur/cdm-bin/.SRCINFO")
    assert f"CDM_VERSION_DEFAULT=\"{product}\"" in read("install.sh")
    assert f"tag: v{product}" in read(
        "packaging/flatpak/io.github.opu_hossain.cdm.yml"
    )
    spec = read("packaging/fedora/cdm.spec")
    assert f"Version:        {product.split('-rc')[0]}" in spec
    assert f"v{product}.tar.gz" in spec
    assert f'version = "{product}"' in read("cdm-gui/Cargo.toml")
    lock = read("cdm-gui/Cargo.lock")
    assert f'name = "cdm-gui"\nversion = "{product}"' in lock
    for browser in ("chromium", "firefox"):
        manifest = json.loads(read(f"browser/{browser}/manifest.json"))
        assert manifest["version"] == extension
    for name in ("README.md", "CONTRIBUTING.md", "docs/RELEASE_CHECKLIST.md"):
        assert product in read(name), name
    changelog = read("CHANGELOG.md")
    assert changelog_section(changelog, product)
    assert package in read("docs/RELEASE_CHECKLIST.md")
    assert f"v{product}" in read("docs/RELEASE_CHECKLIST.md")
    assert_security_versions(read("SECURITY.md"), product)
    assert version(root, "tag") == f"v{product}"
    base, _, rc = product.partition("-rc")
    major, minor, patch = map(int, base.split("."))
    msi_version = subprocess.check_output(
        [sys.executable, "-B", "scripts/version.py", "windows-msi"],
        cwd=root, text=True,
    ).strip()
    assert msi_version == f"{major}.{minor}.{patch * 256 + (int(rc) if rc else 255)}"

    result = check(root)
    assert result.returncode == 0, result.stderr
    return msi_version


def check_windows_package(root, product, msi_version):
    stage = root / "windows-stage"
    (stage / "browser").mkdir(parents=True, exist_ok=True)
    (stage / "licenses").mkdir(exist_ok=True)
    for file in ("cdm.exe", "cdm-gui.exe", "cdm_native_host.exe", "licenses/cdm.txt"):
        (stage / file).touch()
    bundles = root / "browser-build"
    for browser in ("chromium", "firefox"):
        subprocess.run(
            [sys.executable, "-B", SOURCE / "cmake/BundleBrowserExtension.py",
             SOURCE / "browser/shared", root / "browser" / browser, bundles],
            check=True,
        )
        shutil.copy2(bundles / f"cdm-{browser}.zip", stage / "browser")

    internal = root / "windows-output"
    output = subprocess.check_output(
        [sys.executable, "-B", "packaging/windows/prepare-msi.py", stage, internal],
        cwd=root, text=True,
    )
    metadata = json.loads(output)
    assert metadata == {
        "directory": str(internal.resolve() / f"cdm-{product}-windows-x86_64"),
        "product": product,
        "msi": msi_version,
        "estimatedSizeKiB": metadata["estimatedSizeKiB"],
    }
    assert isinstance(metadata["estimatedSizeKiB"], int) and metadata["estimatedSizeKiB"] > 0
    browser_payload = pathlib.Path(metadata["directory"]) / "browser-payload/browser"
    extension_version = version(root, "extension")
    for browser in ("chromium", "firefox"):
        manifest = browser_payload / browser / "manifest.json"
        assert json.loads(manifest.read_bytes())["version"] == extension_version


def starting_release(root):
    return {
        key: version(root, key)
        for key in ("base", "product", "package", "arch", "extension")
    }


def next_version(base, kind):
    major, minor, patch = map(int, base.split("."))
    if kind == "major":
        return f"{major + 1}.0.0"
    if kind == "minor":
        return f"{major}.{minor + 1}.0"
    if kind == "patch":
        return f"{major}.{minor}.{patch + 1}"
    raise ValueError(kind)


def next_free_rc(root, base):
    """Return the first RC number that has no changelog section for `base`.

    A bump to an RC that already has a section is a deliberate no-op, so the
    snapshot assertions must target a version the fixture does not ship yet.
    Reading the highest existing RC keeps this working after every bump.
    """
    text = (root / "CHANGELOG.md").read_text(encoding="utf-8")
    used = [
        int(match)
        for match in re.findall(
            rf"^## \[{re.escape(base)}-rc(\d+)\]", text, re.MULTILINE
        )
    ]
    return (max(used) if used else 1) + 1


def assert_security_versions(security, product):
    major, minor, _ = map(int, product.split("-", 1)[0].split("."))
    rows = re.findall(r"^\| .* \| (?:Yes|No) \| (?:Yes|No) \|$", security, re.M)
    assert rows[0] == f"| `{major}.{minor}.x` (current) | Yes | Yes |"
    if minor:
        assert rows[1] == f"| `{major}.{minor - 1}.x` (previous) | Yes | No |"
    older = f"`{major}.{minor - 2}.x` and older" if minor > 1 else "All earlier versions"
    assert rows[1 + bool(minor):] == [f"| {older} | No | No |"]


def expect_failure(root, name, old, new):
    path = root / name
    original = path.read_text(encoding="utf-8")
    assert old in original, f"{name}: fixture does not contain {old!r}"
    path.write_text(original.replace(old, new), encoding="utf-8")
    try:
        result = check(root)
        assert result.returncode != 0, f"{name}: a {old!r} mismatch passed"
        if name == "SECURITY.md":
            assert "SECURITY.md: supported versions table" in result.stderr
    finally:
        path.write_text(original, encoding="utf-8")


def check_mismatches(root, current):
    assert check(root).returncode == 0
    expect_failure(root, ".release.toml",
                   f'version = "{current["base"]}"', 'version = "9.9.9"')
    expect_failure(root, "packaging/arch/PKGBUILD",
                   f"pkgver={current['arch']}", "pkgver=9.9.9")
    expect_failure(root, "packaging/aur/cdm-bin/PKGBUILD",
                   f"pkgver={current['arch']}", "pkgver=9.9.9")
    expect_failure(root, "packaging/aur/cdm-bin/.SRCINFO",
                   f"pkgver = {current['arch']}", "pkgver = 9.9.9")
    expect_failure(root, "install.sh",
                   f'CDM_VERSION_DEFAULT="{current["product"]}"',
                   'CDM_VERSION_DEFAULT="9.9.9-rc1"')
    expect_failure(root, "packaging/fedora/cdm.spec",
                   f"v{current['product']}.tar.gz", "v9.9.9-rc1.tar.gz")
    expect_failure(root, "packaging/flatpak/io.github.opu_hossain.cdm.yml",
                   f"tag: v{current['product']}", "tag: v9.9.9-rc1")
    expect_failure(root, "cdm-gui/Cargo.toml",
                   f'version = "{current["product"]}"', 'version = "9.9.9"')
    expect_failure(root, "cdm-gui/Cargo.lock",
                   f'name = "cdm-gui"\nversion = "{current["product"]}"',
                   'name = "cdm-gui"\nversion = "9.9.9"')
    for browser in ("chromium", "firefox"):
        expect_failure(root, f"browser/{browser}/manifest.json",
                       f'"version": "{current["extension"]}"',
                       '"version": "9.9.9.9"')
    for name in ("README.md", "CONTRIBUTING.md", "docs/RELEASE_CHECKLIST.md"):
        expect_failure(root, name, current["product"], "9.9.9-rc1")
    major, minor, _ = current["base"].split(".")
    expect_failure(root, "SECURITY.md",
                   f"`{major}.{minor}.x` (current)", "`9.9.x` (current)")
    expect_failure(root, "SECURITY.md",
                   "(current) | Yes | Yes |", "(current) | No | No |")
    expect_failure(root, "CHANGELOG.md",
                   f"## [{current['product']}]", "## [9.9.9-rc1]")
    expect_failure(root, "CMakeLists.txt", "emit-c", "emit-nope")


def run_manifest(root, *args):
    return subprocess.run(
        [sys.executable, "-B", "scripts/gen-update-manifest.py", *args],
        cwd=root, text=True, capture_output=True, check=False,
    )


def check_manifests(root, current):
    version = current["product"]
    assets = root / "dist"
    assets.mkdir()
    deb = assets / f"cdm-{version}-linux-amd64.deb"
    rpm = assets / f"cdm-{version}-linux-x86_64.rpm"
    pacman = assets / f"cdm-{version}-linux-x86_64.pkg.tar.zst"
    tarball = assets / f"cdm-{version}-linux-x86_64.tar.gz"
    appimage = assets / f"cdm-{version}-linux-x86_64.AppImage"
    setup = assets / f"cdm-{version}-windows-x86_64-setup.exe"
    for path in (deb, rpm, pacman, tarball, appimage, setup):
        path.write_bytes(b"fake " + path.suffix.encode() + b" payload")
    (assets / "install.sh").write_text("#!/bin/sh\n", encoding="utf-8")
    (assets / "SHA256SUMS.txt").write_text("ignored\n", encoding="utf-8")
    tag = f"v{version}"
    out = root / "manifests"

    result = run_manifest(
        root,
        "--assets", "dist",
        "--out-dir", "manifests",
        "--channel", "rc",
        "--version", version,
        "--tag", tag,
        "--notes-url", f"https://example.invalid/cdm/releases/tag/{tag}",
        "--min-supported", version,
        "--rollout", "100",
        "--released-at", "2026-12-03T12:00:00Z",
    )
    assert result.returncode == 0, result.stdout + result.stderr

    combined_path = out / "update-rc.json"
    combined = json.loads(combined_path.read_text(encoding="utf-8"))
    assert combined["schema"] == 1
    assert combined["channel"] == "rc"
    assert combined["version"] == version
    assert combined["tag"] == tag
    assert combined["min_supported"] == version
    assert combined["rollout"] == 100
    assert len(combined["assets"]) == 6
    by_format = {asset["format"]: asset for asset in combined["assets"]}
    assert set(by_format) == {"deb", "rpm", "pacman", "tarball", "appimage", "setup"}
    assert by_format["setup"]["os"] == "windows"
    assert all(asset["os"] == "linux" for kind, asset in by_format.items() if kind != "setup")
    assert all(asset["arch"] == "x86_64" for asset in combined["assets"])
    for asset, name in (
        (by_format["deb"], deb.name),
        (by_format["rpm"], rpm.name),
        (by_format["pacman"], pacman.name),
        (by_format["tarball"], tarball.name),
        (by_format["appimage"], appimage.name),
        (by_format["setup"], setup.name),
    ):
        payload = (assets / name).read_bytes()
        assert asset["size"] == len(payload)
        assert asset["sha256"] == hashlib.sha256(payload).hexdigest()
        assert asset["url"].endswith(name)
    assert (out / "update-rc-linux-x86_64.json").is_file()
    assert (out / "update-rc-windows-x86_64.json").is_file()

    result = run_manifest(root, "--check", str(combined_path))
    assert result.returncode == 0, result.stderr

    broken = json.loads(combined_path.read_text(encoding="utf-8"))
    broken["channel"] = "beta"
    broken_path = out / "broken.json"
    broken_path.write_text(json.dumps(broken), encoding="utf-8")
    result = run_manifest(root, "--check", str(broken_path))
    assert result.returncode != 0
    assert "channel" in result.stderr


def test_release_bump():
    with tempfile.TemporaryDirectory(prefix="cdm-release-bump-") as temp:
        root = pathlib.Path(temp)
        fixture(root)
        current = starting_release(root)
        base = current["base"]
        patch_base = next_version(base, "patch")
        minor_base = next_version(base, "minor")
        major_base = next_version(base, "major")

        check_mismatches(root, current)
        check_manifests(root, current)

        changelog_path = root / "CHANGELOG.md"
        pending_entry = "### Added\n\n- Snapshot this unreleased entry."
        changelog_path.write_text(
            changelog_path.read_text(encoding="utf-8").replace(
                "## [Unreleased]\n\n",
                f"## [Unreleased]\n\n{pending_entry}\n\n",
                1,
            ),
            encoding="utf-8",
        )
        before_changelog = changelog_path.read_text(encoding="utf-8")
        before_release = changelog_section(before_changelog, current["product"])
        security_path = root / "SECURITY.md"
        before_security = security_path.read_bytes()

        first_rc = next_free_rc(root, base)
        second_rc = first_rc + 1
        bump(root, "rc", str(first_rc))
        first_msi_version = check_versions(
            root, f"{base}-rc{first_rc}", f"{base}~rc{first_rc}",
            f"{base}rc{first_rc}", f"{base}.{first_rc}",
        )
        check_windows_package(root, f"{base}-rc{first_rc}", first_msi_version)
        after_changelog = changelog_path.read_text(encoding="utf-8")
        assert changelog_section(after_changelog, current["product"]) == before_release
        assert after_changelog.count(f"## [{base}-rc{first_rc}]") == 1
        assert "Snapshot this unreleased entry." in changelog_section(
            after_changelog, f"{base}-rc{first_rc}"
        )
        assert "Snapshot this unreleased entry." not in changelog_section(
            after_changelog, "Unreleased"
        )
        assert security_path.read_bytes() == before_security
        assert "- [x]" not in (root / "docs/RELEASE_CHECKLIST.md").read_text()
        bump(root, "rc")
        check_versions(root, f"{base}-rc{second_rc}", f"{base}~rc{second_rc}",
                       f"{base}rc{second_rc}", f"{base}.{second_rc}")
        bump(root, "stable")
        stable_msi_version = check_versions(root, base, base, base, f"{base}.0")
        check_windows_package(root, base, stable_msi_version)
        bump(root, "rcreset")
        check_versions(root, f"{base}-rc1", f"{base}~rc1", f"{base}rc1",
                       f"{base}.1")
        bump(root, "stable")
        bump(root, "patch")
        check_versions(root, f"{patch_base}-rc1", f"{patch_base}~rc1",
                       f"{patch_base}rc1", f"{patch_base}.1")
        bump(root, "minor")
        check_versions(root, f"{minor_base}-rc1", f"{minor_base}~rc1",
                       f"{minor_base}rc1", f"{minor_base}.1")
        bump(root, "major")
        check_versions(root, f"{major_base}-rc1", f"{major_base}~rc1",
                       f"{major_base}rc1", f"{major_base}.1")
        bump(root, "rc", "3")
        bump(root, "rcreset")
        check_versions(root, f"{major_base}-rc1", f"{major_base}~rc1",
                       f"{major_base}rc1", f"{major_base}.1")
        before = (root / ".release.toml").read_bytes()
        bump(root, "rc", "0", success=False)
        assert (root / ".release.toml").read_bytes() == before
        result = bump(root, "rc", "255", success=False)
        assert "Windows MSI release candidates must be 1 through 254" in result.stderr
        assert (root / ".release.toml").read_bytes() == before
        (root / "CHANGELOG.md").unlink()
        bump(root, "patch", success=False)
        assert (root / ".release.toml").read_bytes() == before
        assert_security_versions(security_path.read_text(encoding="utf-8"),
                                 f"{major_base}-rc1")


if __name__ == "__main__":
    try:
        test_release_bump()
    except AssertionError as error:
        print(error, file=sys.stderr)
        raise
