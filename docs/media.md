# Media downloads

The Chromium and Firefox extensions detect direct audio and video files and
supported HLS and DASH manifests by default on permitted HTTP(S) pages. During
playback, open the extension toolbar popup. Choose a file, stream, or supported
quality, then confirm the destination in cdm.

On public YouTube watch pages, cdm discovers available MP4 qualities during
playback. It uses player metadata as soon as it becomes available. It sends a fallback
player request only if adaptive metadata is missing. An open picker
refreshes as browser playback supplies authorization, without a quality switch
or page reload. Quality choices keep stable IDs during refresh.

Combined MP4 files use the ordinary HTTP engine. Adaptive video and audio use
cdm's built-in SABR downloader and the browser's bounded, memory-only playback
context; no browser cookies are forwarded. Advertised format IDs can be selected
without first playing that quality. CDM remuxes the tracks in process. If remuxing
fails, it retains video and companion audio separately. Available
resolutions and sizes depend on the video. Restarting the daemon or browser can
require a fresh offer. Expired SABR sessions remain unusable, but the picker
keeps non-secret format metadata and requests fresh playback authorization on
demand instead of silently dropping adaptive qualities. If playback is paused, you may need to resume it and try again. Live/protected video is unsupported.

On Windows, the daemon can run adaptive YouTube jobs from IPC offers. After a
daemon restart, unfinished transfers that require browser context stay paused until
a fresh offer supplies it. The daemon starts the tracks over and scans the
published output, including any separate audio file, before reporting completion.

## Direct files and segmented streams

Direct audio and video are offered as observed files, including MP4 or WebM
delivered in byte ranges. HLS and DASH keep **Automatic quality** as the
default. When the bounded manifest probe succeeds, the popup offers video
resolution and bitrate choices with codec metadata. The confirmation window
supports selecting one audio representation. Selection IDs contain only an
ordinal and, for video, bandwidth. Catalog choices that have yet to start
are held in memory.
Stale or reordered selections fail with a refreshable error instead of silently
choosing another track. The native remuxer exposes matching HLS alternate audio
and standalone HLS/DASH subtitle renditions for selection. HLS with external
captions and DASH with a selected standalone subtitle use Matroska output. If the video size is unknown, the popup says so. It never uses the manifest size as the video size. Detection is bounded and heuristic, and does not
guarantee support for every site or browser-playable stream.

The popup shows **Transfer finished / Finishing file…** while cdm merges,
verifies, or scans the file locally. It reports completion only after that work succeeds.

| Format | Implemented path | Limits |
|---|---|---|
| Direct video and combined YouTube MP4 | `src/engine/engine_runner.c` ordinary HTTP engine | Requires a usable direct media URL; protected and blob URLs are unsupported by the ordinary HTTP engine. |
| YouTube adaptive MP4 | `src/engine/youtube_download.c`, SABR parser and transfer helpers | Requires valid playing-browser context; in-process stream copy for combined output; no live/protected streams. |
| HLS | `src/engine/hls.c`, `hls_parse()` and `hls_run_download()` | VOD and bounded live or event capture; automatic highest or explicit validated video variant; AES-128 identity keys, initialization maps and explicit or inherited byte ranges. Browser-selected video and companion audio playlists can be combined into MP4. The native remuxer can select alternate audio and WebVTT renditions whose segments share one timestamp translation. Discontinuities join compatible epochs with rebased timestamps. DRM and changing caption timestamp maps are unsupported. |
| DASH | `src/engine/dash.c`, `dash_parse_selected()` and `dash_run_download()` | Static and dynamic MPDs with compatible consecutive periods, inherited BaseURL, SegmentTemplate, SegmentList with byte ranges, self-contained SegmentBase and finite timelines; automatic highest or explicit validated video/audio representation, first on ties. Selection is mixed into resume identity. One standalone WebVTT or SRT rendition can be selected for Matroska output. Dynamic snapshots need an unambiguous numbered or timed segment window. DRM and external SegmentBase initialization/indexes are unsupported. |

HLS and DASH accept bounded 1 MiB manifests and at most 4096 segments per
track. HLS uses OpenSSL Crypto for AES-128 CBC; DASH parses XML with libxml2
without entity or network loading. Unsupported layouts return errors.

On Linux, HLS keeps private `.hlsparts` assets and `.hlsstate` metadata beside
the reserved destination. DASH uses `.dashparts`. On Windows, both engines use
a private NTFS stage tied to the job and reservation. DASH shares the HLS asset
downloader across platforms and keeps separate resume state for each track.
The resume journal tracks manifest layout, validators and SHA-256 digests.
Missing or changed validators and damaged assets trigger another download.
For live capture, CDM follows HLS media sequence numbers and DASH segment
numbers or timeline timestamps. HLS finalizes on `#EXT-X-ENDLIST`. DASH polls
using `minimumUpdatePeriod` and finalizes when the source returns a static
snapshot. If a window advances past a missing segment, CDM publishes the
verified prefix and reports **Partial capture**. DASH stages up to 64 captured
epochs per job. Compatible codecs and track parameters are required at joins.

The daemon accepts replacement manifest requests and matching SABR browser
sessions while a job is active, paused, or failed. It installs active-job
replacements after the worker stops. Replacement URLs and credentials stay in
memory. When only signed query parameters change, saved finite-media segments
can be reused if the origin confirms their strong entity tags and their local
digests still match. A live HLS job restores its locally verified prefix even
when the source has evicted those segments. DASH live epoch cursors and SABR
buffered ranges survive retries and refreshes within the same daemon process.

Browser context lives in memory and is lost on daemon restart. Per-download
speed limits apply to HTTP, HLS, DASH, and YouTube SABR transfers alongside any
configured global throttle.

After a complete HLS transfer, CDM tries to remux the staged output
in process. Plain HLS downloads can retain their original container if remuxing
fails. Explicit MP4 or alternate rendition output requires a successful
remux. DASH can retain both downloaded tracks and persist the companion
audio path in `downloads.companion_path`. On Windows, publication records the
paths and identities together in SQLite. The scheduler reports completion
after the configured scanner has accepted the published outputs.

Run `cmake --build build -j` and
`ctest --test-dir build --output-on-failure`. Focused tests include
`test_hls`, `test_hls_download`, `test_dash`, `test_dash_download`,
`test_spawn`, `test_db`, `test_ipc_socket`, `test_browser_extensions`, and
`test_browser_media_selection`.
HTTP fixtures bind to `127.0.0.1`. Installed-browser checks with real HLS and
DASH streams remain part of [release qualification](RELEASE_CHECKLIST.md).

## Capture and acquisition

The browser combines passive MIME observation with DOM and YouTube player
probes. It records the tab and frame generation at request start and drops
late responses after navigation. Manifest references group child streams
with their parent when the relationship is known.

Browser offers can include a versioned media descriptor with page metadata,
track catalogs and request headers scoped to the offer origin. The native
host validates the descriptor before forwarding the selected transport
using the existing daemon offer contract. The versioned metadata field
carries title and author into native remuxing as fallbacks when the source
container lacks those tags.

DASH and HLS share the segment worker path. Manifest-specified byte ranges
require a matching HTTP 206 and exact Content-Range. A self-contained DASH
SegmentBase downloads the complete asset, preserving embedded index offsets.
Authenticated segmented transfers remain scoped to the manifest origin.

## Native remux dependencies

The Linux and Windows media runtimes link libavformat, libavcodec and
libavutil. Linux discovers the libraries using pkg-config. The Windows
vcpkg manifest includes the shared libraries, and desktop staging follows
their PE imports to collect the runtime DLLs.

The muxer copies compressed packets from local staged files and applies
container-specific reframing where required. Libavformat may decode a
small amount of input during probing to determine codec parameters.
Output packets bypass encoders. HLS and SABR use MP4 for compatible tracks.
HLS subtitles use Matroska, and DASH selects MP4, WebM or Matroska according
to the selected tracks.
