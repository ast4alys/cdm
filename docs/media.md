# Media downloads

The Chromium and Firefox extensions detect direct audio and video files and
supported HLS and DASH manifests by default on permitted HTTP(S) pages. During
playback, open the toolbar popup or use **Download with cdm** on the video
player. Choose a file or stream, then confirm in the native popup. Extension
Options also lists recent candidates.

On public YouTube watch pages, cdm discovers available MP4 qualities during
playback. It uses player metadata immediately when available; the fallback
player request is only needed when adaptive metadata is absent. An open picker
refreshes as browser playback supplies authorization, without a quality switch
or page reload. Quality choices keep stable IDs during refresh.

Combined MP4 files use the ordinary HTTP engine. Adaptive video and audio use
cdm's built-in SABR downloader and the browser's bounded, memory-only playback
context; no browser cookies are forwarded. Advertised format IDs can be selected
without first playing that quality. Optional ffmpeg combines the tracks; if it
is missing or fails, cdm retains video and companion audio separately. Available
resolutions and sizes depend on the video. Restarting the daemon or browser can
require a fresh offer. Expired SABR sessions remain unusable, but the picker
keeps non-secret format metadata and requests fresh playback authorization on
demand instead of silently dropping adaptive qualities. Paused playback may
require the user to resume and retry. Live/protected video is unsupported.

On Windows, the daemon can run adaptive YouTube jobs from IPC offers. After a
daemon restart, unfinished transfers that require browser context stay paused until
a fresh offer supplies it. The daemon starts the tracks over and scans the
published output, including any separate audio file, before reporting completion.
Live browser handoff on Windows is a Phase 6 verification item.

Other supported sites use the same in-player control. Direct files show
**Original quality** (including ordinary MP4/WebM byte-range playback). HLS/DASH
keep **Automatic quality** as the default and, when a bounded manifest probe
succeeds, offer video resolution/bitrate choices with codec metadata. DASH also
supports selecting one audio representation. Selection IDs contain only an
ordinal and bandwidth; signed manifest/variant URLs stay in daemon memory.
Stale or reordered selections fail with a refreshable error instead of silently
choosing another track. HLS alternate audio renditions and HLS/DASH subtitle
output are visible only as unsupported metadata and are not offered as working
choices. Unknown size is explicit; the size of a manifest is never presented as
the size of the video. Detection is bounded and heuristic, and does not
guarantee support for every site or browser-playable stream.

The popup shows **Transfer finished / Finishing file…** during local merging,
verification or scanning, instead of presenting that interval as a stalled
network download. Completion is still reported only after that work succeeds.

The former external
site downloader has been removed. Existing
site-tool records remain readable in SQLite, but attempting to resume one
fails with **External site downloads are no longer supported**. Historical IPC
message numbers and database columns remain reserved for upgrade compatibility.

| Format | Implemented path | Limits |
|---|---|---|
| Direct video and combined YouTube MP4 | `src/engine/engine_runner.c` ordinary HTTP engine | Requires a usable direct media URL; protected and blob URLs are unsupported by the ordinary HTTP engine. |
| YouTube adaptive MP4 | `src/engine/youtube_download.c`, SABR parser and transfer helpers | Requires valid playing-browser context; optional ffmpeg for combined output; no live/protected streams. |
| HLS | `src/engine/hls.c`, `hls_parse()` and `hls_run_download()` | Finite VOD with `#EXT-X-ENDLIST`; automatic highest or explicit validated video variant; AES-128 identity keys and whole-file initialization maps. Browser-selected video and companion audio playlists can be combined into MP4 with FFmpeg. No live reload, byte ranges, discontinuities, DRM, or subtitle output. |
| DASH | `src/engine/dash.c`, `dash_parse_selected()` and `dash_run_download()` | Static single-period MPD with inherited BaseURL, SegmentTemplate/SegmentList and finite timelines; automatic highest or explicit validated video/audio representation, first on ties. Selection is mixed into resume identity. No dynamic/live, DRM, SegmentBase, byte ranges, multiple periods, or subtitle output. |

HLS and DASH accept bounded 1 MiB manifests and at most 4096 segments per
track. HLS uses OpenSSL Crypto for AES-128 CBC; DASH parses XML with libxml2
without entity or network loading. Unsupported layouts return errors.

On Linux, HLS keeps private `.hlsparts` assets and `.hlsstate` metadata beside
the reserved destination. DASH uses `.dashparts`. On Windows, both engines use
a private NTFS stage tied to the job and reservation. DASH shares the HLS asset
downloader across platforms and keeps separate resume state for each track.
The resume journal tracks manifest layout, validators and SHA-256 digests.
Missing or changed validators and damaged assets trigger another download.
Browser context lives in memory and is lost on daemon restart.

After a complete HLS transfer, cdm tries a fixed-argument `ffmpeg -c copy`
remux when ffmpeg was found at startup. Missing or failed ffmpeg retains the
native output for a plain HLS download. An explicit HLS MP4 output requires
a successful remux. DASH downloads video and audio separately and tries a
fixed-argument merge; when ffmpeg is unavailable or fails, it keeps both
tracks and persists the companion audio path in `downloads.companion_path`.
On Windows, publication records the paths and identities together in SQLite.
The scheduler reports completion after the configured scanner has accepted
the published outputs.

CDM resolves the optional FFmpeg executable when the daemon starts. To select
a specific installation, add the absolute executable path to `config.toml`.
For example, on Windows:

```toml
[tools]
ffmpeg_path = 'C:\Tools\FFmpeg\bin\ffmpeg.exe'
```

Restart the daemon after changing this setting or its `PATH`. With the setting
omitted or empty, CDM searches the daemon's `PATH`. On Windows it also checks
the per-user WinGet Links directory, which works when the desktop launches CDM
with an older `PATH`. An invalid explicit path makes FFmpeg unavailable.

On Windows, CDM offers to install FFmpeg the first time a YouTube download
needs it and no executable can be found. Choose **Yes** to download a pinned
build from Gyan's FFmpeg releases and continue merging the current download.
CDM verifies the archive and executable before use and stores the tool in its
per-user cache. Choose **No** to remember that choice for future downloads, or
**Cancel** to skip setup for this download. CDM keeps both tracks if setup
fails. To reset the choice, stop the daemon and remove `ffmpeg-consent` from
the state directory reported by `cdm doctor`.

Run `cmake --build build -j` and
`ctest --test-dir build --output-on-failure`. Focused tests include
`test_hls`, `test_hls_download`, `test_dash`, `test_dash_download`,
`test_spawn`, `test_db`, `test_ipc_socket`, `test_browser_extensions`, and
`test_browser_media_selection`.
HTTP fixtures bind to `127.0.0.1`. Installed-browser and real-stream behavior
remain manual release checks; see `docs/RELEASE_CHECKLIST.md`.
