"""Generate WiX v4 components for the desktop staging layout."""

import argparse
import base64
import hashlib
import json
from pathlib import Path
import re
import sys
import uuid
import xml.etree.ElementTree as ET
import zipfile


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from version import load_release


WIX_NS = "http://wixtoolset.org/schemas/v4/wxs"
# Keep component GUIDs stable by install path across major upgrades.
COMPONENT_NAMESPACE = uuid.UUID("991A46E0-96A6-4A68-A2BF-AD809F80D32A")
PROGRAMS = ("cdm.exe", "cdm-gui.exe", "cdm_native_host.exe")
BUNDLES = ("browser/cdm-chromium.zip", "browser/cdm-firefox.zip")
WINDOWS_HOST = "org.cdm.browser.windows"
# Public key for the unpacked Windows payload. It keeps the extension ID stable
# across accounts and installation paths.
CHROMIUM_KEY = (
    "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAoSY8Icx6YI1/FBh6zOJ1zMM7HohsKVBC68Uj"
    "QyZC3guqTxVYwHh/HwsHphN/CBQ7wWGorWJIGMPT9eFIpZPDMpeT+UTu8EAPK3Y+Fb9gCQo3zr0X/"
    "VVOZ2vTSB/2B173k5exhpWpe6DlBJcUNtDac93K5PyTEzdqJk1tsw8KtZfGTHLjcBIpm0U+K+Zg7"
    "DofpD5Pdnu8r2/IMt7zmPFRtOFwVS/I6jT1kutdKuk8KufFbv0W9bT06pgM5OtaGwtK3+WJEUfDX3"
    "HS5csR43ZsWqyIS7t1ofmJqTD19xh5Dab6pRuK/wNA4u3Wo+KphIxCHzDouGM6cxQUdTbMAE/f0wIDAQAB"
)
HOST_REGISTRATION = {
    Path("chromium-host.json"): (r"Google\Chrome", r"Microsoft\Edge"),
    Path("firefox-host.json"): ("Mozilla",),
}


def wix_element(parent, tag, **attributes):
    return ET.SubElement(parent, f"{{{WIX_NS}}}{tag}", attributes)


def path_guid(path):
    return uuid.uuid5(COMPONENT_NAMESPACE, path.as_posix().lower())


def payload_files(source):
    for name in (*PROGRAMS, *BUNDLES, "licenses/cdm.txt"):
        if not (source / name).is_file():
            raise ValueError(f"desktop stage is missing {name}")
    for path in sorted(source.rglob("*")):
        relative = path.relative_to(source)
        if path.is_dir():
            continue
        if not path.is_file() or not (
            relative.as_posix() in (*PROGRAMS, *BUNDLES)
            or (relative.parent == Path(".") and relative.suffix.lower() == ".dll")
            or (relative.parts[0] == "licenses" and relative.suffix.lower() == ".txt")
        ):
            raise ValueError(f"unexpected input in desktop stage: {relative}")
        yield relative


def write_browser_payload(source, output):
    files = {}
    for browser in ("chromium", "firefox"):
        relative_dir = Path("browser") / browser
        destination = output / relative_dir
        destination.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(source / f"browser/cdm-{browser}.zip") as archive:
            seen = set()
            for name in archive.namelist():
                if (not re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9_.-]*[.][a-zA-Z0-9]+", name)
                        or name.lower() in seen):
                    raise ValueError(f"invalid or repeated entry in {browser} extension: {name}")
                seen.add(name.lower())
                path = destination / name
                path.write_bytes(archive.read(name))
                files[relative_dir / name] = path

        background = destination / "background.js"
        script = background.read_text(encoding="utf-8")
        declaration = 'const HOST_NAME = "org.cdm.browser";'
        if script.count(declaration) != 1:
            raise ValueError(f"could not locate the {browser} native host name")
        background.write_text(
            script.replace(declaration, f'const HOST_NAME = "{WINDOWS_HOST}";'), encoding="utf-8",
        )

        manifest_path = destination / "manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        host = {
            "name": WINDOWS_HOST,
            "description": "Core Download Manager browser host",
            "path": "cdm_native_host.exe",
            "type": "stdio",
        }
        if browser == "chromium":
            manifest["key"] = CHROMIUM_KEY
            manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            digest = hashlib.sha256(base64.b64decode(CHROMIUM_KEY)).hexdigest()[:32]
            extension_id = digest.translate(str.maketrans("0123456789abcdef", "abcdefghijklmnop"))
            host["allowed_origins"] = [f"chrome-extension://{extension_id}/"]
        else:
            host["allowed_extensions"] = [manifest["browser_specific_settings"]["gecko"]["id"]]
        relative = Path(f"{browser}-host.json")
        path = output / relative
        path.write_text(json.dumps(host, indent=2) + "\n", encoding="utf-8")
        files[relative] = path

    files[Path("browser/setup.html")] = Path(__file__).with_name("browser-setup.html")
    return files


def write_payload(source, files, target):
    ET.register_namespace("", WIX_NS)
    root = ET.Element(f"{{{WIX_NS}}}Wix")
    fragment = wix_element(root, "Fragment")
    group = wix_element(fragment, "ComponentGroup", Id="DesktopPayload")
    directory = wix_element(fragment, "DirectoryRef", Id="CdmInstallFolder")
    directories = {Path("."): directory}
    directory_cleanup = {}

    inputs = {relative: source / relative for relative in files}
    inputs.update(write_browser_payload(source, target.parent / "browser-payload"))
    for relative, input_file in inputs.items():
        for parent in reversed(relative.parents):
            if parent not in directories:
                directories[parent] = wix_element(
                    directories[parent.parent], "Directory",
                    Id=f"Dir_{path_guid(parent).hex}", Name=parent.name,
                )
        guid = path_guid(relative)
        component_id = f"Payload_{guid.hex}"
        component = wix_element(
            directories[relative.parent], "Component", Id=component_id, Guid=str(guid),
        )
        file_id = f"File_{guid.hex}"
        wix_element(component, "File", Id=file_id, Name=relative.name, Source=str(input_file))
        wix_element(
            component, "RegistryValue", Root="HKCU", Key=r"Software\cdm\Installer\Files",
            Name=guid.hex, Type="integer", Value="1", KeyPath="yes",
        )
        for browser_key in HOST_REGISTRATION.get(relative, ()):
            wix_element(
                component, "RegistryValue", Root="HKCU", Type="string",
                Key=rf"Software\{browser_key}\NativeMessagingHosts\{WINDOWS_HOST}",
                Value=f"[#{file_id}]",
            )
        wix_element(group, "ComponentRef", Id=component_id)
        for parent in relative.parents:
            directory_cleanup.setdefault(parent, component)

    for path, node in directories.items():
        wix_element(directory_cleanup[path], "RemoveFolder",
                    Id=f"Remove_{path_guid(path).hex}", Directory=node.attrib["Id"], On="uninstall")

    # Older MSI registrations can retain component references after the public
    # uninstall entry disappears. Remove the current install's manifest files
    # explicitly on final removal, using MSI's transactional RemoveFiles action.
    cleanup = wix_element(directory, "Component", Id="FinalUninstallCleanup",
                          Guid=str(path_guid(Path("FinalUninstallCleanup"))))
    wix_element(cleanup, "RegistryValue", Root="HKCU", Key=r"Software\cdm\Installer",
                Name="FinalUninstallCleanup", Type="integer", Value="1", KeyPath="yes")
    wix_element(group, "ComponentRef", Id="FinalUninstallCleanup")
    def install_folder(path):
        return "[CdmInstallFolder]" + ("\\".join(path.parts))

    cleanup_files = {}
    for relative in [*inputs, Path("share/cdm/install-source")]:
        folder = install_folder(relative.parent)
        cleanup_files.setdefault(folder, []).append(relative.name)
    cleanup_files.setdefault("[CdmInstallFolder]share", [])
    for path in directories:
        cleanup_files.setdefault(install_folder(path), [])
    user_state = {
        "[LocalAppDataFolder]cdm": [
            "downloads.db", "downloads.db-wal", "downloads.db-shm", "downloads.db-journal",
            "downloads.db.backup.*", "daemon.log",
        ],
        "[AppDataFolder]cdm": [
            "config.toml", "update-state.json", "daemon.log", "daemon.log.*",
            "gui.log", "gui.log.*", "native-host.log", "native-host.log.*",
        ],
    }
    final_removal = 'Installed AND REMOVE~="ALL" AND NOT UPGRADINGPRODUCTCODE'
    # A legacy component client can also prevent RemoveShortcuts from removing
    # the installed desktop link. Use the same final-uninstall component as the payload.
    wix_element(fragment, "SetProperty", Id="CdmDesktopRemovalDir", Value="[DesktopFolder]",
                After="InstallValidate", Sequence="execute",
                Condition=final_removal + ' AND CDM_REGISTERED_DESKTOP_SHORTCUT = "#1"')
    wix_element(cleanup, "RemoveFile", Id="CdmRemoveDesktopShortcut",
                Property="CdmDesktopRemovalDir", Name="cdm.lnk", On="uninstall")
    for index, (folder, names) in enumerate((cleanup_files | user_state).items()):
        condition = final_removal
        if folder in user_state:
            condition += ' AND CDM_REMOVE_USER_DATA = "1"'
        prop = f"CdmRemovalDir{index}"
        wix_element(fragment, "SetProperty", Id=prop, Value=folder,
                    After="InstallValidate", Sequence="execute", Condition=condition)
        for number, name in enumerate(names):
            wix_element(cleanup, "RemoveFile", Id=f"CdmRemoveFile{index}_{number}",
                        Property=prop, Name=name, On="uninstall")
        wix_element(cleanup, "RemoveFolder", Id=f"CdmRemoveDir{index}",
                    Property=prop, On="uninstall")

    ET.ElementTree(root).write(target, encoding="utf-8", xml_declaration=True)
    return sum(path.stat().st_size for path in inputs.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("internal", type=Path)
    args = parser.parse_args()
    try:
        release = load_release()
        numeric = release.windows_msi
        source = args.source.resolve()
        internal = args.internal.resolve()
        if source == internal or source in internal.parents:
            raise ValueError("the installer output must be outside the desktop stage")
        files = list(payload_files(source))
        output = internal / f"cdm-{release.product}-windows-x86_64"
        output.mkdir(parents=True, exist_ok=True)
        payload_bytes = write_payload(source, files, output / "payload.wxs")
        marker_bytes = (output / "install-source").write_bytes(b"msi")
        print(json.dumps({"directory": str(output), "product": release.product, "msi": numeric,
                          "estimatedSizeKiB": (payload_bytes + marker_bytes + 1023) // 1024}))
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
        sys.exit(f"MSI payload: {error}")


if __name__ == "__main__":
    main()
