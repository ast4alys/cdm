// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_IPC_PROTOCOL_H
#define PLATFORM_IPC_PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Message types exchanged between CLI / GUI clients and the daemon. */
typedef enum {
  MSG_ADD_DOWNLOAD = 1,
  MSG_PAUSE,
  MSG_RESUME,
  MSG_CANCEL,
  MSG_LIST,
  MSG_STATUS_EVENT,
  MSG_PROGRESS_EVENT,
  MSG_SUBSCRIBE,
  MSG_LIST_ALL,
  MSG_GET_DETAILS,
  MSG_RELOAD_CONFIG,
  MSG_BROWSER_OFFER,
  MSG_BROWSER_GET_OFFER,
  MSG_BROWSER_CONFIRM,
  MSG_BROWSER_DISMISS,
  MSG_BROWSER_SUBSCRIBE_PROGRESS,
  MSG_BROWSER_PROGRESS_EVENT,
  /* Same payload as MSG_ADD_DOWNLOAD; daemon may resolve the provisional
   * URL-derived destination after probing response headers. */
  MSG_ADD_DOWNLOAD_AUTO = 32,
  MSG_STATUS_EVENT_V2 = 33,
  MSG_SUBSCRIBE_V2 = 34,
  MSG_LIST_PAGE = 35,
  MSG_LIST_PAGE_WITH_SIZE = 36,
  MSG_GET_DETAILS_V2 = 37,
  MSG_REFRESH_URL = 40, // uint32 download ID -> uint8 IpcResult
  MSG_HELLO = 41, // v1 header, empty request; uint16_t version response.
  MSG_ADD_DOWNLOAD_V2 = 42,
  MSG_BROWSER_CONFIRM_V2 = 43,
  MSG_REMOVE_DOWNLOAD = 44,
  MSG_QUEUE_LIST = 45,
  MSG_QUEUE_CREATE = 46,
  MSG_QUEUE_UPDATE = 47,
  MSG_QUEUE_DELETE = 48,
  MSG_QUEUE_REORDER = 49,
  MSG_ADD_DOWNLOAD_V3 = 50, // v2 JSON plus auto_directory; v2 response
  MSG_CATEGORY_LIST_V1 = 51,
  MSG_CATEGORY_CREATE_V1 = 52,
  MSG_CATEGORY_UPDATE_V1 = 53,
  MSG_CATEGORY_DELETE_V1 = 54,
  MSG_LIST_PAGE_WITH_CATEGORY_V1 = 55,
  MSG_BROWSER_OFFER_V2 = 56, // JSON request context; legacy raw offer reply
  MSG_BROWSER_CONTEXT_INFO_V1 = 57, // uint32 offer ID -> uint32 presence bits
  MSG_BROWSER_KIND_INFO_V1 = 58, // uint32 offer ID -> uint32 IpcBrowserMediaKind
  MSG_BROWSER_SITE_CAPABILITY_V1 = 59, // retired; uint32 offer ID -> zero
  MSG_BROWSER_CONFIRM_SITE_V1 = 60, // retired; v2 confirm reply is error
  MSG_IMPORT_JSON_V1 = 61, // byte mode (1 merge, 2 replace) + path; uint8 result
  MSG_EXPORT_PAGE_V1 = 62, // page plus size/category/media/context metadata
  MSG_BROWSER_OFFER_FORMAT_V1 = 63, // retired; returns empty offer
  MSG_BROWSER_FORMAT_INFO_V1 = 64, // retired; returns empty metadata
  MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1 = 65, // retired; returns empty offer
  MSG_BROWSER_OFFER_YOUTUBE_V1 = 66, // JSON offer with selected adaptive itag
  MSG_BROWSER_OFFER_YOUTUBE_V2 = 67, // browser SABR session, memory only
  /* Settings are owned by the daemon. Requests and replies are JSON. */
  MSG_CONFIG_GET_V1 = 68, // empty request -> {"ok":true,"version":N,"config":{...}}
  MSG_CONFIG_SET_V1 = 69, // {"base_version":N,"config":{...}} -> same response shape
  MSG_CONFIG_SCHEMA_V1 = 70, // reserved: field metadata for generated UIs
  MSG_CONFIG_CHANGED_V1 = 71, // event: JSON {"version":N,"config":{...}}
  /* Update state is owned by the daemon. Requests/replies are length-prefixed
   * JSON, matching the configuration messages. */
  MSG_UPDATE_STATUS_V1 = 72,    // empty -> JSON status snapshot
  MSG_UPDATE_CHECK_V1 = 73,     // optional {"force":true} -> JSON result
  MSG_UPDATE_DOWNLOAD_V1 = 74,  // start a verified download
  MSG_UPDATE_APPLY_V1 = 75,     // start a verified installation
  MSG_UPDATE_AVAILABLE_V1 = 76, // event: JSON status when a release appears
  /* Browser offer subscriptions use the unchanged raw IpcBrowserOffer payload.
   * Media catalogs and v3 confirmations use bounded JSON envelopes. */
  MSG_BROWSER_OFFER_SUBSCRIBE_V1 = 77, // empty request; raw offer events follow
  MSG_BROWSER_OFFER_EVENT_V1 = 78, // event: raw IpcBrowserOffer, secrets redacted
  MSG_BROWSER_MEDIA_INFO_V1 = 79, // uint32 offer ID -> length-prefixed JSON
  MSG_BROWSER_OFFER_MEDIA_V3 = 80, // JSON offer with optional media selection
  MSG_BROWSER_CONFIRM_MEDIA_V1 = 81, // JSON destination/selection -> IpcAddResponse
  MSG_BROWSER_CONFIRM_AUTO_V1 = 82, // v2 confirmation layout, resolve HTTP filename
  MSG_REPLACE_ADDRESS_V1 = 83, // JSON -> byte result, 4 = mismatch
  MSG_REFRESH_WAIT_V1 = 84, // JSON -> length-prefixed JSON
  MSG_ADD_DOWNLOAD_V4 = 85, // v3 JSON plus optional category_id
  MSG_BROWSER_CONFIRM_CATEGORY_V1 = 86, // JSON destination and category options
  MSG_ASSIGN_CATEGORY_V1 = 87, // uint32_t category followed by download IDs
  MSG_LIST_PAGE_WITH_CATEGORY_V2 = 88, // v1 category records plus length-prefixed failure details
  MSG_SET_SPEED_LIMIT_V1 = 89, // uint32 download ID followed by uint64 bytes/sec
  MSG_QUEUE_LIST_V2 = 90,
  MSG_QUEUE_CREATE_V2 = 91,
  MSG_QUEUE_UPDATE_V2 = 92,
  MSG_ADD_DOWNLOAD_MIRRORS_V1 = 93,
  MSG_MIRROR_ADD_V1 = 94,
  MSG_MIRROR_REMOVE_V1 = 95,
  MSG_MIRROR_LIST_V1 = 96,
  MSG_GET_DETAILS_V3 = 97,
  MSG_MANIFEST_PROBE_V1 = 98, // direct URL + optional selection -> length-prefixed JSON
  MSG_ADD_MANIFEST_V1 = 99, // direct URL, destination, and selection -> IpcAddResponse
  MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1 = 100, // opt-in native host subscription
  MSG_YOUTUBE_CONTEXT_NEEDED_V1 = 101, // event: IpcYoutubeContextChallenge
  MSG_YOUTUBE_CONTEXT_V1 = 102, // JSON reply to a live challenge, memory only
} MsgType;

typedef struct {
  uint32_t download_id;
  uint32_t challenge;
} IpcYoutubeContextChallenge;

#define IPC_MAX_MIRRORS 8

#define IPC_PROTOCOL_VERSION 25
#define IPC_REFRESH_MISMATCH 4 // replacement requires explicit restart
#define IPC_BROWSER_HAS_COOKIE 1u
#define IPC_BROWSER_HAS_USER_AGENT 2u
#define IPC_BROWSER_HAS_REFERER 4u
#define IPC_BROWSER_HAS_EXTRA_HEADERS 8u
#define IPC_BROWSER_HAS_AUTHORIZATION 16u
#define IPC_BROWSER_HAS_ORIGIN 32u
#define IPC_BROWSER_HAS_ACCEPT 64u
typedef struct {
  char id[64]; // retired site format ID; kept for wire compatibility
  char label[128]; // display only; browser supplied
  uint32_t has_audio; // 1 if the selected format includes audio
} IpcBrowserSiteFormatV1;

/* Versioned category record; fixed native ABI, with bounded NUL strings. */
typedef struct {
  uint32_t id;
  char name[128];
  char extensions[512];
  char default_dir[1024];
  int64_t created_at; // Unix seconds
} IpcCategoryV1;

/* Keep the v1 frame header unchanged for legacy clients. Version negotiation
 * uses MSG_HELLO; future versioned payloads use distinct message types. */
typedef struct {
  uint32_t length;
  MsgType type;
} MsgHeader;

/* Validate a complete client request header before reading its payload. */
bool ipc_request_header_valid(const MsgHeader *header);

/* Payload of MSG_STATUS_EVENT_V2. Numeric fields are native-endian, as in v1.
 * This is a separate message so the existing v1 frame stays byte-compatible. */
typedef struct {
  uint32_t download_id;
  uint64_t bytes_received;
  uint64_t total_bytes; // 0 = unknown
  uint64_t speed_bps; // 0 = unknown until scheduler sampling is available
  uint64_t eta_seconds; // UINT64_MAX = unknown
  float progress; // 0..1, -1 = indeterminate
  char status[24];
  char error[256];
} IpcProgressV2;

typedef enum {
  IPC_RESULT_OK = 0,
  IPC_RESULT_NOT_FOUND = 1,
  IPC_RESULT_REJECTED = 2,
  IPC_RESULT_ERROR = 3,
} IpcResult;

#define IPC_MAX_URL_LEN 2048
#define IPC_MAX_PATH_LEN 1024
#define IPC_MAX_FRAME_SIZE 32768
#define IPC_MEDIA_COVER_BASE64_MAX 10924
#define IPC_CATEGORY_MAX 256

/* Offer metadata only; the legacy IpcBrowserOffer wire layout is unchanged. */
typedef enum {
  IPC_BROWSER_MEDIA_NONE = 0,
  IPC_BROWSER_MEDIA_HLS = 1,
  IPC_BROWSER_MEDIA_DASH = 2,
  IPC_BROWSER_MEDIA_VIDEO = 3
} IpcBrowserMediaKind;

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_IPC_PROTOCOL_H */
