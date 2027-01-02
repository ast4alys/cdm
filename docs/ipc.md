# cdm daemon IPC (protocol v25)

The [protocol header](../src/platform/ipc_protocol.h) defines version and
message types. The [socket implementation](../src/platform/ipc_socket.c)
handles framing and dispatch. The daemon accepts up to 16 clients.

Linux uses a per-user Unix stream socket with mode `0600`. The daemon first
checks `CDM_RUNTIME_DIR` and then `XDG_RUNTIME_DIR` for the directory containing
`cdm.sock`, with fallbacks to
`$HOME/.local/share/cdm/ipc.sock` and `/tmp/cdm_<uid>.sock`.
Windows uses a [same-user named pipe](../src/platform/ipc_transport_windows.c).
Run `cdm doctor` to see the resolved endpoint.

## Framing and negotiation

Every **request** and asynchronous **event** begins with the unchanged v1 `MsgHeader`: `uint32_t length` (payload bytes, excluding the header), then `MsgType type` (C enum; four bytes on the supported ABI). The current header is eight bytes.

Integers, `float`, and raw structs use native byte order, size, alignment, and padding; this is a local, same-ABI protocol, not a portable network format. Strings in length-prefixed fields are byte sequences without a wire NUL: `uint32_t length`, then exactly that many bytes. Fixed `char[]` fields in raw structs are NUL-terminated when populated.
The daemon closes the connection if a request payload exceeds `IPC_MAX_FRAME_SIZE = 32768` bytes or has an invalid type or length (`src/platform/ipc_socket.c:397`). **Command replies have no `MsgHeader`.** The message registry gives the reply layout for each command. Events use the same header as requests.

`MSG_HELLO` (41) is a v1-framed empty request. Its unframed reply is native `uint16_t IPC_PROTOCOL_VERSION`, currently **25**. `ipc_client_connect_compatible()` uses a bounded HELLO exchange; if an old daemon closes or fails the exchange, the client reconnects and treats it as v1. A version below 2 uses v1 messages. Clients must check for version 5 before sending queue commands or a nondefault `queue_id` in type 42; older daemons may ignore that JSON key. Existing message payloads must remain byte-compatible; add a new type/versioned payload for new fields, never append fields to an existing wire struct.

## Message registry

| Type | Name | Request payload → unframed reply, or event payload |
| ---: | --- | --- |
| 1 | `MSG_ADD_DOWNLOAD` | Three length-prefixed strings: URL, destination path, options JSON → `uint32_t download_id` (`0` on failure). Explicit destination basename. |
| 2 | `MSG_PAUSE` | `uint32_t download_id` → `uint8_t IpcResult`. |
| 3 | `MSG_RESUME` | `uint32_t download_id` → `uint8_t IpcResult`. |
| 4 | `MSG_CANCEL` | `uint32_t download_id` → `uint8_t IpcResult`. |
| 5 | `MSG_LIST` | Empty → `uint32_t` count of active plus queued downloads. |
| 6 | `MSG_STATUS_EVENT` | Event: `uint32_t download_id`, `float progress` (fraction 0–1), `uint32_t status_len`, then status text bytes. |
| 7 | `MSG_PROGRESS_EVENT` | Reserved/unimplemented; no event is emitted; rejected as a request. |
| 8 | `MSG_SUBSCRIBE` | Empty → no reply; subscribe to type 6 events. |
| 9 | `MSG_LIST_ALL` | Empty → `uint32_t count`, then `count` rows (layout below). Capped at 200; excess rows are silently omitted. |
| 10 | `MSG_GET_DETAILS` | `uint32_t download_id` → `uint8_t found` (0/1), then details if found (layout below). |
| 11 | `MSG_RELOAD_CONFIG` | Empty → `uint8_t IpcResult`. |
| 12 | `MSG_BROWSER_OFFER` | UTF-8 JSON offer → raw `IpcBrowserOffer` (all zero / `offer_id=0` on failure). |
| 13 | `MSG_BROWSER_GET_OFFER` | `uint32_t offer_id` → raw `IpcBrowserOffer` (zero if absent). |
| 14 | `MSG_BROWSER_CONFIRM` | `uint32_t offer_id`, `uint32_t path_len`, `path_len` destination bytes → `uint32_t download_id` (`0` on failure). |
| 15 | `MSG_BROWSER_DISMISS` | `uint32_t offer_id` → `uint8_t IpcResult`. |
| 16 | `MSG_BROWSER_SUBSCRIBE_PROGRESS` | `uint32_t download_id` → initial raw `IpcBrowserProgress` snapshot; later type 17 events for that ID. Unknown ID yields `status="NOT_FOUND"`. |
| 17 | `MSG_BROWSER_PROGRESS_EVENT` | Event: raw `IpcBrowserProgress`. |
| 32 | `MSG_ADD_DOWNLOAD_AUTO` | Same layout and reply as type 1. The daemon may rename an automatically derived destination after probing headers. |
| 33 | `MSG_STATUS_EVENT_V2` | Event: raw `IpcProgressV2`. Sent only to v2 subscribers. |
| 34 | `MSG_SUBSCRIBE_V2` | Empty → no reply; opts this socket into type 33 events. |
| 35 | `MSG_LIST_PAGE` | `uint32_t offset`, `uint32_t limit` → `uint32_t total`, `uint32_t returned`, then `returned` rows in the type 9 row layout. `limit` is capped at 500; `total` is the full database count before paging. |
| 36 | `MSG_LIST_PAGE_WITH_SIZE` | Same request and page header as type 35; each row adds native `uint64_t total_size` (bytes; `0` means unknown) after `float progress`. Used by `cdm cli list` with older paginated daemons. |
| 37 | `MSG_GET_DETAILS_V2` | Type 10 details plus length-prefixed auth user and `uint8_t has_password`; password is never returned. |
| 40 | `MSG_REFRESH_URL` | `uint32_t download_id` → `uint8_t IpcResult`. Available since v9; probe the current URL and persist final URL, size (bytes), ETag, and Last-Modified atomically. |
| 41 | `MSG_HELLO` | Empty → raw `uint16_t` daemon protocol version. |
| 42 | `MSG_ADD_DOWNLOAD_V2` | Type 1 strings, with optional `auto_filename` boolean and `queue_id` JSON integer → raw `IpcAddResponse` (`uint32_t result`, `uint32_t id`). Omit `queue_id` for Default (ID 1). An explicit ID must be positive. |
| 43 | `MSG_BROWSER_CONFIRM_V2` | Type 14 request → raw `IpcAddResponse`. |
| 44 | `MSG_REMOVE_DOWNLOAD` | `uint32_t id`, `uint8_t delete_file` → `uint8_t IpcResult`. As of v24, file deletion moves completed files to the OS Trash or Recycle Bin. A filesystem failure retains the record for retry. Clients requesting Trash must require v24. If the file is already missing, the daemon removes the download record. |
| 45 | `MSG_QUEUE_LIST` | Empty → `uint32_t count`, then `count` 688-byte legacy queue records. `UINT32_MAX` count means database error. |
| 46 | `MSG_QUEUE_CREATE` | Legacy queue record (ID 0) → `uint8_t IpcResult`, `uint32_t new_id` (0 on failure). |
| 47 | `MSG_QUEUE_UPDATE` | Legacy queue record with existing ID → `uint8_t IpcResult`. |
| 48 | `MSG_QUEUE_DELETE` | `uint32_t id` → `uint8_t IpcResult`. Queue 1 is protected. |
| 49 | `MSG_QUEUE_REORDER` | `uint32_t id`, `int32_t priority` → `uint8_t IpcResult`. |
| 50 | `MSG_ADD_DOWNLOAD_V3` | Type 42's three strings and response; options JSON additionally accepts `auto_directory` for category routing. |
| 51 | `MSG_CATEGORY_LIST_V1` | Empty → `uint32_t count`, then that many raw `IpcCategoryV1` records; `UINT32_MAX` means error. At most 256 categories. |
| 52 | `MSG_CATEGORY_CREATE_V1` | Raw `IpcCategoryV1` with ID 0 → `uint8_t IpcResult`, `uint32_t new_id`. |
| 53 | `MSG_CATEGORY_UPDATE_V1` | Raw `IpcCategoryV1` with ID >1 → `uint8_t IpcResult`. |
| 54 | `MSG_CATEGORY_DELETE_V1` | `uint32_t id` (>1) → `uint8_t IpcResult`; assigned downloads move to Default. |
| 55 | `MSG_LIST_PAGE_WITH_CATEGORY_V1` | Type 36 page request/reply, with native `uint32_t category_id` after each row's `uint64_t total_size`. |
| 56 | `MSG_BROWSER_OFFER_V2` | Type 12 JSON plus optional bounded Cookie/User-Agent/Referer context → legacy raw `IpcBrowserOffer`. |
| 57 | `MSG_BROWSER_CONTEXT_INFO_V1` | `uint32_t offer_id` → `uint32_t` presence bits: Cookie=1, User-Agent=2, Referer=4, extra headers=8, Authorization=16, Origin=32, Accept=64. Values are never returned. |
| 58 | `MSG_BROWSER_KIND_INFO_V1` | `uint32_t offer_id` → `uint32_t IpcBrowserMediaKind` (0 none, 1 HLS, 2 DASH, 3 video). |
| 59 | `MSG_BROWSER_SITE_CAPABILITY_V1` | `uint32_t offer_id` → `uint32_t eligible` (0/1); retired; always returns 0. |
| 60 | `MSG_BROWSER_CONFIRM_SITE_V1` | Type 14 confirm request → raw `IpcAddResponse`; retired; always rejects without enqueuing. |
| 61 | `MSG_IMPORT_JSON_V1` | Mode byte (1 merge, 2 replace), then non-NUL path bytes → `uint8_t IpcResult`; accepted frame length is 2–1024 bytes. |
| 62 | `MSG_EXPORT_PAGE_V1` | Type 35 page request/header/rows plus each row's `uint64_t total_size`, then `uint32_t category_id`, `media_kind`, `site_grab`, and `requires_browser_context`. |
| 63 | `MSG_BROWSER_OFFER_FORMAT_V1` | Retired; framed JSON request gets an empty `IpcBrowserOffer` reply. |
| 64 | `MSG_BROWSER_FORMAT_INFO_V1` | Retired; `uint32_t offer_id` gets a zero-filled `IpcBrowserSiteFormatV1`. |
| 65 | `MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1` | Retired; framed JSON request gets an empty `IpcBrowserOffer` reply. |
| 66 | `MSG_BROWSER_OFFER_YOUTUBE_V1` | JSON YouTube offer with a selected adaptive itag → legacy raw `IpcBrowserOffer`. |
| 67 | `MSG_BROWSER_OFFER_YOUTUBE_V2` | JSON YouTube SABR session offer → legacy raw `IpcBrowserOffer`. Session data stays in memory. |
| 68 | `MSG_CONFIG_GET_V1` | Empty → `uint32_t length` then `length` bytes of UTF-8 JSON (`{"ok":true,"version":N,"config":{...}}`). |
| 69 | `MSG_CONFIG_SET_V1` | UTF-8 JSON body `{"base_version":N,"config":{...}}` → same length-prefixed JSON envelope. |
| 70 | `MSG_CONFIG_SCHEMA_V1` | Reserved for schema-driven clients; not handled yet. |
| 71 | `MSG_CONFIG_CHANGED_V1` | Event: JSON `{"ok":true,"version":N,"config":{...}}` sent to subscribed sockets after a successful set or reload. |
| 72 | `MSG_UPDATE_STATUS_V1` | Empty → length-prefixed JSON update status (see below). Read-only; never touches the network. |
| 73 | `MSG_UPDATE_CHECK_V1` | Optional JSON `{"force":true}` → length-prefixed JSON status. The daemon runs the fetch on a worker thread. |
| 74 | `MSG_UPDATE_DOWNLOAD_V1` | Start a verified download. Accepts no payload and replies with a JSON acknowledgement. |
| 75 | `MSG_UPDATE_APPLY_V1` | Start a verified installation. Accepts no payload and replies with a JSON acknowledgement. |
| 76 | `MSG_UPDATE_AVAILABLE_V1` | Event: JSON status sent to subscribers for new versions and final update phases. |
| 77 | `MSG_BROWSER_OFFER_SUBSCRIBE_V1` | Empty request; subsequent type 78 offer-state events on this socket. |
| 78 | `MSG_BROWSER_OFFER_EVENT_V1` | Event: unchanged, redacted raw `IpcBrowserOffer`. |
| 79 | `MSG_BROWSER_MEDIA_INFO_V1` | `uint32_t offer_id` → length-prefixed JSON metadata. Manifest offers receive a bounded catalog. In v21, HTTP file offers may receive a `filename` from Content-Disposition. A worker uses the offer's ephemeral context and excludes it from the reply. |
| 80 | `MSG_BROWSER_OFFER_MEDIA_V3` | Type 56 JSON plus optional `selection:{video,audio,subtitle}` → unchanged raw `IpcBrowserOffer`. HLS/DASH only. |
| 81 | `MSG_BROWSER_CONFIRM_MEDIA_V1` | JSON `{offer_id,dest_path,selection}` → unchanged raw `IpcAddResponse`. The daemon revalidates selection IDs against the current manifest. |
| 82 | `MSG_BROWSER_CONFIRM_AUTO_V1` | Same payload and reply as `MSG_BROWSER_CONFIRM_V2`. For a regular HTTP browser offer, the daemon may resolve the filename from Content-Disposition. |
| 83 | `MSG_REPLACE_ADDRESS_V1` | JSON with `id`, `url`, optional newline-separated `headers`, optional `referrer`, and optional boolean `force` → one byte. Values 0–3 use the existing command results. Value 4 requires explicit restart. |
| 84 | `MSG_REFRESH_WAIT_V1` | JSON with `id` and `action` (`start`, `status`, `cancel`, or `restart`) → length-prefixed JSON with `state`. Starting a two-minute capture also returns `source` and `token`. |
| 85 | `MSG_ADD_DOWNLOAD_V4` | Type 50's request and reply with an optional nonzero `category_id` in options JSON. |
| 86 | `MSG_BROWSER_CONFIRM_CATEGORY_V1` | JSON with `offer_id`, `dest_path`, `media`, `auto_filename`, `auto_directory`, optional `category_id`, and the type 81 `selection` when `media` is true → `IpcAddResponse`. |
| 87 | `MSG_ASSIGN_CATEGORY_V1` | Native `uint32_t category_id` followed by one or more native `uint32_t download_id` values → `uint8_t IpcResult`. Assigns the entire set in one transaction. |
| 88 | `MSG_LIST_PAGE_WITH_CATEGORY_V2` | Type 55's request and reply with a length-prefixed failure reason following each row's category ID. |
| 89 | `MSG_SET_SPEED_LIMIT_V1` | Native-endian download ID (uint32) and bytes per second (uint64). Zero clears the job cap. Returns a one-byte command result after persistence. |
| 90 | `MSG_QUEUE_LIST_V2` | Type 45 with 720-byte queue records. |
| 91 | `MSG_QUEUE_CREATE_V2` | Type 46 with a 720-byte queue record. |
| 92 | `MSG_QUEUE_UPDATE_V2` | Type 47 with a 720-byte queue record. |
| 93 | `MSG_ADD_DOWNLOAD_MIRRORS_V1` | Type 85 request with a JSON `mirrors` array of up to eight HTTP(S) URLs. Same add response as type 42. |
| 94, 95 | `MSG_MIRROR_ADD_V1`, `MSG_MIRROR_REMOVE_V1` | Native uint32 job ID and raw URL bytes to the end of the frame → one byte `IpcResult`. |
| 96 | `MSG_MIRROR_LIST_V1` | Native uint32 job ID → uint32 count, then length-prefixed URL, status and last-error strings for each mirror. Count UINT32_MAX indicates an error. |
| 97 | `MSG_GET_DETAILS_V3` | Type 37 request and reply, followed on success by the type 96 mirror list. |
| 98 | `MSG_MANIFEST_PROBE_V1` | JSON with a direct manifest `url` and optional `selection` and request options → length-prefixed media catalog JSON. |
| 99 | `MSG_ADD_MANIFEST_V1` | JSON with `url`, `dest_path`, optional `selection`, and add options → `IpcAddResponse`. |
| 100 | `MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1` | Empty → byte `IPC_RESULT_OK`, then YouTube context events. Optional extension to v25. |
| 101 | `MSG_YOUTUBE_CONTEXT_NEEDED_V1` | Event with two `uint32_t` values, the download ID and the challenge ID. |
| 102 | `MSG_YOUTUBE_CONTEXT_V1` | JSON with `download_id`, `challenge`, `youtube_sabr_url`, and `youtube_request`. No reply. |

### Direct manifest messages

Types 98 and 99 are additive under the v25 handshake. Clients use a dedicated
command connection because older v25 daemons reject these message types.
Both take a single HTTP(S) URL whose path ends in `.m3u8` or `.mpd`
(case-insensitive). Both accept `cookie`, `referrer`, `extra_headers`, and
the same Basic or nested `negotiated_auth` credentials as type 85.

Type 98 returns the type 79 catalog with `offer_id` and `offer_version` set to
zero. Both messages accept `selection` as an object with `video`, `audio`,
and `subtitle` IDs copied from that catalog. An empty or omitted ID requests
automatic video or default audio selection, or no subtitles. Type 98 checks
any supplied IDs and reports `ready`, `automatic` for a standalone HLS
playlist, `unsupported`, or `error` in `status`. Successful replies include
the requested selection in the existing catalog descriptor format.

Type 99 also accepts type 85's `auto_filename`, `auto_directory`, `queue_id`,
`category_id`, `expected_sha256`, and `speed_limit_bps` fields directly in the
JSON object. The daemon fetches and validates the selected tracks before
reserving a destination. Stale IDs and incompatible combinations return
`REJECTED` with ID zero. A duplicate URL returns `REJECTED` with its existing
ID. The selected track IDs are persisted with the queued media job.

### Update messages (v19)

The daemon applies update policy, fetches the feed, maintains the state file, and notifies clients. Only the daemon contacts the update feed. Types 72–76 use the same `uint32_t length` + UTF-8 JSON reply convention as the configuration messages. The status object is:

```json
{
  "ok": true,
  "checked": true,
  "not_modified": false,
  "available": true,
  "notify": false,
  "managed": true,
  "can_apply": false,
  "phase": "",
  "progress": 0,
  "install_source": "deb",
  "update_command": "sudo apt update && sudo apt upgrade cdm",
  "current_version": "0.3.1-rc1",
  "latest_version": "0.4.0",
  "channel": "stable",
  "mode": "notify",
  "decision": "update",
  "message": "a newer release is available",
  "notes_url": "https://github.com/ast4alys/cdm/releases/tag/v0.4.0",
  "asset_url": "https://github.com/ast4alys/cdm/releases/download/v0.4.0/cdm-0.4.0.deb",
  "error": "",
  "last_check": 1767225600,
  "rollout": 100,
  "kill_switch": false
}
```

`decision` is one of `update`, `up_to_date`, `disabled`, `interval_pending`, `channel_mismatch`, `rollout_pending`, `pinned`, `skipped`, `unsupported`, `killed`, or `invalid`. `killed` pauses a release for every client. `rollout` stages it per installation. `managed` identifies installs that use the advertised `update_command`. `can_apply` indicates that the install source has a compatible signed self-update asset.

An `{"ok":true}` acknowledgement for download or apply means the daemon accepted the request. Poll status for `phase` and `progress` (download percent). Phase values include `checking`, `downloading`, `verifying`, `applying`, `downloaded`, `failed`, and `restarting`. A failed status includes an `error` string. Subscribers receive type 76 for a newly available release and when a download or installation reaches its final phase. On `restarting`, the desktop exits so the helper can reopen it after the update. The daemon checks automatically for recognized installations and reports a concurrent check as `code="busy"`.

### Configuration messages (v18)

The daemon is the only writer of `config.toml`. Clients read with `MSG_CONFIG_GET_V1` and write with `MSG_CONFIG_SET_V1`; both replies are a `uint32_t` byte length followed by that many bytes of JSON, not an `MsgHeader` frame. The envelope is `{"ok":true,"version":N,"config":{...}}` on success and `{"ok":false,"version":N,"code":"...","error":"..."}` on failure.

`config` has the same grouping as the TOML file: `config_version` at the root, then `downloads` (`max_concurrent`, `default_directory`, `max_connections_per_download`, `user_agent`), `retry` (`max_attempts`, `base_delay_sec`, `max_delay_sec`), `throttle` (`max_speed_bytes_per_sec`), `timeouts` (`connect_sec`, `transfer_sec`), `post_actions`, `ui` (`clipboard_monitor`, `theme`), `security` (`scanner_command`, `scanner_args`), `log` (`level`, `categories`, `format`, `max_size_mb`, `max_files`), `update` (`mode`, `channel`, `check_interval_hours`, `base_url`, `pinned_version`), and `proxy` (`mode`, `url`, `username`, `has_password`). `config_version` is the on-disk schema version; it is not the runtime `version` used for optimistic concurrency. The proxy password is never returned; `has_password` reports whether one is stored. A set request may include `proxy.password` to replace it, and omitting the field preserves the stored value.

`base_version` must equal the daemon's current `version`; a mismatch returns `code="version_conflict"` so two clients cannot overwrite each other silently. Missing groups or fields keep their current values. Successful sets are written through a same-directory temporary file, fsynced, renamed, and then published to daemon threads under one lock. `MSG_RELOAD_CONFIG` re-reads the file and also emits `MSG_CONFIG_CHANGED_V1` to subscribed sockets.

### Named queues

The legacy queue record is the prefix of `Queue` before `rules`. `Queue` is defined in `src/core/download_record.h`: `uint32_t id`, NUL-terminated `name[128]`, `int priority` (IPC accepts 0–1000), `int max_concurrent` (0 = unlimited, otherwise 1–64), `schedule_start[6]` and `schedule_stop[6]` (`HH:MM` or empty), `post_action[16]`, `post_action_arg[512]`, and `int64_t created_at` (Unix seconds). Types 45–49 require protocol v5. List order is priority descending, then creation time and ID ascending. Each successful mutation emits type 6 (or paired type 33/type 6 for v2 subscribers) with download ID 0 and status `QUEUES_CHANGED`. A named queue deletion reassigns live downloads to default queue 1; persisted references become NULL and restore maps them to 1. `queue_id` is a JSON option in types 42, 50, and 85; an invalid/nonexistent queue returns `REJECTED` without adding a download.

Mirror support uses dedicated request types under the v25 handshake. A daemon that predates these types rejects their frames. The CLI sends type 93 only for an add with mirrors.

Use `cdm cli add URL [dest_dir] --mirror URL [--mirror URL ...]`. Inspect or change the saved sources with `cdm cli mirror list ID`, `cdm cli mirror add ID URL`, and `cdm cli mirror remove ID URL`. Each transfer takes a snapshot when it starts. Changes during an active transfer apply on its next start or resume. A rejected or failed mirror can be removed and added again.

Without a trusted digest, matching range length and a strong ETag (or matching conservative Last-Modified dates) establish operator-trusted equivalence. Independent origins can return identical validators for different bytes. With `--sha256 HEX`, mirrors may use different validators from the primary. Each mirror must serve the same total length with HTTP 206 and keep its own probe validators stable. The daemon verifies the assembled temporary file before publishing. A digest mismatch after mirror use disables secondary sources and triggers one fresh primary-only transfer.

Protocol 25 adds queue list (90), create (91), and update (92). They use the
same request and response framing as 45–47. Their 720-byte queue record holds
the original 688-byte row followed by a one-byte Mon–Sun bitmask (zero means
every day), a one-byte keep-awake flag, an 11-byte NUL-terminated local date,
three reserved bytes, and two native `int64_t` hourly and daily byte caps. Zero
disables a cap. Updating through type 47 preserves the extended rules. Types 48
and 49 are shared by both versions.

Schedules use local time, and an overnight window belongs to its start day.
The scheduler can inhibit sleep while the queue is transferring and pauses work
when a rolling hourly or daily cap is reached. The daemon checks
`post_actions.allow_*` before accepting `sleep`, `shutdown`, or `command`;
`command` takes its argument from `post_action_arg`. Empty or `none` disables
the completion action.

### Categories and history

`IpcCategoryV1` in `src/platform/ipc_protocol.h` has native `uint32_t id`, NUL-terminated `name[128]`, `extensions[512]`, `default_dir[1024]`, and `int64_t created_at` (Unix seconds). Use v23 for explicit category assignment on add/confirm (85–86), bulk assignment (87), and the extended history rows (88). JSON import is daemon-owned and writes the local SQLite history transactionally; ordinary JSON export is performed by the client using type 62 pages plus local settings.

`IpcResult`: `OK=0`, `NOT_FOUND=1`, `REJECTED=2`, `ERROR=3` (`src/platform/ipc_protocol.h`). `MSG_LIST_ALL` and `MSG_LIST_PAGE` rows are **field-by-field**, not raw `DownloadListRecord`: `uint32_t id`, length-prefixed `url`, `dest_path`, `status`, and `float progress` (0–1). Type 36 uses that row layout plus `uint64_t total_size` at the end. `IPC_LIST_ALL_MAX=200` and `IPC_LIST_PAGE_MAX=500` are defined in `src/platform/ipc_socket.h`; listing uses database order, currently newest first (`src/platform/ipc_socket.c`, `src/persistence/db.c`). Old v2 daemons do not know types 35/36 and close the socket when sent one; reconnect and use type 9 when talking to such a daemon. The CLI uses type 88 from v23 to report persisted failure details and falls back to type 36 on earlier supported daemons. Type 88 adds the SQLite `last_error` string after `category_id`. An empty string means the row has no stored reason. Type 33 can also report the current error in a progress event. Types 55 and 88 can report `Address expired` as the status of a live job that needs a replacement URL.

### Download options and batch add

`MSG_GET_DETAILS` success data is length-prefixed `cookie`, `referrer`, `extra_headers`, `expected_sha256` strings, followed by `uint64_t speed_limit_bps` (bytes/second). The historical `expected_sha256` key accepts 32, 40, 64, or 128 hexadecimal digits in v24 (MD5, SHA-1, SHA-256, or SHA-512 respectively). Add options JSON accepts those same keys; `extra_headers` is newline-delimited. Malformed JSON is ignored rather than rejecting the download (`src/platform/ipc_socket.c`). URL capacity is 2048 bytes including NUL, and destination capacity is 1024
including NUL. Add requests accept up to 8191 bytes of options JSON. Type 89 uses a 12-byte payload with no padding. It persists the
cap and applies it to the job's transfers. The per-job cap and global throttle
are both enforced when enabled. The daemon accepts caps up to `INT64_MAX` for type 89.

Basic origin authentication uses top-level `auth_user` and `auth_password`
strings (up to 127 and 255 bytes respectively). For challenge-based origin
authentication, use the same keys inside a `negotiated_auth` object. An empty
object enables the platform's default credentials where supported. Negotiated
methods include Digest and, when supported by libcurl, NTLM and Negotiate.
Older daemons ignore the object. For origin credentials, type 37 returns the username and a
password-presence byte. Browser-captured Authorization
uses the separate ephemeral offer context.

Batch Add is client-side. The desktop expands and validates URLs before issuing
one normal add request per selected item (type 50 by default or type 85 with an explicit category).
The CLI reads one URL per line with `cdm cli add --file`. Individual replies
report each job's outcome, and earlier successful adds survive a later failure.
The browser sends `batch_add` to the native host to open desktop review.
This native messaging command carries URLs and optional display hints.

## Event structs and subscriptions

`IpcProgressV2` (raw payload of type 33, defined in the protocol header):

| Field | Type | Meaning |
| --- | --- | --- |
| `download_id` | `uint32_t` | Download identifier. |
| `bytes_received` | `uint64_t` | Completed bytes. |
| `total_bytes` | `uint64_t` | Expected bytes; `0` means unknown. |
| `speed_bps` | `uint64_t` | Daemon-sampled transfer bytes/second; `0` means not yet known. |
| `eta_seconds` | `uint64_t` | Estimated remaining seconds; `UINT64_MAX` means unknown. |
| `progress` | `float` | Fraction 0–1; `-1` means indeterminate. |
| `status` | `char[24]` | NUL-terminated scheduler status text. |
| `error` | `char[256]` | NUL-terminated error text, empty if none. |

`IpcBrowserProgress` (`src/platform/ipc_socket.h:40`; initial reply and raw payload of type 17) contains `uint32_t download_id`, `uint64_t bytes_received` (bytes), `uint64_t total_bytes` (bytes; 0 unknown), `float progress` (fraction 0–1), `char status[24]` (NUL-terminated canonical state such as `ACTIVE`), `char error[256]` (NUL-terminated), and `char dest_path[1024]` (NUL-terminated). This legacy struct has no speed or ETA.

A general type 34 subscriber gets **type 33 then type 6** on each status broadcast; a type 8 subscriber gets only type 6. A browser-specific socket first sends type 16 and consumes its unframed snapshot; it can then send type 34 on the **same socket** to get **type 33 then type 17** for that download. Without type 34 it gets only type 17. Browser-specific v2 subscription does not subscribe to all downloads. Consumers must read or skip both frames in a paired broadcast to keep the stream aligned. Slow or partially written nonblocking event sockets are removed (`src/platform/ipc_socket.c:680`, `:805`, `:1468`).

## Browser offer struct

### Browser context extension (protocol v8)

Type 56 (`MSG_BROWSER_OFFER_V2`) accepts the type 12 JSON keys and optional
context fields `cookie`, `user_agent`, `referer`, `origin`, `accept`, and
`authorization`. Cookie, User-Agent, and Referer are limited to 4096, 256,
and 2048 bytes respectively. The three extra headers share a 4095-byte limit
including their names and separators. Header values reject NUL, CR, LF,
and invalid UTF-8. The total request is capped
at `IPC_MAX_FRAME_SIZE` (32768 bytes). The reply uses the existing
`IpcBrowserOffer` layout and excludes the captured Referer.
Type 57 (`MSG_BROWSER_CONTEXT_INFO_V1`) takes a native `uint32_t offer_id`
and replies with native `uint32_t` presence bits (Cookie=1, User-Agent=2,
Referer=4, extra headers=8, Authorization=16, Origin=32, Accept=64, zero if
absent or cleared). Types 56 and 57 were introduced in v8 and require negotiation.

The daemon owns pending context in memory. Confirmation transfers it to the
download's request options. Dismissal, expiration, confirmation, or daemon
shutdown clears the pending copy. A download can retain context across a pause
or retry in the same daemon process. SQLite stores only the
`requires_browser_context` marker for these captured fields. After restart,
resuming a marked download requires a fresh confirmed offer for the same URL.
Regular HTTP transfers keep captured headers within the offered origin
(scheme, host, and port). A cross-origin redirect discards the browser
context for all following requests in that chain. Completion, cancellation,
deletion, and terminal errors clear the download's in-memory context.

Type 12 JSON accepts `request_id` (required string, max 127 bytes), `url` (required HTTP(S) string, max 2047), `filename` (optional string, max 511), `mime` (optional string, max 127), `referrer` (optional string, max 2047), and `total_bytes` (optional nonnegative JSON number up to 2^53−1, bytes). The raw `IpcBrowserOffer` reply (`src/platform/ipc_socket.h:28`) has `uint32_t offer_id` (`0` means absent/failure), `uint32_t download_id` (`0` until confirmed), `uint64_t total_bytes` (bytes; `0` unknown), `IpcBrowserOfferState state` (`WAITING=0`, `CONFIRMED=1`, `DISMISSED=2`), and NUL-terminated arrays `request_id[128]`, `url[2048]`, `filename[512]`, `mime[128]`, `referrer[2048]`. Offers are held in 64 in-memory slots for 600 seconds; the same `request_id`/URL retrieves the same offer. Confirming a waiting offer queues once; repeat confirm returns its download ID. Dismiss is idempotent for a dismissed offer (`src/platform/ipc_socket.c:34`, `src/platform/ipc_socket.c:242`, `src/platform/ipc_socket.c:571`).

The socket carries sensitive options and `MSG_GET_DETAILS` can return plaintext cookies and headers. Only connect trusted same-user processes; the protocol has no additional peer authentication or encryption. Raw structs and enum widths must match between client and daemon builds.

The native host accepts `suggested_filename` from the extension and carries it
in the existing offer filename field. The first transfer response resolves an
automatic destination and the browser progress event includes its path.

## Download address recovery

The desktop and failed Offer window use type 83 to verify a replacement URL
and queue the same HTTP download ID for resume. A mismatch returns 4. A second
request with `force:true` explicitly discards previous progress and restarts
the download from the replacement.

Type 84 arms a single browser capture for up to two minutes. A successful
`start` returns a source page and a request-ID prefix as `token`. The native
offer uses that prefix to associate the captured URL and session with the
existing download. Clients poll `status` for `waiting`, `resumed`, `mismatch`,
`failed`, or `expired`. `cancel` ends an active capture with state `canceled`.
`restart` uses the held replacement after a mismatch.

The legacy v9 type 40 uses stored request options, without holding the queue mutex during
HTTP probing. Only an unchanged, non-ACTIVE snapshot may commit. A missing
in-memory entry yields `NOT_FOUND`. Missing browser context, concurrent changes,
or size/validator changes with existing resume chunks yield `REJECTED`. Probe or
persistence failure yields ERROR and leaves the record unchanged. Partial
resources with changed validators must be re-downloaded. Refresh leaves status,
chunks, destination, and file contents unchanged; resume remains explicit.
Legacy probes with browser context stop at redirects. The IPC handler runs those probes synchronously with curl timeouts.

For HLS and DASH, message 83 installs a memory-only replacement manifest URL
and request headers. An accepted replacement resumes a paused or failed job
or is installed after an active worker yields. An armed capture through
message 84 can also accept the existing SABR browser offer for the same video
and selected format. Media refresh preserves the checkpoint and does not use
the HTTP restart-on-validator-mismatch option.
