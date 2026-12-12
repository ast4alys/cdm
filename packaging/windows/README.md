# Windows packaging (Phase 6 groundwork)

Linux remains the supported runtime. This directory defines the per-user MSI
and winget channel so the update manifest, install-source marker, and refusal
policy match the Linux design when the Windows port lands. It requires Windows
with WiX v4 and has not been exercised by CI.

## Install classes

| Channel | Marker | Updater |
| --- | --- | --- |
| Per-user MSI | `%LOCALAPPDATA%\cdm\install-source` = `winget` | `winget upgrade --id OpuHossain.cdm` |
| Portable zip | `cdm.portable` beside `cdm.exe` | cdm replaces the versioned tree |
| Unmarked | none | `unknown`; cdm refuses to self-update |

The MSI marker is deliberately `winget` because winget is the supported upgrade
channel. A manually installed MSI therefore reports the same guidance as a
winget install; ship it through winget when possible.

## Build

```powershell
dotnet tool install --global wix
./build-msi.ps1 -Version 0.4.0 -SourceDir build\stage -Out dist
```

`build-msi.ps1` creates `cdm-<version>-windows-x86_64.msi` and signs it with
`signtool` when `SIGNTOOL_CERT`, `SIGNTOOL_PASSWORD`, and
`SIGNTOOL_TIMESTAMP_URL` are set. Authenticode-sign both the MSI and the
executables before publishing.

## winget

`winget/OpuHossain.cdm*.yaml` is the three-file manifest set. Replace
`@CDM_VERSION@`, `@CDM_RELEASE_DATE@`, `@CDM_SHA256_X64@`, and
`@CDM_SHA256_ARM64@`, then validate and submit:

```powershell
winget validate --manifest packaging/windows/winget
winget install --manifest packaging/windows/winget
```

The product code is the MSI UpgradeCode so winget can correlate upgrades.
Update the `PackageVersion` and installer hashes on every release; do not reuse
a version entry.

## Release assets

Asset names must match `scripts/gen-update-manifest.py`:

```text
cdm-<version>-windows-x86_64.msi
cdm-<version>-windows-x86_64.zip
cdm-<version>-windows-aarch64.msi
cdm-<version>-windows-aarch64.zip
```

The manifest core prefers the zip for self-update and reports winget for MSI
installs.

## Verification gate (native runner required)

1. Install the MSI as a standard user; confirm `%LOCALAPPDATA%\cdm\install-source`
   is `winget` and `cdm update apply` refuses.
2. Upgrade N-1 to N through winget; confirm the uninstall entry, startup
   registration, and browser manifests survive.
3. Uninstall; confirm no `%LOCALAPPDATA%\Programs\cdm`, marker, startup entry,
   or native-host manifest remains.
4. Apply a signed zip update from N-1 to N in a temp prefix; confirm the helper
   waits for the daemon, swaps the version, and relaunches.
5. Verify Authenticode on the MSI, `cdm.exe`, `cdm-gui.exe`, and
   `cdm_native_host.exe`.

## Building the Phase 1 targets

Use an x64 Visual Studio developer shell with clang-cl, the Windows SDK, CMake,
Ninja, Python 3, Node, and the stable x86_64-pc-windows-msvc Rust toolchain.
Set `VCPKG_ROOT` to a bootstrapped vcpkg checkout at the commit in the
local `vcpkg.json` manifest. From the repository root run

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64
ctest --preset windows-x64 --verbose
.\build-windows-x64\cdm-gui.exe --ipc-version
```

The foundation builds the production segmenter and vendored parsers, both
browser bundles and the locked Rust client. The C test exercises 64-bit range
planning, C11 atomics, parsing and the dependency DLLs, including curl's
Schannel backend. CI also launches the staged client and waits for its CDM
window. The daemon, CLI, browser host and installer have later native gates.
Linux retains the Criterion tests, GNU linker-wrap tests and PTY-based
daemon integration fixtures. Their Windows behavioral coverage is assigned
to the runtime phases in the [port plan](../../docs/superpowers/plans/2026-12-12-windows-port.md).

### Fast iteration from Linux

Use the same foundation test target locally for changes to shared C code and
the extensions. Configure once and reuse the build directory between edits.

```sh
cmake -S . -B build-foundation -G Ninja -DCMAKE_BUILD_TYPE=Release -DDOWNLOADMGR_FOUNDATION_ONLY=ON -DBUILD_TESTING=ON
cmake --build build-foundation
ctest --test-dir build-foundation --output-on-failure
```

For a quick Windows compiler check of the production segmenter, run the
following from the same checkout. This source uses compiler-provided headers,
so clang-cl can compile it on Linux without installing the Windows SDK.

```sh
clang-cl --target=x86_64-pc-windows-msvc /nologo /std:c11 /W4 /WX /c src/engine/segmenter.c /Fobuild-foundation/segmenter-win64.obj
llvm-readobj --file-headers build-foundation/segmenter-win64.obj
```

Look for `Format: COFF-x86-64`. The local tests exercise Linux libraries.
Run native Windows tests when changing a Windows API or DLL boundary and at
each phase gate. A persistent Windows PC or VM can use the same
`windows-x64` preset above and retain its build directory, vcpkg packages
and Cargo target directory between runs. For hosted checks, dispatch CI
with `windows_only=true`. The workflow saves compiled vcpkg packages after
configuration so a later GUI failure still leaves them available for reuse.
