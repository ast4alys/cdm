# Windows contributor guide

The Windows port targets Windows 11 x64 on local NTFS. The release candidate
uses one offline per-user setup EXE. Run the commands below from the
repository root in x64 PowerShell. Use the [VM smoke tests](#vm-smoke-tests) for an interactive check.

If you are starting from a fresh checkout, clone the repository after
installing Git for Windows.

```powershell
git clone https://github.com/ast4alys/cdm.git
Set-Location cdm
```

## Build prerequisites

- Visual Studio 2022 Build Tools with **Desktop development with C++**,
  x64 MSVC 14.44, its x64 C++ Redistributable files, and Windows SDK
  10.0.26100.0. Install LLVM with `clang-cl.exe` and `llvm-readobj.exe` on PATH.
- CMake, Ninja, Git for Windows, Python 3, and Rust with cargo, rustfmt and
  Clippy for `x86_64-pc-windows-msvc`. Node.js enables the browser JavaScript
  tests. The managed update test also uses the OpenSSL CLI from Git for Windows.
- For installer builds, install the .NET 6 SDK and WiX 4.0.6 with the extensions
  listed below. [Windows package](../../.github/workflows/windows-package.yml) records
  the CMake, Ninja, Python, Node, and Rust versions used in automated builds.

In a fresh PowerShell, initialize the x64 build environment before configuring
CMake. If execution policy blocks the repository scripts, start the shell
with `powershell.exe -NoProfile -ExecutionPolicy Bypass` or
`pwsh -NoProfile -ExecutionPolicy Bypass` for that process.

```powershell
. .\packaging\windows\enter-build-shell.ps1
$env:VSCMD_ARG_TGT_ARCH
(Get-Command rc.exe).Source
```

Expect `x64` and an SDK path ending in `x64\rc.exe`. Use the same shell for
CMake, Cargo, staging, and WiX. The initializer sets `GPUI_FXC_PATH` to the
selected SDK's x64 shader compiler for CMake and direct Cargo builds.

Bootstrap the manifest's pinned vcpkg revision once. Run the bootstrap after
selecting the x64 toolchain since the Visual Studio initializer can supply a
different `VCPKG_ROOT`.

```powershell
$env:VCPKG_ROOT = Join-Path $env:LOCALAPPDATA 'cdm-tools\vcpkg'
$baseline = (Get-Content -Raw packaging/windows/vcpkg.json | ConvertFrom-Json).'builtin-baseline'
if (!(Test-Path "$env:VCPKG_ROOT\vcpkg.exe")) {
    git init $env:VCPKG_ROOT
    if ($LASTEXITCODE) { throw 'Could not create the vcpkg checkout.' }
    git -C $env:VCPKG_ROOT fetch --depth=1 https://github.com/microsoft/vcpkg.git $baseline
    if ($LASTEXITCODE) { throw 'Could not fetch the vcpkg baseline.' }
    git -C $env:VCPKG_ROOT checkout --detach FETCH_HEAD
    if ($LASTEXITCODE) { throw 'Could not check out the vcpkg baseline.' }
    & "$env:VCPKG_ROOT\bootstrap-vcpkg.bat" -disableMetrics
    if ($LASTEXITCODE) { throw 'Could not bootstrap vcpkg.' }
}
git -C $env:VCPKG_ROOT rev-parse HEAD
```

The printed revision should match the manifest baseline. When the baseline
changes, fetch the new revision, check it out, and rerun bootstrap. Reassign
`VCPKG_ROOT` after initializing each new PowerShell session.

## Clean desktop build and tests

Run the Windows tests from a test account with its cdm daemon stopped. Use a
new `-B` directory when changing CMake toolchains, moving the checkout, or
rebuilding without cached configuration. This also fixes stale x86 compiler
settings that can cause `undefined symbol: mainCRTStartup` in an x64 build.
CMake and Cargo can reuse their downloaded dependencies and compiler caches.

The public RFC 8032 test key below enables the loopback managed update
test. If Git is installed elsewhere, locate its `usr\bin\openssl.exe` and
adjust the path.

```powershell
$env:PATH = "$env:PATH;$env:ProgramFiles\Git\usr\bin"
$testKey = 'd75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a'
$testBuild = "build-windows-dev-$([guid]::NewGuid().ToString('n').Substring(0, 8))"
cmake --preset windows-x64-desktop -B $testBuild "-DDOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX=$testKey"
cmake --build $testBuild --parallel
ctest --test-dir $testBuild --output-on-failure
python -B tests/test_ipc_protocol_sync.py "$testBuild\cdm-gui.exe"
python -B tests/test_windows_stage_desktop.py
python -B tests/test_windows_package_version.py
$env:CDM_TEST_WINDOWS_BINARY = (Resolve-Path "$testBuild\cdm.exe").Path
Push-Location cdm-gui
try {
    cargo fmt --check
    cargo clippy --all-targets --locked -- -D warnings
    cargo test --locked
    cargo test --locked daemon::windows_tests:: -- --ignored --test-threads=1
} finally {
    Pop-Location
}
```

Use the same `$testBuild` for incremental builds. The protocol check validates
the built GUI's response against the daemon header.
CTest writes `Testing\Temporary\LastTest.log` inside the selected build
directory. If the CMake-driven Rust build fails, inspect `cargo-gui.log` and
`cargo-gui.err` there.

## Build and inspect the unsigned setup

Maintainer and installer qualification procedure.

Install WiX and the matching Burn and registry-search extensions on each
packaging machine. Open a new shell and reinitialize the x64 toolchain if the
.NET global tool directory is missing from PATH.

```powershell
dotnet tool install --global wix --version 4.0.6
wix extension add -g WixToolset.Bal.wixext/4.0.6
wix extension add -g WixToolset.Util.wixext/4.0.6
wix --version
```

The wizard build uses the matching WiX 4.0.6 native SDK headers. It downloads
and verifies the two pinned NuGet packages, `WixToolset.BootstrapperCore.Native`
and `WixToolset.BalUtil`. For an offline build, put their `.nupkg` files in a
local directory and set `CDM_WIX_SDK_DIR` to that directory.

Use a separate build directory with tests disabled and the test key cleared.
Release builds supply the release verification key through the same option.
Stop at any failed build or packaging command before proceeding.

```powershell
$packageBuild = "build-windows-package-$([guid]::NewGuid().ToString('n').Substring(0, 8))"
cmake --preset windows-x64-package -B $packageBuild -DDOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX=
cmake --build $packageBuild --parallel
.\packaging\windows\stage-desktop.ps1 -BuildDir $packageBuild -StageDir "$packageBuild\stage"
.\packaging\windows\build-setup.ps1 -SourceDir "$packageBuild\stage" -Out "$packageBuild\setup"
.\packaging\windows\check-setup.ps1 -Out "$packageBuild\setup"
Get-ChildItem "$packageBuild\setup" -Filter '*-setup.exe'
```

The `windows-x64-package` preset uses Release-only vcpkg dependencies. The
desktop developer preset keeps the standard triplet with both build types.
For app changes, reuse `$packageBuild` so CMake and Cargo can reuse build
outputs, then stage into an empty directory. When changing only installer
assets or WiX sources, rerun `build-setup.ps1` and `check-setup.ps1` against the
existing stage from the same build.

Use `cdm-<version>-windows-x86_64-setup.exe` for installer testing. The setup
includes its MSI and cabinet. Build intermediates are under `setup\internal`.
Use the [VM smoke tests](#vm-smoke-tests) to verify the installed
app, CLI, and browser handoff. Generated `build-windows-*` directories and
`cdm-gui\target` are ignored by Git. Remove individual build directories once
you have saved the setup EXE and any logs you need.

## Install and use the test build

Read the license, select a destination folder, and review the size and available
space. New installs default to `%LOCALAPPDATA%\Programs\cdm` and can reuse that
folder if it already exists. Upgrades and
repairs use the registered installation folder. **Additional tasks** offers a
desktop shortcut, a shortcut in the **Core Download Manager** Start Menu folder,
opening CDM at sign-in, and **Add cdm to my PATH**. Sign-in and PATH start
unchecked on a fresh install. Open a new
terminal after enabling PATH to run `cdm` from any directory.

On the completion screen, **Finish** opens CDM when **Launch Core Download
Manager** is checked. Choose **Browser setup** for instructions to load the
installed extensions in Chrome, Edge, or Firefox. See the
[Windows browser instructions](../../docs/browser-integration.md#register-on-windows).

The installer installs the three sibling EXEs, runtime DLLs, browser ZIPs, and
license notices under the selected folder. It adds the selected shortcuts and
one entry named `cdm` in Installed Apps and in Control Panel's
Programs and Features. The entry shows the project
version, such as `0.4.2-rc1`. Burn and MSI use the numeric version internally
to order release candidates and stable upgrades. After `scripts/cdm-release bump`,
rebuild setup to show the updated `.release.toml` product version on Welcome.
The installer and application
icons use `resources/cdm.ico`, rasterized from the Linux icon in
`resources/cdm.svg`. Run a newer setup EXE to upgrade in place.
To install an older version, uninstall first through Installed Apps or Programs
and Features. Uninstall removes the program, shortcuts, and its registrations.
It keeps settings, download history, and logs by default. Select **Remove settings,
download history, and logs** to delete that local state. Quiet uninstall keeps
the state. Completed downloads stay in their destination folders.
Login startup is opt-in. Setup registers the native messaging host for the
bundled extension copies. Load an extension in each browser profile that
should use cdm.

## Unsigned releases

The repository's **Release** workflow publishes unsigned Windows installers
while the project has no Authenticode code-signing certificate. A tag push (or
a **Release** dispatch at the release commit) runs one pipeline:

1. `validate` verifies the tag, version references, changelog, and signing keys.
2. `build-windows` runs the full Windows CTest, Rust, and protocol suites and
   uploads the unsigned setup with its `build.json`.
3. `build-ubuntu` tests and builds the DEB, portable tarball, and AppImage.
4. `build-distribution-packages` builds the RPM and Arch packages on their
   target distributions.
5. `publish` stages the Windows installer, signs every Linux package with the
   release GPG key, writes `SHA256SUMS.txt`, signs the update feed, attests
   provenance, and publishes the release.

What differs from a signed Windows release:

- No Authenticode signature on the setup, MSI, or bundled executables. Windows
  SmartScreen shows “Windows protected your PC” with “More info → Run anyway”
  for every new file hash.
- `scripts/verify-windows-release.py --allow-unsigned` still enforces the
  release commit, product version, MSI version, update verification key, sole
  Windows asset in the feed, and setup SHA-256. It skips the
  publisher/thumbprint and qualification checks because those require a signed
  candidate.
- The release notes automatically state that the installer is unsigned and
  include its SHA-256.
- Linux packages receive detached GPG `.sig` files; the checksum file has its
  cosign signature, and the update feed is Ed25519-signed.

Required repository secrets for this workflow: `UPDATE_SIGNING_KEY` (and its
optional passphrase), `RELEASE_GPG_PRIVATE_KEY` (and its optional passphrase),
`COSIGN_PRIVATE_KEY` / `COSIGN_PASSWORD`, and `RELEASE_GPG_PUBLIC_KEY` for tag
verification.

Before announcing an unsigned release, submit the setup EXE to
<https://www.microsoft.com/wdsi/filesubmission> as a software developer with
the published SHA-256, and keep the unsigned status and hash in the release
notes.

When the certificate is available, use the manual **Release (signed Windows)**
workflow (`release-signed.yml`), register the signing runner and environments
below, and follow the candidate/qualification flow. The first signed update
feed needs a manual upgrade for installs built before the verification key was
embedded; see [key rotation](../../docs/key-rotation.md).

## Release signing and publication

Maintainer-only procedure for signed releases.

Use a dedicated x64 Windows runner with the labels `self-hosted`, `windows`,
`x64`, and `cdm-windows-signing`. Match the Visual Studio and Windows SDK
prerequisites above. Restrict runner access to trusted release workflows.
Provision a trusted Authenticode code-signing certificate in
`Cert:\CurrentUser\My` for the runner account, with access to its associated
hardware-backed or managed signing key. In the protected `windows-signing`
environment, set the secret `CDM_WINDOWS_SIGNING_THUMBPRINT` and the variable
`CDM_WINDOWS_TIMESTAMP_URL` for the RFC 3161 endpoint. Configure required
reviewers for `windows-signing` and `windows-qualification`. The existing
`UPDATE_SIGNING_KEY` supplies the Ed25519 release feed key.

1. Push the matching release tag from a commit on `main`, or dispatch
   **Release (signed Windows)** at that revision with both candidate inputs empty.
2. Download `windows-signed-candidate` from the successful run. It also runs
   the Linux regression workflow. Keep
   `candidate.json` and `build.json` with the evidence. The signing job
   timestamps and verifies the three first-party programs, the lifecycle DLL,
   the MSI, the detached Burn engine, and the final setup before recording the
   SHA-256. The MSI stays in the bundle.
3. Run the [qualification matrix](#qualify-the-signed-candidate).
   Retain installer logs, platform and browser details, and Linux test logs
   with the completed qualification JSON.
4. Dispatch **Release (signed Windows)** again at the same tag or its exact commit. Supply that
   run ID as `candidate_run` and the completed JSON as `qualification`.
   Approve the qualification environment after reviewing the record and logs.
   Publication verifies the candidate SHA-256 again, adds it to the Linux
   release assets and checksums, and checks the signed feed against that file.
   If the update signing key changes between steps 1 and 4, build and qualify
   a new candidate so the installer trusts the key used for publication.

References for [WiX Bundle signing](https://docs.firegiant.com/wix/tools/signing/)
and [SignTool verification](https://learn.microsoft.com/windows/win32/seccrypto/using-signtool-to-verify-a-file-signature).

### Native media qualification

After bootstrapping the pinned vcpkg revision and entering the x64 developer
shell, use a separate build directory for native media qualification. To open
the VM later from the Linux host, run `~/win-vm/run-win.sh ssh`. In the VM,
enter the repository checkout and the x64 developer shell before running the
commands below.

```powershell
cmake --preset windows-x64-native-media
cmake --build --preset windows-x64-native-media --parallel
ctest --test-dir build-windows-x64-native-media --output-on-failure
python -B packaging/windows/stage_desktop.py stage --build-dir build-windows-x64-native-media --stage-dir build-windows-x64-native-media/staged
```

The normal desktop build records the vcpkg DLL hashes. The staging script
walks the PE import graph and copies its transitive runtime DLLs and vcpkg
notices. The manifest requests the FFmpeg libraries without the CLI or
GPL/nonfree features. The pinned port may include built-in codecs. The
runtime backend copies packets without opening an encoder.

## VM smoke tests

Use a Windows 11 x64 VM with a standard user account. Test the staged desktop
in a directory with spaces and repeat the smoke test after installing setup.
Run from the staged or installed directory in PowerShell.

```powershell
.\cdm.exe doctor
.\cdm-gui.exe --ipc-version | Write-Output
.\cdm.exe gui
.\cdm.exe daemon status
.\cdm.exe cli list
.\cdm.exe update status
```

Compare the IPC version to [the daemon protocol](../../docs/ipc.md). The GUI
should start one daemon. An installed setup should report `msi` as the
installation source, and `update apply` should give manual upgrade instructions.

Serve a test file from a separate PowerShell with Python installed.

```powershell
$origin = New-Item -ItemType Directory (Join-Path $env:TEMP "cdm-origin-$([guid]::NewGuid())")
[IO.File]::WriteAllBytes((Join-Path $origin.FullName 'hello.bin'), [byte[]](0..255))
python -m http.server 8765 --bind 127.0.0.1 --directory $origin.FullName
```

Download `http://127.0.0.1:8765/hello.bin` and compare its hash to the source
with `Get-FileHash`. Check Reveal in file manager, tray actions with the GUI
closed, tray recovery after Explorer restarts, and notification suppression.
Enable and disable login startup with `cdm.exe daemon enable` and
`cdm.exe daemon disable`, signing out and back in after each change.
Check the installer and dashboard at normal and high DPI.

### Browser matrix

In clean Chrome, Chromium, Edge, and Firefox profiles, follow the
[staged browser registration instructions](../../docs/browser-integration.md#register-a-staged-build-or-a-separate-extension-copy).
For Chrome, Edge, and Firefox, repeat with the installed extension and host
registration from setup. Record the browser and extension versions, extension
ID, native host manifest and executable, and registry view. Use
`reg query <key> /ve /reg:32` and `/reg:64` to inspect the registrations.

Use loopback fixtures to check capture, confirmation, dismissal, and progress
for direct files and supported [media](../../docs/media.md). Confirm that
acceptance creates one daemon job and dismissal returns control to the browser.
Check offer expiry, host disconnect, readiness timeout, and missing or
mismatched GUI in a copied stage. Verify installed host registrations are
removed on uninstall.

### Qualify the signed candidate

Use a clean Windows 11 x64 VM snapshot with two standard accounts and no
developer tools or extra runtime dependencies. Match the setup SHA-256,
publisher, and timestamp to the candidate record before disconnecting the
external network. Keep the verified setup intact. Use distinct Burn and MSI
logs for each install attempt.

```powershell
$setup = (Resolve-Path .\cdm-*-windows-x86_64-setup.exe).Path
Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' |
    Select-Object ProductName, EditionID, DisplayVersion, CurrentBuild, UBR
Get-FileHash -LiteralPath $setup -Algorithm SHA256
Get-AuthenticodeSignature -LiteralPath $setup |
    Format-List Status, SignerCertificate, TimeStamperCertificate
Start-Process -FilePath $setup -ArgumentList '/log', "`"$env:TEMP\cdm-clean-install.log`"" -Wait
```

| Case | Evidence |
| --- | --- |
| Offline install | Install without elevation. Check one Installed Apps entry, CLI/GUI startup, login opt-in off, and a recoverable offline `update check` error. |
| Running upgrade and resume | Leave a ranged transfer active on the older version. Exercise Retry and Cancel with a busy GUI or native host. After upgrading, compare queue IDs, completed hashes, HTTP ranges, login, settings, and browser registrations. |
| RC ordering and downgrade | Verify RC-to-stable ordering and that an older setup cannot replace the newer version in place. Record package versions and fixture hashes. |
| Rollback | Check cancellation with a busy GUI. On a disposable snapshot, deny writes to the older install's `browser` directory to attempt a later failure with the exact candidate. Restore the ACL and verify files and integrations against the pre-upgrade record. Use the separate rollback fixture for deterministic failure after file writes. |
| Uninstall and second account | Check cancellation, default state retention, optional state removal, and preservation of completed downloads. Verify unrelated Run/native messaging values and the other user's installation survive. |
| Missing and modified payload | On a clean snapshot, verify separate truncated and modified setup copies fail without installing anything. Record their hashes and recheck the original. |
| PATH opt-in and cleanup | Check unchecked and checked installs, persistence during upgrade, and cleanup on clearing the choice or uninstalling. |
| Staged and installed desktop | Run the smoke tests and browser matrix. Verify repair or upgrade leaves the daemon from a separate staged installation running. |
| Windows power actions | In a disposable VM, use `powercfg /a` and verify Sleep and Shutdown after the queue drains. Record power events, daemon logs, and queue/file state after waking or restarting. |

Build the deterministic rollback fixture from the newer staged desktop in the
x64 developer shell with the pinned WiX tools.

```powershell
$version = python -B scripts/version.py get product
$msiVersion = python -B scripts/version.py windows-msi
python -B tests/build_windows_rollback_fixture.py "$packageBuild\stage" "$packageBuild\rollback" --product-version $version --numeric-version $msiVersion
```

Archive the [Windows desktop tests](#clean-desktop-build-and-tests) and Linux
CTest and Rust results from the candidate workflow or its exact commit.
Record evidence for each passed check in the unpacked candidate directory.

```powershell
$candidate = Get-Content .\candidate.json -Raw | ConvertFrom-Json
$checks = [ordered]@{}
@(
    'offline_install', 'running_upgrade_resume', 'rc_to_stable_and_downgrade',
    'rollback', 'uninstall_and_second_account', 'missing_and_modified_payload',
    'path_opt_in_and_cleanup',
    'windows_ctest_rust_protocol', 'staged_desktop', 'installed_desktop_login_tray',
    'browser_staged_and_installed', 'linux_full_ctest_and_rust', 'windows_sleep_and_shutdown'
) | ForEach-Object { $checks[$_] = @{ result = 'pending'; evidence = '' } }
[ordered]@{
    version = $candidate.version
    msi_version = $candidate.msi_version
    commit = $candidate.commit
    sha256 = $candidate.sha256
    tester = ''
    windows_build = ''
    linux_environment = ''
    checks = $checks
} | ConvertTo-Json -Depth 5 | Set-Content .\qualification.json
```

Keep the completed record alongside the logs and supply it with the candidate
run ID during [publication](#release-signing-and-publication).
