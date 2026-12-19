# Test cdm in a Windows 11 x64 VM

## Test the port in this VM

1. Use the [Windows build commands](../packaging/windows/README.md#clean-desktop-build-and-tests)
   to run the native tests and stage the desktop. For a quick install check,
   build the [unsigned setup](../packaging/windows/README.md#build-and-inspect-the-unsigned-setup).
   Keep an extra standard user account for interactive testing.
2. Copy the stage to a local path with spaces. Open a regular PowerShell in
   that directory. Run `cdm.exe doctor` to record the directories and the
   daemon endpoint. Run these commands using their full or relative paths.

   ```powershell
   .\cdm-gui.exe --ipc-version | Write-Output
   .\cdm.exe daemon status
   .\cdm.exe gui
   .\cdm.exe daemon status
   .\cdm.exe cli list
   ```

   Expect 21 and one running daemon after opening the GUI. Test dashboard,
   search, and keyboard shortcuts in light and dark mode at 100% and 150%
   scaling. Restart the daemon while the GUI is open, then launch the GUI
   again while the daemon is already running.
3. Start an HTTP origin in a separate PowerShell. The developer account needs
   Python for this fixture. Keep the origin open while testing from the
   standard account.

   ```powershell
   $origin = New-Item -ItemType Directory (Join-Path $env:TEMP "cdm-origin-$([guid]::NewGuid())")
   [IO.File]::WriteAllBytes((Join-Path $origin.FullName 'hello.bin'), [byte[]](0..255))
   python -m http.server 8765 --bind 127.0.0.1 --directory $origin.FullName
   ```

   Add `http://127.0.0.1:8765/hello.bin` in the GUI. Check the completed
   history entry, use **Reveal in file manager**, and compare the download's
   SHA-256 to the source file with `Get-FileHash`. Close the GUI and verify
   the tray still controls the daemon. Restart Explorer from Task Manager and
   check that the tray icon returns. Test with Windows notifications disabled.
4. Stop the staged daemon with `cdm.exe daemon stop`. Transfer just the setup
   EXE to the test account and run it. Check that Start and the desktop have
   CDM shortcuts with the project icon. Verify that Installed Apps and
   Control Panel's Programs and Features (`appwiz.cpl`) each show one `cdm`
   entry with the project version reported by `cdm.exe --version`.
   Verify the Welcome, License, Installation folder, Additional tasks, review,
   progress, and completion pages. Try a new folder containing spaces and confirm
   the disk-space readout updates when choosing a drive. Browse back and confirm
   selections persist. Verify **Add cdm to my PATH** starts unchecked on a clean install.
   With it unchecked, compare the user PATH before and after setup. Repeat
   with the checkbox checked and run `cdm --version` from a new terminal.
   Verify a newer setup starts with the saved choice, and that clearing it
   during an upgrade or uninstalling removes the cdm entry from user PATH.
   Repeat the smoke test from Start,
   with the installed `cdm.exe` for CLI commands. Check that the main window
   opens centered in a compact, normal window with the taskbar visible and that
   no terminal opens. Resize, minimize, maximize and restore it. Confirm the
   toolbar and status bar fit at its minimum size. Repeat at 100%, 125%, and
   150% scaling. Check setup text, graphics, and navigation at 100%, 150%, and
   200% scaling. Expect `msi` in update status.
   `update apply` prints the manual upgrade instructions.

   ```powershell
   $cdm = Join-Path $env:LOCALAPPDATA 'Programs\cdm\cdm.exe'
   & $cdm doctor
   & $cdm update status
   & $cdm update apply
   & $cdm daemon enable
   & $cdm daemon status
   ```

   Sign out and back in to verify login startup. Then run `& $cdm daemon disable`
   and repeat sign-in to verify the daemon stays stopped until launched.
   Remove the test install through Programs and Features. Verify that it opens
   the CDM uninstall wizard and defaults to keeping settings, history, and logs.
   After uninstall, refresh both app lists and verify that the entry and selected
   shortcuts are gone. Reinstall, select the data removal checkbox, and verify
   this time that state is removed while downloaded files remain.

## Qualify the signed candidate

This matrix applies to releases built with the **Release (signed Windows)**
workflow (`release-signed.yml`). The default **Release** workflow publishes an
unsigned Windows installer; Authenticode steps do not apply there. Run the
install, upgrade, rollback, and uninstall checks as a smoke test and keep the
logs with the release notes.

Use a disposable Windows 11 x64 VM snapshot with two standard users. For
the clean install, use a VM without developer tools or added VC runtime
dependencies. Copy only the signed setup into an empty directory and
disconnect the VM's external adapter at the hypervisor. Windows loopback
remains usable. Keep the original setup and its candidate record immutable.
Record the Windows edition, build and update revision, the semantic and MSI
versions, and the expected publisher and timestamp before installation.

```powershell
$setup = (Resolve-Path .\cdm-*-windows-x86_64-setup.exe).Path
Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' |
    Select-Object ProductName, EditionID, DisplayVersion, CurrentBuild, UBR
Get-FileHash -LiteralPath $setup -Algorithm SHA256
Get-AuthenticodeSignature -LiteralPath $setup | Format-List Status, SignerCertificate, TimeStamperCertificate
Start-Process -FilePath $setup -ArgumentList '/log', "`"$env:TEMP\cdm-clean-install.log`"" -Wait
```

Match the hash and signer to `candidate.json`. Run the trust check before
disconnecting if the clean VM needs online certificate-chain verification.
Preserve the Burn log and adjacent MSI logs for every run. Use distinct log
names for upgrades, downgrade attempts, repair and failure cases.

| Case | Procedure and evidence |
| --- | --- |
| Offline clean install | Run the wizard without elevation. Open cdm from Start. Check for one Installed Apps entry, protocol 21, manual setup update guidance, and a disabled login opt-in. Confirm `update check` reports a recoverable error offline. |
| Running upgrade and resume | Install an older EXE in both accounts. In the first one, enable login, register Chrome and Firefox, complete a synthetic download, and leave a ranged transfer in progress. With the GUI or native host open, run the candidate. Capture the busy prompt, cancel once, repeat with Retry after closing the blocker, and reopen cdm. Compare app version, original queue IDs, download hashes and the HTTP Range requests against the saved checkpoints. Expect one completed row per download and preserved browser manifests, login, and configuration. |
| RC ordering and downgrade | For a version with RCs and stable available, run RC1, RC2, then stable, and record all three MSI versions. Use isolated fixtures for missing steps in the version sequence and identify their hashes. Attempt to install the older RC over stable and verify it remains stable. Test uninstall followed by installation of the older release. Include the actual candidate in the applicable part of the matrix. |
| Rollback | With an older install, use the candidate wizard to trigger Retry/Cancel via a busy GUI. For a failure later in the exact candidate, use the disposable account to deny writes to the older install's `browser` directory as described below. Verify installed files, Start, queue, config and registrations after restoring its ACL. Use the post-file-write fixture as a separate deterministic check and archive both MSI logs. |
| Uninstall and second account | With both accounts installed, check that uninstall cancellation leaves integrations in place. Replace one Run value and one native messaging entry with an unrelated test path. Finish uninstall through Installed Apps in the first user. Confirm owned entries are removed and state stays by default. Reinstall and repeat with **Remove settings, download history, and logs** checked. Confirm the first user's state is removed, and verify preservation of foreign values, completed downloads, and the second user's independent install and registrations. |
| PATH opt-in and cleanup | In a clean account, compare user PATH before and after installing with **Add cdm to my PATH** unchecked. Repeat with it checked and run `cdm --version` from a new terminal. Verify the next setup shows the saved choice. Clear the checkbox during upgrade and verify that only the cdm entry is removed. Repeat with uninstall after a PATH-enabled install. |
| Missing and modified payload | With no existing cdm in the first account, run separate truncated and modified copies of the candidate. Expect signature verification to fail and setup to fail without installing anything, even while offline. Keep these copies in separate directories and hash those copies separately. Recheck the original hash before restarting the clean install from the original EXE. |
| Staged and installed desktop | Repeat the smoke and login checks for both layouts. With the installed daemon stopped, run a staged copy from a different directory. Start the candidate repair or an upgrade and verify setup leaves that daemon's PID running and reports the conflicting install identity as appropriate. |

For a resumable transfer, the existing recovery test can print its synthetic
body hash and received byte ranges while you drive the UI. From the repository
root in a separate developer-account PowerShell, start the fixture below. Use
`before.bin` for the completed job and `resume.bin` for the interrupted job.
Wait for data before upgrading. The fixture holds each new request after its
prefix until you press Enter. Release the gate after setup and resume the
job. Use its final printed ranges to verify continuation.

```powershell
$fixture = Join-Path $env:TEMP "cdm-upgrade-$([guid]::NewGuid()).py"
@'
import hashlib
import sys
import threading
sys.path.insert(0, "tests")
from test_windows_http import http_origin
from test_windows_http_recovery import RecoveryOrigin, SEGMENTED, configure_origin

class UpgradeOrigin(RecoveryOrigin):
    def send_transfer(self, data, status=200, content_range=None):
        if self.path == "/before.bin":
            self.headers_for_response(len(data), status, content_range)
            self.wfile.write(data)
        else:
            self.headers_for_response(len(data), status, content_range)
            prefix = min(len(data), 512 * 1024)
            try:
                self.wfile.write(data[:prefix])
                self.server.release.wait()
                self.wfile.write(data[prefix:])
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass

with http_origin(UpgradeOrigin) as (server, url):
    server.request_lock = threading.Lock()
    configure_origin(server, gate=True)
    print(f"{url}/before.bin  {url}/resume.bin", flush=True)
    print(hashlib.sha256(SEGMENTED).hexdigest(), flush=True)
    input("Press Enter after upgrade to release the origin: ")
    server.release.set()
    input("Press Enter after both jobs complete to print ranges: ")
    print(server.requests)
'@ | Set-Content -LiteralPath $fixture -Encoding UTF8
python -B $fixture
```

For the exact-candidate rollback attempt, take a snapshot with the older
version installed and record hashes of the installed executables and browser
ZIPs. Use the Security tab on the installed `browser` directory to deny the
test account write and delete permissions on that directory and its files.
Run the candidate upgrade, record the failed action and rollback from the MSI
log, and restore the original permissions before checking the older payload.
If Windows Installer merely requests a reboot or only reaches the busy
preflight, record that outcome and leave the exact late-failure case open.
Restore the snapshot between attempts.

Build the separate late-rollback fixture in an x64 Developer PowerShell with
the newer desktop stage and pinned WiX tools. Use a new output directory.
Its injected failure executes after the install file script, while the old
product is still registered. This is a test-only bundle with a different hash.
Verify the older payload and shortcut are present again, the daemon can
restart, and the queue and integrations still match the pre-upgrade records.

```powershell
$version = python -B scripts/version.py get product
$msiVersion = python -B scripts/version.py windows-msi
python -B tests/build_windows_rollback_fixture.py "$packageBuild\stage" "$packageBuild\rollback" --product-version $version --numeric-version $msiVersion
```

To prepare damaged copies, run the following with `$setup` pointing to the
verified original. Test the two outputs on a clean snapshot.

```powershell
$damage = New-Item -ItemType Directory (Join-Path $env:TEMP "cdm-damage-$([guid]::NewGuid())")
$bytes = [IO.File]::ReadAllBytes($setup)
$truncated = Join-Path $damage.FullName 'truncated.exe'
[IO.File]::Copy($setup, $truncated)
$stream = [IO.File]::OpenWrite($truncated)
try { $stream.SetLength($bytes.Length - 65536) } finally { $stream.Dispose() }
$middle = [int]($bytes.Length / 2)
$bytes[$middle] = $bytes[$middle] -bxor 1
$modified = Join-Path $damage.FullName 'modified.exe'
[IO.File]::WriteAllBytes($modified, $bytes)
Get-AuthenticodeSignature -LiteralPath $truncated, $modified
```

## Browser matrix

For Chrome, Firefox, Chromium, and Edge, use a clean browser profile with
the staged copy. Extract the extension ZIP and register it with the
[staged build instructions](browser-integration.md#register-a-staged-build-or-a-separate-extension-copy).
For Chrome, Edge, and Firefox, repeat from a clean profile with the
candidate installed. Open **Browser setup** on the setup completion screen
and load the installed extension. Verify it connects without a separate
`cdm browser install` command. Check that uninstall removes the three
native host registrations ending in `org.cdm.browser.windows`.

- Record the browser version, extension version and ID, native messaging key
  and views actually consulted, resolved JSON manifest path, and native host
  executable path. Query the key with both `reg query ... /ve /reg:32` and
  `/reg:64`. For actual lookup order, use a registry trace of the browser
  filtered to `NativeMessagingHosts\org.cdm.browser`. Check Edge with other
  browser registrations absent so a fallback cannot mask a broken key.
- Use the loopback HTTP fixture to test capture, confirmation, dismissal, and
  progress. Confirm one daemon job for acceptance and browser fallback on
  dismissal. Check a missing or mismatched GUI in a copied stage, offer
  expiry, host disconnect, and readiness timeout. Use the native-host CTest
  logs as supporting evidence.
- Repeat capture, confirm/dismiss and progress for synthetic HLS, DASH and
  supported YouTube/SABR fixtures. Use the [media guide](media.md) and the
  ffmpeg/ffprobe loopback media tests. Record which offers reached the native
  dialog and whether the saved output played. Use an empty tool path to verify that remuxing works without an external tool.

## Linux regression and VM power checks

Use the Linux regression job from the candidate workflow, or run the commands
below in a Linux checkout of the candidate commit with the dependencies
installed. Archive the results and logs.

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
cd cdm-gui
cargo fmt --check
cargo clippy --all-targets --locked -- -D warnings
cargo test --locked
```

Run actual sleep and shutdown only in a disposable Windows VM snapshot.
Check `powercfg /a` first. In the candidate's queue settings, choose Sleep
or Shutdown as the completion action and enable `post_actions.allow_sleep`
or `post_actions.allow_shutdown` with `cdm config set <key> true`. Complete a
loopback job and wait at least five seconds after the entire queue drains.
Record the power event, the daemon log, and the completed file and queue state
after wake or restart. Repeat for both actions. If the VM cannot suspend, use
a disposable VM with a supported sleep state to close that case.

## Record qualification

Run this in the unpacked `windows-signed-candidate` directory. Fill in the
tester, OS details, and each evidence location. Set a result to `pass` only
when its tests pass. An evidence location can identify an archived log bundle,
a CI run, or the corresponding reviewed test report section.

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

Keep the record outside the candidate directory when running the local
validator, which expects the setup and the two original build records there.
Send the completed JSON with the candidate run ID as described in
[release signing and publication](../packaging/windows/README.md#release-signing-and-publication).
