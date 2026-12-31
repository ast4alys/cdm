# Browser integration

The browser extension sends HTTP(S) downloads to the cdm daemon through a native
messaging host. To download detected media, open the extension toolbar popup
and select a file or stream. Review the download in the Rust GPUI confirmation
window.

Chromium uses `downloads.onDeterminingFilename` for early
interception and falls back to `onCreated`. Firefox uses `onCreated`. The
extension checks filters and the site’s Ask/Always/Never setting before it
cancels a browser download. It starts cancellation before looking up cookies
and headers. If you accept the offer, the extension removes the download from
browser history. If you reject it or the offer fails, the extension restores
the download once. The browser may leave a partial file on disk.

**Download link with cdm** and **Download page with cdm** menu choices never
cancel browser downloads.

## Browser session permissions

Both extensions declare `<all_urls>` host access and the `downloads`,
`nativeMessaging`, `activeTab`, `contextMenus`, `storage`, `scripting`,
`webRequest`, `webNavigation`, and `cookies` permissions. Session sharing is
enabled when the browser reports the all-sites grant. If access is withheld,
use **Allow CDM to access download session** in the toolbar or grant it in the
browser's extension settings. Revoke host access there to stop sharing.

For non-private single-file or media offers with the grant, CDM attempts to
correlate observed User-Agent, Referer, Origin, and Accept headers. Ambiguous
header samples are discarded. User-Agent and Referer can fall back to the
browser user agent and the offer's referrer. Authorization requires a separate
toolbar opt-in for the exact request origin (scheme, host, and port) and a
matching observed header. Cookie lookup uses the target URL and, when known,
the Firefox cookie store. Chromium also attempts a partitioned lookup when it
knows the top-level site. Cookie lookup failure can still leave other fields
available. Private browsing and a missing all-sites grant omit captured session
context. POST bodies and Blob, data, and browser-internal URLs are unsupported
as download targets.

Captured values stay in memory and are excluded from SQLite, logs, and sync
settings. Only non-secret settings persist in the extension. HTTP downloads
send the captured headers within the offered origin. Once a redirect leaves
that origin, the rest of the chain uses public requests. A download that needs
browser context after a daemon restart needs a fresh confirmed offer or a
replacement captured through **Refresh Download Address**. See the
[browser context IPC contract](ipc.md#browser-context-extension-protocol-v8)
for field limits and ownership.

The GPUI Offer shows the source URL, destination folder, filename, and media
selection. Google Drive offers keep the filename read-only and resolve it
automatically. The native host requires a matching `cdm-gui` to open the Offer.

The extension prefers the response's Content-Disposition filename, then the
browser's suggested filename. A generic URL basename appears as **Resolving
filename…**. When automatic naming is active, the daemon checks the first
transfer response and reports the destination it reserved. The window shows
**Connecting…** while waiting for the first bytes and displays an ETA once it
has a size and measured speed.

## Register on Windows

The Windows setup EXE installs ready-to-load extensions and registers their
native messaging host for your Windows account. Select **Browser setup** on
the completion screen, or open
`%LOCALAPPDATA%\Programs\cdm\browser\setup.html` later.

- In Chrome or Edge, open `chrome://extensions` or `edge://extensions`.
  Turn on **Developer mode**, choose **Load unpacked**, and select
  `%LOCALAPPDATA%\Programs\cdm\browser\chromium`.
- In Firefox, open `about:debugging#/runtime/this-firefox`. Choose **Load
  Temporary Add-on** and select
  `%LOCALAPPDATA%\Programs\cdm\browser\firefox\manifest.json`. Reload the
  temporary add-on after restarting Firefox.

Chrome and Edge's documented Windows startup installation uses machine-wide
registry entries. Chrome requires a Chrome Web Store build for this route.
Firefox requires a Mozilla-signed add-on for a persistent release installation.
[Chrome distribution](https://developer.chrome.com/docs/extensions/how-to/distribute/install-extensions) ·
[Edge distribution](https://learn.microsoft.com/en-us/microsoft-edge/extensions/developer-guide/alternate-distribution-options) ·
[Firefox signing](https://extensionworkshop.com/documentation/publish/signing-and-distribution-overview/)

### Register a staged build or a separate extension copy

Use a desktop stage with the three sibling executables, or the installed
program under `%LOCALAPPDATA%\Programs\cdm` with a separate copy of the
extension. Extract the corresponding ZIP from the program's `browser\`
directory and load it in the browser. Copy the ID displayed by Chrome,
Chromium, or Edge. Use the fixed Gecko ID for Firefox.
Run registration in PowerShell as the Windows user who runs the browser.
Use the full path below from any directory. For a staged build, set `$cdm`
to the full path to the staged `cdm.exe`.

```powershell
$cdm = Join-Path $env:LOCALAPPDATA 'Programs\cdm\cdm.exe'
& $cdm browser install --chrome --id YOUR_CHROME_EXTENSION_ID
& $cdm browser install --chromium --id YOUR_CHROMIUM_EXTENSION_ID
& $cdm browser install --edge --id YOUR_EDGE_EXTENSION_ID
& $cdm browser install --firefox --id browser@cdm.local
```

Each flag writes its own `browser\<browser>\org.cdm.browser.json` under the
cdm config directory, normally `%APPDATA%\cdm`. The manifest records the
absolute path to the sibling host and one exact extension ID. Rerun the
selected command if the extension ID or the sibling host location changes.

| Flag | Registry key under HKCU |
|---|---|
| `--chrome` | `Software\Google\Chrome\NativeMessagingHosts\org.cdm.browser` |
| `--chromium` | `Software\Chromium\NativeMessagingHosts\org.cdm.browser` |
| `--edge` | `Software\Microsoft\Edge\NativeMessagingHosts\org.cdm.browser` |
| `--firefox` | `Software\Mozilla\NativeMessagingHosts\org.cdm.browser` |

The default `REG_SZ` value holds the absolute manifest path. These HKCU
keys are shared between the 32-bit and 64-bit registry views. Edge can fall
back to Chromium or Chrome after its own registration is removed.
[Windows registry views](https://learn.microsoft.com/en-us/windows/win32/winprog64/shared-registry-keys) ·
[Chrome native messaging](https://developer.chrome.com/docs/extensions/develop/concepts/native-messaging) ·
[Chromium launcher](https://chromium.googlesource.com/chromium/src/+/b65bc1b87d2e413d2638e94cf402adc385232228/chrome/browser/extensions/api/messaging/native_process_launcher_win.cc) ·
[Edge native messaging](https://learn.microsoft.com/en-us/microsoft-edge/extensions/developer-guide/native-messaging) ·
[Firefox native manifests](https://developer.mozilla.org/en-US/docs/Mozilla/Add-ons/WebExtensions/Native_manifests)

Use `& $cdm browser uninstall --chrome` or the corresponding flag to remove
that browser's cdm registration. Run removal with the same config directory
used for installation. If the registry value points elsewhere, cdm leaves it
in place and reports a conflict.

See the [Windows browser matrix](../packaging/windows/README.md#browser-matrix) for the
remaining real-browser qualification. The Brave, Opera, and Vivaldi flags
are available on Linux.

### Check the Windows browser extension

1. Load the installed extension using the setup steps above.
2. In PowerShell, start a local download fixture. Keep this
   window open while testing. The fixture requires Python 3.

   ```powershell
   $fixture = New-Item -ItemType Directory (Join-Path $env:TEMP "cdm-browser-$([guid]::NewGuid())")
   [IO.File]::WriteAllBytes((Join-Path $fixture.FullName 'accept.bin'), [byte[]]::new(2MB))
   [IO.File]::WriteAllBytes((Join-Path $fixture.FullName 'dismiss.bin'), [byte[]]::new(2MB))
   '<a href="accept.bin" download>Accept test</a><br><a href="dismiss.bin" download>Dismiss test</a>' |
       Set-Content (Join-Path $fixture.FullName 'index.html')
   python -m http.server 8765 --bind 127.0.0.1 --directory $fixture.FullName
   ```

3. Open `http://127.0.0.1:8765/`, then set **Automatic capture** to **Ask**
   in the CDM extension popup. Click **Accept test** and confirm in the CDM
   offer window. Check that CDM shows one completed download and the file is
   2 MiB. Click **Dismiss test** and dismiss the offer. Check that the browser
   downloads that file and CDM adds no second job. To check native messaging
   independently of automatic capture, right-click either link and choose
   **Download link with cdm**.
4. If the offer never opens, check the extension's background or service-worker
   console. Use the registry table above with `org.cdm.browser.windows` as the
   final key name. Its default value should point to the native messaging
   manifest beside the installed `cdm_native_host.exe`. Check that the
   manifest lists the extension ID from the browser you are testing.

## Install Chrome or Chromium on Linux

1. Install cdm from a DEB, RPM, Arch package, or CMake install. Both `cdm` and
   `cdm_native_host` must be executable in the same binary directory. Install
   a matching `cdm-gui` for download confirmation.
2. Open `chrome://extensions` or `chromium://extensions`, enable Developer mode,
   and choose **Load unpacked**. Select the installed
   `share/cdm/browser/chromium` directory (`/usr/share/cdm/browser/chromium`
   for distro packages or `/usr/local/share/cdm/browser/chromium` for a
   default source install). For development, load the generated
   `build/browser/chromium` directory.
3. Copy the 32-character extension ID shown by the browser. Register the host:

   ```sh
   cdm browser install --chrome --id <extension-id>
   # or: cdm browser install --chromium --id <extension-id>
   ```

4. Try an ordinary HTTP(S) download. The native host starts the cdm daemon if
   needed.

The command writes `org.cdm.browser.json` under
`~/.config/google-chrome/NativeMessagingHosts/` for Chrome or
`~/.config/chromium/NativeMessagingHosts/` for Chromium. It records the exact
extension ID and absolute path to `cdm_native_host`. If you move the unpacked
extension and its ID changes, run the install command again with the new ID.

## Install Firefox

The Firefox MV3 extension uses the fixed Gecko ID `browser@cdm.local`. For
development, open `about:debugging#/runtime/this-firefox`, choose **Load
Temporary Add-on**, and select the installed
`share/cdm/browser/firefox/manifest.json` file or the generated
`build/browser/firefox/manifest.json`. Then register its host:

```sh
cdm browser install --firefox --id browser@cdm.local
```

On Linux, cdm writes the host manifest under
`~/.mozilla/native-messaging-hosts/`. Firefox removes temporary add-ons on restart. Reload the extension to use it again. Persistent Firefox
installation requires a signed extension package; `cdm-firefox.zip` is an
unsigned build artifact for signing and testing.

A direct Linux CMake install stops the daemon running from the installed
`cdm` path before replacement. The native host can start the updated daemon
on the next offer. After reinstalling from source, reload the unpacked Chromium
extension in `chrome://extensions` or `chromium://extensions`. For a Firefox
temporary add-on, remove it and load its installed `manifest.json` again in
`about:debugging`. If a download stays in the browser without a cdm badge or
popup, inspect the extension's background/service-worker console first: a
startup error can prevent the download listener from registering.

## Build the extensions for development

From the repository root, configure CMake and build the browser bundle target.

```sh
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build --target browser_extension_bundle
```

Use `build/browser/chromium` for Chromium and `build/browser/firefox` for Firefox.
The same build writes `cdm-chromium.zip` and `cdm-firefox.zip` in `build/browser`.
Edit shared scripts, pages, and styles in `browser/shared/`. The source folders
`browser/chromium/` and `browser/firefox/` supply the manifests, browser-specific
READMEs, and Chromium's service worker. After making a change, rebuild the
target and reload the extension in the browser.

## Install Edge, Brave, Opera, or Vivaldi on Linux

Load the same Chromium extension directory through the browser's extensions
page, then pass its actual 32-character extension ID:

```sh
cdm browser install --edge --id <extension-id>
cdm browser install --brave --id <extension-id>
cdm browser install --opera --id <extension-id>
cdm browser install --vivaldi --id <extension-id>
```

Start the stable browser once before registering: these flags require its
existing default config directory. The manifest paths below are relative to
HOME and use the file name `org.cdm.browser.json`:

| Flag | Required config directory | Manifest directory |
|---|---|---|
| `--edge` | `.config/microsoft-edge` | `.config/microsoft-edge/NativeMessagingHosts` |
| `--brave` | `.config/BraveSoftware/Brave-Browser` | `.config/BraveSoftware/Brave-Browser/NativeMessagingHosts` |
| `--opera` | `.config/opera` | `.config/google-chrome/NativeMessagingHosts` |
| `--vivaldi` | `.config/vivaldi` | `.config/vivaldi/NativeMessagingHosts` |

Opera shares Chrome's registration. Installing or uninstalling that entry also
affects Chrome's cdm host registration; install again with the desired extension
ID if switching browsers. Custom/XDG profile roots, beta/dev channels, Flatpak,
and Snap registration are not covered by these flags. See installer source
comments for the researched path references. Real browser handshakes remain
unverified for the four added flags in this environment.

## Toolbar, handshake, and progress

Open the toolbar popup to see media and supported tracks for the current tab,
change automatic capture for the site, or control Authorization sharing. Use Options for
global interception filters. **Ask** applies those filters and opens a desktop
Offer for matching downloads. **Always** bypasses size, extension, and MIME
filters for the origin while retaining the Offer. **Never** and site
exclusions leave automatic downloads in the browser. The toolbar badge updates
from daemon events.

On connection the extension sends native `{type:"hello",protocol:1,...}`.
The host responds with host and daemon versions and capability names.
Hello-capable clients use one persistent v2 progress socket and a v20
offer-event subscription with reconnect reconciliation. Legacy clients retain
their polling behavior.

On Windows and stacking Linux desktops such as GNOME, KDE Plasma, and XFCE,
the download offer opens as a compact, content-fitting dialog with client-side
resizing disabled. In tiling sessions such as Hyprland, Sway, i3, and bspwm,
the offer opens as a normal window and the form fills the space assigned by the
window manager. On Linux, the compositor or window manager controls the outer window bounds.

## Detect and download media

Media detection is active by default on permitted HTTP(S) pages, including
embedded HTTP(S) players. Start playback and open the extension toolbar
popup. Its media list is the only place the extension offers detected media.
Select a direct file, stream, or available quality to review its filename and
folder in cdm. The choices remain available after you cancel a confirmation.

CDM observes response metadata for direct audio and video and detects HLS and
DASH manifests, including those used by players with a Blob URL. Play a public
YouTube video to see available qualities. If a quality needs fresh playback
authorization, keep the video playing and refresh the media list. Supported
layouts and remuxing are described in [Media downloads](media.md).

Chromium and Firefox require HTTP(S) host access to observe playback requests,
including requests to a separate CDN. Session context follows the
[browser session permission rules](#browser-session-permissions). Recent candidate URLs and metadata can be held
in extension-only session memory across background suspension.

## Automatic interception settings

Open the extension's options page. `storage.sync` stores configuration only:

- Minimum file size is a nonnegative integer in **bytes**, default 0. Unknown
  sizes remain in the browser when a positive minimum is set.
- Extension and MIME allow/deny lists are comma-separated, case-insensitive,
  and default empty. Extension tokens omit the dot; MIME supports exact types,
  `type/*`, and `*/*`. Deny matches win. When allowlists exist, matching either
  list allows the download. Each list accepts at most 64 entries.
- Site exclusions accept ASCII/punycode hostnames and a leading `*.` wildcard;
  no regular expressions, URLs, or ports. Exact hosts match only that host;
  `*.example.invalid` matches both the base host and its subdomains, using label
  boundaries. At most 64 entries are accepted.

Explicit menu choices bypass automatic filters and exclusions. Invalid settings
or read failures leave automatic downloads in the browser. A `SKIP` badge/title
explains a bypass. Options writes are validated before saving; failed writes are
reported. Filter/site JSON is separately capped at 6000 UTF-8 bytes.

The extension sends `{type:"set_site_exclusions",sites:[...]}` before each native
offer, including a new host connection's first offer. The host validates and
acknowledges it with `site_exclusions_set`; invalid updates preserve its prior
policy. Offers carry `automatic:true` for interception or `false` for menu
choices (missing mode defaults to automatic). Excluded automatic offers return
`offer_skipped` with the request ID before daemon/popup startup. This policy is
independent of the daemon IPC protocol.

## Download all links on a page

Right-click a permitted HTTP(S) page and choose **Download all links with CDM**.
The extension collects unique links and media URLs from the top-level
document, up to 500 entries and a 512 KiB payload. Batch Add shows a notice
when the selection is truncated. Filter by file type or search, check the links
you want, select the folder, queue, and category, then submit.

The desktop first checks the URL suffix, then the HTML download filename,
activity badge, and link label for type hints. Moodle `mod/resource/view.php`
and `pluginfile.php` paths fall under Documents when no recognized extension
hint is available. These hints classify links without fetching them. Batch
handoff sends URLs and bounded hints only, so authenticated LMS links may
require the normal single-download handoff to carry session context.

## Refresh a download URL

For a paused or failed HTTP download, choose **Refresh Download Address…** from
the desktop row menu or the failed Offer window. Paste a replacement URL and
any required request headers, then choose **Verify and Resume**. You can also
run `cdm refresh ID URL --header 'Name: value'` from a terminal.

With **Refresh via Browser**, CDM opens the source page or falls back to the
download origin. Trigger the replacement in that tab within two minutes.
Capture follows the extension's interception and session-sharing settings.
**Cancel** ends the wait.

CDM keeps the same download ID and saved ranges when the replacement passes
the size and validator checks. If the representation differs, choose
**Restart Download from Scratch** to discard those ranges, or cancel to keep
them. The CLI equivalent is `cdm refresh ID URL --force`.

## Remove browser integration on Linux

Disable or remove the extension in the browser, then remove its host manifest:

```sh
cdm browser uninstall --chrome
cdm browser uninstall --chromium
cdm browser uninstall --firefox
cdm browser uninstall --edge
cdm browser uninstall --brave
cdm browser uninstall --opera
cdm browser uninstall --vivaldi
```

The selected per-user `org.cdm.browser.json` manifest is removed; Opera and
Chrome share that entry. Existing downloads and the cdm daemon are unaffected. Package
installation never edits a browser profile automatically.

## Troubleshooting

- **Red `!` badge or no confirmation window:** click the extension button to
  read its error title and inspect its background/service-worker console. Make
  sure `cdm_native_host` exists beside `cdm`, and
  the host manifest path and extension ID match the installed extension.
- **Host not found or access denied:** rerun `cdm browser install` with the
  correct browser flag and ID. Restart the browser after registering the host.
- **Popup cannot open:** cdm needs a graphical desktop session and a matching
  `cdm-gui` beside `cdm_native_host`, on `PATH`, or set through
  `CDM_GUI_BINARY`. Run the daemon and browser as the same user and check
  `~/.local/state/cdm/daemon.log`, `native-host.log`, and
  `gui.log` for IPC or download errors.
- **Browser still has a partial file:** the browser may start writing before
  cancellation completes. Remove that partial browser file if it remains;
  cdm's chosen destination is separate.
- **Download fails after confirmation:** the URL may require browser-only
  credentials, a POST body, or a Blob URL. Try the regular browser download
  for that file, or use cdm's normal GUI/CLI for a transferable URL.
- **Firefox extension disappears:** temporary add-ons expire when Firefox
  restarts. Reload it through `about:debugging` or install a signed package.
