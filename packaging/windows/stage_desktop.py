"""Record and assemble the Windows x64 desktop preset's offline payload."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]
PROGRAMS = ("cdm.exe", "cdm-gui.exe", "cdm_native_host.exe")
BUNDLES = ("browser/cdm-chromium.zip", "browser/cdm-firefox.zip")
RUST_NOTICES = "desktop-rust-licenses.txt"
BUILD_FILES = (*PROGRAMS, *BUNDLES, RUST_NOTICES)
MANIFEST = "desktop-stage.json"
MSVC_DLL = re.compile(r"(?:vcruntime|msvcp|msvcr|concrt|vccorlib)\d.*\.dll")


def run(args, *, timeout=60, **kwargs):
    result = subprocess.run(
        args, capture_output=True, encoding="utf-8", errors="replace", timeout=timeout, **kwargs
    )
    if result.returncode:
        raise ValueError(
            f"{Path(args[0]).name} exited with {result.returncode:#x}\n"
            f"{result.stdout}{result.stderr}".rstrip()
        )
    return result.stdout.strip()


def digest(path):
    if not path.is_file():
        raise ValueError(f"required input is missing: {path}")
    with path.open("rb") as stream:
        checksum = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(chunk)
        return checksum.hexdigest()


def vcpkg_triplet(build):
    cache = build / "CMakeCache.txt"
    configured = {}
    if cache.is_file():
        configured = dict(re.findall(
            r"^(VCPKG_(?:INSTALLED_DIR|TARGET_TRIPLET)):[^=\n]+=([^\n]+)$",
            cache.read_text(encoding="utf-8"),
            re.MULTILINE,
        ))
    triplet = configured.get("VCPKG_TARGET_TRIPLET", "x64-windows")
    if not re.fullmatch(r"[a-z0-9-]+", triplet):
        raise ValueError(f"invalid vcpkg target triplet: {triplet}")
    return build / configured.get("VCPKG_INSTALLED_DIR", "vcpkg_installed") / triplet


def rust_notices(cargo):
    metadata = json.loads(run([
        cargo, "metadata", "--locked", "--format-version", "1",
        "--filter-platform", "x86_64-pc-windows-msvc",
        "--manifest-path", ROOT / "cdm-gui/Cargo.toml",
    ], timeout=300))
    graph = metadata["resolve"]
    nodes = {node["id"]: node["deps"] for node in graph["nodes"]}
    pending = [graph["root"]]
    selected = set()
    while pending:
        package_id = pending.pop()
        if package_id in selected:
            continue
        selected.add(package_id)
        for dependency in nodes[package_id]:
            if any(kind["kind"] is None for kind in dependency["dep_kinds"]):
                pending.append(dependency["pkg"])
    selected.remove(graph["root"])

    sections = []
    for package in sorted(metadata["packages"], key=lambda p: (p["name"], p["version"])):
        if package["id"] not in selected:
            continue
        source = Path(package["manifest_path"]).parent
        files = set()
        for path in source.iterdir():
            if re.match(r"^(?:licen[cs]es?|copying|copyright|notice|unlicense)(?:[._-]|$)",
                        path.name, re.IGNORECASE):
                if path.is_dir():
                    files.update(p for p in path.rglob("*") if p.is_file())
                else:
                    files.add(path)
        if package["license_file"]:
            files.add(source / package["license_file"])
        section = [f'{package["name"]} {package["version"]} ({package["license"] or "see license file"})']
        for path in sorted(files):
            section.extend([path.relative_to(source).as_posix(),
                            path.read_text(encoding="utf-8", errors="replace")])
        sections.append("\n\n".join(section))
    return "\n\n" + ("\n\n" + "=" * 72 + "\n\n").join(sections) + "\n"


def record(build, cargo):
    hashes = {name: digest(build / name) for name in (*PROGRAMS, *BUNDLES)}
    triplet = vcpkg_triplet(build)
    for path in sorted((triplet / "bin").glob("*.dll")):
        hashes[f"vcpkg_installed/{triplet.name}/bin/{path.name.lower()}"] = digest(path)
    with tempfile.TemporaryDirectory(prefix="desktop-manifest-", dir=build) as scratch:
        temporary = Path(scratch)
        notices = temporary / RUST_NOTICES
        notices.write_text(rust_notices(cargo), encoding="utf-8")
        hashes[RUST_NOTICES] = digest(notices)
        manifest = temporary / MANIFEST
        manifest.write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
        notices.replace(build / RUST_NOTICES)
        manifest.replace(build / MANIFEST)


def imports(reader, path):
    report = run([reader, "--file-headers", "--coff-imports", path])
    if not re.search(r"^\s*Machine: IMAGE_FILE_MACHINE_AMD64 \(0x8664\)\s*$", report, re.M):
        raise ValueError(f"expected an x64 PE image: {path}")
    return {name.lower() for name in re.findall(r"^  Name: (\S+\.dll)\s*$", report, re.M | re.I)}


def verify_gui_manifest(image, manifest):
    reader = shutil.which("llvm-readobj")
    mt = shutil.which("mt.exe")
    if not reader or not mt:
        raise ValueError("llvm-readobj and mt.exe are required to inspect the GUI manifest")

    report = run([reader, "--coff-resources", image])
    resources = re.findall(r"^  Type: MANIFEST \(ID 24\) \[\n(.*?)^  \]$", report, re.M | re.S)
    if (len(resources) != 1
            or re.findall(r"^    Name: (.+) \[$", resources[0], re.M) != ["(ID 1)"]
            or len(re.findall(r"^      Language:", resources[0], re.M)) != 1):
        raise ValueError(f"{image.name} must contain exactly one RT_MANIFEST resource (ID 1)")

    run([mt, "-nologo", f"-inputresource:{image};#1", f"-out:{manifest}"])
    try:
        root = ET.parse(manifest).getroot()
    except ET.ParseError as error:
        raise ValueError(f"{image.name} has an invalid manifest: {error}") from error
    ns = {
        "asm": "urn:schemas-microsoft-com:asm.v1",
        "app": "urn:schemas-microsoft-com:asm.v3",
        "win2016": "http://schemas.microsoft.com/SMI/2016/WindowsSettings",
        "win2019": "http://schemas.microsoft.com/SMI/2019/WindowsSettings",
    }
    common_controls = root.find(
        "asm:dependency/asm:dependentAssembly/asm:assemblyIdentity"
        "[@name='Microsoft.Windows.Common-Controls'][@version='6.0.0.0']", ns,
    )
    if common_controls is None:
        raise ValueError(f"{image.name} manifest requires Microsoft.Windows.Common-Controls 6.0.0.0")

    settings = "app:application/app:windowsSettings"
    dpi_awareness = root.findtext(f"{settings}/win2016:dpiAwareness", "", ns).strip()
    if dpi_awareness.split(",", 1)[0].strip() != "PerMonitorV2":
        raise ValueError(f"{image.name} manifest requires PerMonitorV2 DPI awareness")
    if root.findtext(f"{settings}/win2016:longPathAware", "", ns).strip() != "true":
        raise ValueError(f"{image.name} manifest requires longPathAware=true")
    if root.findtext(f"{settings}/win2019:activeCodePage", "", ns).strip() != "UTF-8":
        raise ValueError(f"{image.name} manifest requires activeCodePage=UTF-8")
    print(f"Verified {image.name} RT_MANIFEST (ID 1): Microsoft.Windows.Common-Controls 6.0.0.0, "
          f"{dpi_awareness}, longPathAware=true, activeCodePage=UTF-8")


def copy_runtime_closure(payload, triplet, system, hashes):
    reader = shutil.which("llvm-readobj")
    if not reader:
        raise ValueError("llvm-readobj is required to inspect Windows PE imports")
    vcpkg_bin = triplet / "bin"
    redist = os.environ.get("VCToolsRedistDir")
    crt = Path(redist) / "x64/Microsoft.VC143.CRT" if redist else None
    pending = [payload / name for name in PROGRAMS]
    resolved = set()
    while pending:
        image = pending.pop()
        for name in sorted(imports(reader, image) - resolved):
            if not re.fullmatch(r"[a-z0-9_.+-]+\.dll", name):
                raise ValueError(f"invalid DLL import {name!r} in {image.name}")
            resolved.add(name)
            vcpkg_key = f"vcpkg_installed/{triplet.name}/bin/{name}"
            if MSVC_DLL.fullmatch(name):
                candidate = crt / name if crt else None
                if not candidate or not candidate.is_file():
                    raise ValueError(f"{image.name} requires {name} from the x64 MSVC redistributable "
                                     "in VCToolsRedistDir")
            elif vcpkg_key in hashes or (vcpkg_bin / name).is_file():
                candidate = vcpkg_bin / name
                if not candidate.is_file():
                    raise ValueError(f"{image.name} requires missing runtime DLL {name} in {vcpkg_bin}")
            elif name.startswith(("api-ms-win-", "ext-ms-win-")):
                # Windows API sets are virtual names resolved by the system loader.
                try:
                    ctypes.WinDLL(name, winmode=0x800)  # LOAD_LIBRARY_SEARCH_SYSTEM32
                except OSError as error:
                    raise ValueError(f"{image.name} requires unavailable Windows API set {name}") from error
                continue
            elif (system / name).is_file():
                continue
            else:
                raise ValueError(f"{image.name} requires missing runtime DLL {name} in {vcpkg_bin}")
            staged = payload / name
            shutil.copyfile(candidate, staged)
            if candidate.parent == vcpkg_bin and digest(staged) != hashes.get(vcpkg_key):
                raise ValueError(f"build manifest mismatch: {name}; rebuild the Windows desktop target")
            pending.append(staged)


def copy_notices(triplet, destination, rust):
    notices = destination / "licenses"
    notices.mkdir()
    shutil.copyfile(ROOT / "LICENSE", notices / "cdm.txt")
    for name in ("LICENSE-Inter.txt", "LICENSE-JetBrainsMono.txt"):
        shutil.copyfile(ROOT / "assets/fonts" / name, notices / name)
    cjson = (ROOT / "src/vendor/cJSON.c").read_text(encoding="utf-8").split("*/", 1)[0][2:]
    (notices / "cJSON.txt").write_text(cjson.strip() + "\n", encoding="utf-8")
    shutil.copyfile(ROOT / "packaging/windows/tomlc17-LICENSE.txt", notices / "tomlc17.txt")
    rust.rename(notices / "rust.txt")
    (notices / "MSVC-runtime.txt").write_text(
        "Microsoft Visual C++ Runtime, copyright Microsoft Corporation.\n"
        "Redistributable files are provided with Microsoft Visual Studio.\n"
        "https://learn.microsoft.com/cpp/windows/redistributing-visual-cpp-files\n",
        encoding="utf-8",
    )
    vcpkg = notices / "vcpkg"
    vcpkg.mkdir()
    copyrights = sorted((triplet / "share").glob("*/copyright"))
    if not copyrights:
        raise ValueError(f"required vcpkg notices are missing in {triplet / 'share'}")
    for path in copyrights:
        shutil.copyfile(path, vcpkg / f"{path.parent.name}.txt")


def verify_programs(payload, system, profile):
    environment = os.environ.copy()
    environment["PATH"] = str(system)
    environment["APPDATA"] = str(profile)
    environment["LOCALAPPDATA"] = str(profile)
    for kind in ("CONFIG", "DATA", "CACHE", "STATE"):
        environment.pop(f"CDM_{kind}_HOME", None)
    # Windows otherwise displays a loader-error dialog for unresolved DLLs.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    previous = kernel.SetErrorMode(0x8001)  # SEM_NOOPENFILEERRORBOX | SEM_FAILCRITICALERRORS
    try:
        protocol_header = (ROOT / "src/platform/ipc_protocol.h").read_text(encoding="utf-8")
        match = re.search(r"^#define[ \t]+IPC_PROTOCOL_VERSION[ \t]+(\d+)\b", protocol_header, re.M)
        if not match:
            raise ValueError("IPC_PROTOCOL_VERSION is missing from src/platform/ipc_protocol.h")
        protocol = match[1]
        metadata = run([sys.executable, "-B", ROOT / "scripts/version.py", "show"])
        version = dict(line.split("=", 1) for line in metadata.splitlines())["product"]
        for name in PROGRAMS[:2]:
            options = {"cwd": payload, "env": environment, "input": ""}
            actual = run([payload / name, "--ipc-version"], **options)
            if actual != protocol:
                raise ValueError(f"{name} reports IPC protocol {actual!r}; expected {protocol}")
            actual_version = run([payload / name, "--version"], **options)
            if actual_version.split()[1:2] != [version]:
                raise ValueError(f"{name} reports {actual_version!r}; expected version {version}")
        # EOF exercises the native messaging loader and exits without an IPC request.
        run([payload / PROGRAMS[2]], cwd=payload, env=environment, input="")
    finally:
        kernel.SetErrorMode(previous)


def stage(build, destination):
    if destination.exists() and (not destination.is_dir() or any(destination.iterdir())):
        raise ValueError(f"stage directory must be empty: {destination}")
    receipt = build / MANIFEST
    if not receipt.is_file():
        raise ValueError(f"required build manifest is missing: {receipt}; build the Windows desktop target")
    hashes = json.loads(receipt.read_text(encoding="utf-8"))
    if not isinstance(hashes, dict):
        raise ValueError(f"invalid desktop build manifest: {receipt}")
    system = Path(os.environ["SystemRoot"]) / "System32"
    triplet = vcpkg_triplet(build)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="cdm-stage-", dir=destination.parent) as scratch:
        work = Path(scratch)
        payload = work / "payload"
        (payload / "browser").mkdir(parents=True)
        for name in BUILD_FILES:
            source = build / name
            if not source.is_file():
                raise ValueError(f"required input is missing: {source}")
            target = work / RUST_NOTICES if name == RUST_NOTICES else payload / name
            shutil.copyfile(source, target)
            if digest(target) != hashes.get(name):
                raise ValueError(f"build manifest mismatch: {name}; rebuild the Windows desktop target")
        verify_gui_manifest(payload / "cdm-gui.exe", work / "cdm-gui.manifest")
        copy_runtime_closure(payload, triplet, system, hashes)
        copy_notices(triplet, payload, work / RUST_NOTICES)
        (work / "profile").mkdir()
        verify_programs(payload, system, work / "profile")
        if destination.exists():
            destination.rmdir()
        payload.rename(destination)
    print(f"Staged Windows x64 desktop at {destination}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("record", "stage"))
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--stage-dir", type=Path)
    parser.add_argument("--cargo")
    args = parser.parse_args()
    try:
        if args.command == "record" and args.cargo:
            record(args.build_dir.resolve(), args.cargo)
        elif args.command == "stage" and args.stage_dir:
            stage(args.build_dir.resolve(), args.stage_dir.absolute())
        else:
            parser.error("record requires --cargo; stage requires --stage-dir")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"Desktop staging failed: {error}")


if __name__ == "__main__":
    main()
