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

## Testing Phase 1 on a Windows x64 machine

Use **Developer PowerShell for Visual Studio 2022** configured for x64. Install
the Desktop development with C++ workload, the Windows SDK, clang-cl and
CMake/Ninja tools for Windows. Have Git, Python 3, Node.js and the stable
x86_64-pc-windows-msvc Rust toolchain on PATH. WiX is only needed for packaging.

After pushing the port branch from Linux, clone it on Windows:

```powershell
git clone --branch port/windows https://github.com/opu-hossain/cdm.git
cd cdm
```

For the first build, set up a dedicated vcpkg checkout. These commands read
the dependency baseline from the repository and persist the checkout under
your user profile:

```powershell
$env:VCPKG_ROOT = Join-Path $env:LOCALAPPDATA 'cdm-tools/vcpkg'
$baseline = (Get-Content -Raw packaging/windows/vcpkg.json | ConvertFrom-Json).'builtin-baseline'
git init -q $env:VCPKG_ROOT
git -C $env:VCPKG_ROOT fetch --depth=1 https://github.com/microsoft/vcpkg.git $baseline
git -C $env:VCPKG_ROOT checkout --detach FETCH_HEAD
& "$env:VCPKG_ROOT/bootstrap-vcpkg.bat" -disableMetrics
```

In a new developer shell, set `VCPKG_ROOT` to that same path again.
From the cdm repository root, configure once and run the fast checks:

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-core-check
ctest --preset windows-x64
```

Expect five passing tests with Node installed. The C foundation executable
checks range planning, atomics, parsers and dependency DLLs. The native
disk-space test uses a Unicode directory and file. The IPC test covers
named pipes and detached launch with a subprocess fixture, and two tests
cover the browser extensions.

Use the lifecycle preset to build the production daemon and CLI and run the
Windows state and lifecycle checks alongside the foundation tests.

```powershell
cmake --preset windows-x64-lifecycle
cmake --build --preset windows-x64-lifecycle
ctest --test-dir build-windows-x64 --output-on-failure
```

For the full Phase 1 desktop check, reuse that build directory:

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64
.\build-windows-x64\cdm-gui.exe --ipc-version
.\build-windows-x64\cdm-gui.exe
```

Compare the printed number with `IPC_PROTOCOL_VERSION` in
`src/platform/ipc_protocol.h` (currently 21). Confirm the CDM window opens
and close it. Production GUI integration and the browser host are later milestones.

For another revision, run `git pull --ff-only` on Windows and repeat the
configure/build/test commands in the same checkout. To report a failure,
include `git rev-parse --short HEAD`, the failed command and its first error.
CTest writes its detailed output to
`build-windows-x64/Testing/Temporary/LastTest.log`. Cargo prints progress
in the console and saves its output to `build-windows-x64/cargo-gui.log`
and `build-windows-x64/cargo-gui.err` when the build exits.

If Rust reports `E0786` with corrupt metadata for `sha1_smol` under the
GUI's Cargo target directory, clean that dependency's release artifacts
and rebuild the GUI from the repository root:

```powershell
cargo clean --manifest-path .\cdm-gui\Cargo.toml --release -p sha1_smol
cmake --build --preset windows-x64 --target cdm_gui
```

If another crate's metadata is also corrupt, repeat the clean command
without `-p sha1_smol` to regenerate the full Cargo release profile. The
CMake build and vcpkg dependencies can be reused.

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
and Cargo target directory between runs.
