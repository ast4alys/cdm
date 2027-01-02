// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "../platform/ipc_socket.h"
#include "../platform/file_io.h"
#include "../platform/spawn.h"
#include "../platform/thread.h"
#include "../utils/config.h"
#include "../utils/i18n.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "../vendor/cJSON.h"
#include "cdm_version.h"

#include <errno.h>
#include <ctype.h>
#include <curl/curl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "../platform/native_host_io_windows.h"
#define strcasecmp _stricmp
#else
#include <strings.h>
#include <sys/select.h>
#include <unistd.h>
#endif

#define NATIVE_MAX_MESSAGE (1024 * 1024)
#define HOST_MAX_OFFERS 64
#define HOST_MAX_EXCLUSIONS 64
#define HOST_BATCH_MAX_URLS 500
#define HOST_BATCH_MAX_BYTES (512 * 1024)

/* Native host stdin/event loop is the sole owner of the exclusion policy. */
static char g_excluded_sites[HOST_MAX_EXCLUSIONS][256];
static size_t g_excluded_count;

typedef struct {
  char media_title[385], media_author[257];
  char cover_base64[IPC_MEDIA_COVER_BASE64_MAX + 1];
  char cookie[4097];
  char user_agent[257];
  char referer[2049];
  char origin[2049];
  char accept[1025];
  char authorization[4097];
  char media_video[32];
  char media_audio[16];
  char media_subtitle[16];
  char hls_audio_url[2048];
  char youtube_sabr_url[2048];
  char youtube_request_b64[22000];
  uint32_t youtube_height;
} HostRequestContext;

typedef struct {
  IpcBrowserOffer offer;
  IpcBrowserOfferState reported_state;
  uint64_t reported_bytes;
  char reported_status[24];
  bool youtube_session;
  uint32_t youtube_challenge;
} HostOffer;

static HostOffer g_offers[HOST_MAX_OFFERS];

static IpcConnection g_event_daemon = IPC_INVALID_CONNECTION;
static bool g_events_enabled;
static bool g_youtube_context_enabled;
static uint16_t g_event_daemon_version;
static time_t g_event_retry_at;
static unsigned char g_event_bytes[65536];
static size_t g_event_used;
static void drop_event_daemon(void);

#ifdef _WIN32
static bool sibling_executable(const char *name, char *out, size_t capacity) {
  char sibling[1024];
  get_self_exe_path(sibling, sizeof(sibling));
  const char *base = path_last_component(sibling);
  if (base == sibling || strcasecmp(base, "cdm_native_host.exe") != 0)
    return false;
  size_t prefix = (size_t)(base - sibling);
  if (strlen(name) >= sizeof(sibling) - prefix)
    return false;
  strcpy(sibling + prefix, name);
  return spawn_find_in_path(sibling, out, capacity);
}
#endif

static bool cdm_executable(char *out, size_t capacity) {
#ifdef _WIN32
  return sibling_executable("cdm.exe", out, capacity);
#else
  get_self_exe_path(out, capacity);
  char *base = strrchr(out, '/');
  base = base ? base + 1 : out;
  if (strcmp(base, "cdm_native_host") != 0)
    return false;
  strcpy(base, "cdm");
  return access(out, X_OK) == 0;
#endif
}

static bool rust_gui_executable(char *out, size_t capacity) {
#ifdef _WIN32
  return spawn_find_gui(out, capacity) &&
         spawn_query_ipc_protocol(out, 1500) == IPC_PROTOCOL_VERSION;
#else
  const char *override = getenv("CDM_GUI_BINARY");
  if (override && *override) {
    return override[0] == '/' && strlen(override) < capacity &&
           spawn_query_ipc_protocol(override, 1500) == IPC_PROTOCOL_VERSION &&
           snprintf(out, capacity, "%s", override) >= 0;
  }
  get_self_exe_path(out, capacity);
  char *base = strrchr(out, '/');
  base = base ? base + 1 : out;
  if (strcmp(base, "cdm_native_host") == 0) {
    strcpy(base, "cdm-gui");
    if (access(out, X_OK) == 0 &&
        spawn_query_ipc_protocol(out, 1500) == IPC_PROTOCOL_VERSION)
      return true;
  }
  return spawn_find_in_path("cdm-gui", out, capacity) &&
         spawn_query_ipc_protocol(out, 1500) == IPC_PROTOCOL_VERSION;
#endif
}

static bool start_daemon(void) {
  char executable[1024];
  return cdm_executable(executable, sizeof(executable)) &&
         spawn_daemon_detached(executable) == 0;
}

static bool ensure_daemon_running(void) {
  if (ipc_server_is_running())
    return true;
  if (!start_daemon())
    return false;
  int64_t deadline = dm_monotonic_ms() + 5000;
  do {
    if (ipc_server_is_running())
      return true;
    dm_thread_sleep_ms(100);
  } while (dm_monotonic_ms() < deadline);
  return false;
}

static bool native_send(cJSON *message) {
  char *json = cJSON_PrintUnformatted(message);
  if (!json)
    return false;
  size_t length = strlen(json);
  uint32_t wire_length = (uint32_t)length;
  bool ok = length <= NATIVE_MAX_MESSAGE &&
            fwrite(&wire_length, sizeof(wire_length), 1, stdout) == 1 &&
            fwrite(json, 1, length, stdout) == length && fflush(stdout) == 0;
  cJSON_free(json);
  return ok;
}

static void clear_bytes(void *data, size_t length) {
  volatile unsigned char *bytes = data;
  for (size_t i = 0; i < length; i++) bytes[i] = 0;
}

static void discard_native_frame(char *json) {
  clear_bytes(json, strlen(json));
  free(json);
}

/* Returns 1 for a frame, 0 for EOF, and -1 for a malformed frame. */
static int native_read(char **out) {
  uint32_t length = 0;
  size_t prefix = fread(&length, 1, sizeof(length), stdin);
  if (prefix != sizeof(length))
    return prefix == 0 && feof(stdin) ? 0 : -1;
  if (length == 0 || length > NATIVE_MAX_MESSAGE)
    return -1;
  char *json = malloc((size_t)length + 1);
  if (!json)
    return -1;
  if (fread(json, 1, length, stdin) != length || memchr(json, '\0', length)) {
    clear_bytes(json, length);
    free(json);
    return -1;
  }
  json[length] = '\0';
  *out = json;
  return 1;
}

static bool copy_field(const cJSON *root, const char *name, char *out,
                       size_t capacity, bool required) {
  const cJSON *field = cJSON_GetObjectItemCaseSensitive(root, name);
  if (!field && !required) {
    out[0] = '\0';
    return true;
  }
  if (!cJSON_IsString(field) || !field->valuestring ||
      (required && !field->valuestring[0]) ||
      strlen(field->valuestring) >= capacity)
    return false;
  strcpy(out, field->valuestring);
  return true;
}

static bool valid_utf8(const unsigned char *p) {
  while (*p) {
    if (*p < 0x80) p++;
    else if (*p >= 0xC2 && *p <= 0xDF &&
             p[1] >= 0x80 && p[1] <= 0xBF) p += 2;
    else if (*p >= 0xE0 && *p <= 0xEF && p[1] && p[2] &&
             p[1] >= (*p == 0xE0 ? 0xA0 : 0x80) &&
             p[1] <= (*p == 0xED ? 0x9F : 0xBF) &&
             p[2] >= 0x80 && p[2] <= 0xBF) p += 3;
    else if (*p >= 0xF0 && *p <= 0xF4 && p[1] && p[2] && p[3] &&
             p[1] >= (*p == 0xF0 ? 0x90 : 0x80) &&
             p[1] <= (*p == 0xF4 ? 0x8F : 0xBF) &&
             p[2] >= 0x80 && p[2] <= 0xBF &&
             p[3] >= 0x80 && p[3] <= 0xBF) p += 4;
    else return false;
  }
  return true;
}

static bool copy_context_field(const cJSON *root, const char *key, char *out,
                               size_t capacity) {
  const cJSON *field = cJSON_GetObjectItemCaseSensitive(root, key);
  if (!field) {
    out[0] = '\0';
    return true;
  }
  if (!cJSON_IsString(field) || !field->valuestring ||
      strlen(field->valuestring) >= capacity ||
      strchr(field->valuestring, '\r') || strchr(field->valuestring, '\n') ||
      !valid_utf8((const unsigned char *)field->valuestring))
    return false;
  for (const unsigned char *p = (const unsigned char *)field->valuestring;
       *p; p++)
    if (*p < 0x20 || *p == 0x7f) return false;
  strcpy(out, field->valuestring);
  return true;
}

static bool media_selection_id(const char *value, char kind, bool video) {
  if (!value || value[0] != kind) return false;
  const unsigned char *p = (const unsigned char *)value + 1;
  const unsigned char *digits = p;
  while (*p >= '0' && *p <= '9') {
    if (p - digits >= 4) return false;
    p++;
  }
  if (p == digits) return false;
  if (video) {
    if (*p++ != '.') return false;
    digits = p;
    while (*p >= '0' && *p <= '9') {
      if (p - digits >= 20) return false;
      p++;
    }
    if (p == digits) return false;
  }
  return *p == '\0';
}

static bool parse_media_selection(const cJSON *root,
                                  HostRequestContext *context) {
  const cJSON *selection = cJSON_GetObjectItemCaseSensitive(root, "selection");
  if (!selection) return true;
  if (!cJSON_IsObject(selection)) return false;
  unsigned int seen = 0;
  for (const cJSON *field = selection->child; field; field = field->next) {
    int index = field->string && strcmp(field->string, "video") == 0 ? 0 :
                field->string && strcmp(field->string, "audio") == 0 ? 1 :
                field->string && strcmp(field->string, "subtitle") == 0 ? 2 : -1;
    if (index < 0 || (seen & (1u << index))) return false;
    seen |= 1u << index;
  }
  if (!copy_context_field(selection, "video", context->media_video,
                          sizeof(context->media_video)) ||
      !copy_context_field(selection, "audio", context->media_audio,
                          sizeof(context->media_audio)) ||
      !copy_context_field(selection, "subtitle", context->media_subtitle,
                          sizeof(context->media_subtitle)))
    return false;
  return (!context->media_video[0] ||
          media_selection_id(context->media_video, 'v', true)) &&
         (!context->media_audio[0] ||
          media_selection_id(context->media_audio, 'a', false)) &&
         (!context->media_subtitle[0] ||
          media_selection_id(context->media_subtitle, 's', false));
}

static bool descriptor_number(const cJSON *root, const char *key, double max) {
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
  return !value || (cJSON_IsNumber(value) && value->valuedouble >= 0 &&
                    value->valuedouble <= max);
}

static bool descriptor_url(const cJSON *root, const char *key) {
  char url[2048];
  if (!copy_context_field(root, key, url, sizeof(url)))
    return false;
  if (!url[0])
    return true;
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
    return false;
  CURLU *parsed = curl_url();
  bool result = parsed && curl_url_set(parsed, CURLUPART_URL, url,
                                       CURLU_DISALLOW_USER) == CURLUE_OK;
  curl_url_cleanup(parsed);
  return result;
}

static bool descriptor_tracks(const cJSON *descriptor, const char *name, int max) {
  const cJSON *tracks = cJSON_GetObjectItemCaseSensitive(descriptor, name);
  if (!cJSON_IsArray(tracks) || cJSON_GetArraySize(tracks) > max)
    return false;
  const cJSON *track;
  cJSON_ArrayForEach(track, tracks) {
    char text[257], transport[5];
    if (!cJSON_IsObject(track) ||
        !copy_context_field(track, "transport", transport, sizeof(transport)) ||
        (strcmp(transport, "http") && strcmp(transport, "hls") &&
         strcmp(transport, "dash") && strcmp(transport, "sabr")) ||
        !copy_context_field(track, "id", text, 64) ||
        !copy_context_field(track, "codec", text, sizeof(text)) ||
        !copy_context_field(track, "language", text, 33) ||
        !copy_context_field(track, "label", text, 129) ||
        !descriptor_url(track, "url") ||
        !descriptor_number(track, "width", 65536) ||
        !descriptor_number(track, "height", 65536) ||
        !descriptor_number(track, "fps", 1000) ||
        !descriptor_number(track, "bitrate", 9007199254740991.0))
      return false;
    const cJSON *initialization = cJSON_GetObjectItemCaseSensitive(track, "initialization");
    if (initialization && (!cJSON_IsObject(initialization) ||
        !descriptor_url(initialization, "url") ||
        !descriptor_number(initialization, "start", 9007199254740991.0) ||
        !descriptor_number(initialization, "length", 9007199254740991.0)))
      return false;
  }
  return true;
}

static bool descriptor_scope(const char *url, const char *scope) {
  CURLU *parsed = curl_url();
  char *scheme = NULL, *host = NULL, *port = NULL;
  bool valid = parsed &&
      curl_url_set(parsed, CURLUPART_URL, url, CURLU_DISALLOW_USER) == CURLUE_OK &&
      curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
      curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK;
  if (valid) {
    CURLUcode status = curl_url_get(parsed, CURLUPART_PORT, &port, CURLU_NO_DEFAULT_PORT);
    valid = status == CURLUE_OK || status == CURLUE_NO_PORT;
  }
  char expected[2048];
  if (valid) {
    int n = snprintf(expected, sizeof(expected), "%s://%s%s%s", scheme, host,
                     port ? ":" : "", port ? port : "");
    valid = n > 0 && (size_t)n < sizeof(expected) && strcasecmp(expected, scope) == 0;
  }
  curl_free(scheme);
  curl_free(host);
  curl_free(port);
  curl_url_cleanup(parsed);
  return valid;
}

static const cJSON *descriptor_headers(const cJSON *root, const cJSON *descriptor) {
  char value[2048];
  const cJSON *version = cJSON_GetObjectItemCaseSensitive(descriptor, "version");
  const cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
  const cJSON *headers = cJSON_GetObjectItemCaseSensitive(descriptor, "request_headers");
  if (!cJSON_IsObject(descriptor) || !cJSON_IsNumber(version) ||
      version->valuedouble != 1 || !cJSON_IsString(url) ||
      !cJSON_IsObject(headers) ||
      !copy_context_field(headers, "scope_origin", value, sizeof(value)) ||
      !descriptor_scope(url->valuestring, value) ||
      !descriptor_url(descriptor, "page_url") || !descriptor_url(descriptor, "thumbnail_url") ||
      !copy_context_field(descriptor, "title", value, 385) ||
      !copy_context_field(descriptor, "author", value, 257) ||
      !descriptor_number(descriptor, "duration", 9007199254740991.0) ||
      !descriptor_tracks(descriptor, "video_tracks", 32) ||
      !descriptor_tracks(descriptor, "audio_tracks", 16) ||
      !descriptor_tracks(descriptor, "subtitle_tracks", 16))
    return NULL;
  return headers;
}

static bool parse_offer(const cJSON *root, IpcBrowserOffer *offer,
                        HostRequestContext *context, uint32_t *media_kind,
                        uint32_t *youtube_itag) {
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  if (!cJSON_IsString(type)) return false;
  *media_kind = IPC_BROWSER_MEDIA_NONE;
  *youtube_itag = 0;
  const cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
  if (strcmp(type->valuestring, "media_offer") == 0) {
    if (!cJSON_IsString(kind)) return false;
    if (strcmp(kind->valuestring, "hls") == 0) *media_kind = IPC_BROWSER_MEDIA_HLS;
    else if (strcmp(kind->valuestring, "dash") == 0) *media_kind = IPC_BROWSER_MEDIA_DASH;
    else if (strcmp(kind->valuestring, "video") == 0) *media_kind = IPC_BROWSER_MEDIA_VIDEO;
    else return false;
  } else if (strcmp(type->valuestring, "download_offer") != 0 || kind) {
    return false;
  }
  const cJSON *descriptor = cJSON_GetObjectItemCaseSensitive(root, "media_descriptor");
  const cJSON *headers = descriptor ? descriptor_headers(root, descriptor) : root;
  if (!headers || (descriptor && *media_kind == IPC_BROWSER_MEDIA_NONE))
    return false;
  memset(offer, 0, sizeof(*offer));
  memset(context, 0, sizeof(*context));
  const char *name_key = cJSON_GetObjectItemCaseSensitive(root, "suggested_filename")
                             ? "suggested_filename" : "filename";
  if (!copy_field(root, "request_id", offer->request_id,
                  sizeof(offer->request_id), true) ||
      !copy_field(root, "url", offer->url, sizeof(offer->url), true) ||
      !copy_field(root, name_key, offer->filename,
                  sizeof(offer->filename), false) ||
      !copy_field(root, "mime", offer->mime, sizeof(offer->mime), false) ||
      !copy_field(root, "referrer", offer->referrer,
                  sizeof(offer->referrer), false) ||
      !copy_context_field(headers, "cookie", context->cookie,
                          sizeof(context->cookie)) ||
      !copy_context_field(headers, "user_agent", context->user_agent,
                          sizeof(context->user_agent)) ||
      !copy_context_field(headers, "referer", context->referer,
                          sizeof(context->referer)) ||
      !copy_context_field(headers, "origin", context->origin,
                          sizeof(context->origin)) ||
      !copy_context_field(headers, "accept", context->accept,
                          sizeof(context->accept)) ||
      !copy_context_field(headers, "authorization", context->authorization,
                          sizeof(context->authorization)) ||
      !parse_media_selection(root, context) ||
      !copy_context_field(root, "hls_audio_url", context->hls_audio_url,
                          sizeof(context->hls_audio_url)) ||
      !copy_context_field(root, "youtube_sabr_url", context->youtube_sabr_url,
                          sizeof(context->youtube_sabr_url)) ||
      !copy_context_field(root, "youtube_request", context->youtube_request_b64,
                          sizeof(context->youtube_request_b64)))
    return false;
  if (descriptor &&
      (!copy_context_field(descriptor, "title", context->media_title, sizeof(context->media_title)) ||
       !copy_context_field(descriptor, "author", context->media_author, sizeof(context->media_author)) ||
       !copy_context_field(descriptor, "cover_base64", context->cover_base64, sizeof(context->cover_base64))))
    return false;
  if (cJSON_GetObjectItemCaseSensitive(root, "site_format_id") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_format_label") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_format_has_audio") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_public_consent"))
    return false;
  const cJSON *youtube = cJSON_GetObjectItemCaseSensitive(root, "youtube_itag");
  if (youtube) {
    if (!cJSON_IsNumber(youtube) || youtube->valuedouble < 1 ||
        youtube->valuedouble > 100000 ||
        youtube->valuedouble != (double)(uint32_t)youtube->valuedouble ||
        *media_kind != IPC_BROWSER_MEDIA_VIDEO ||
        strncmp(offer->url, "https://www.youtube.com/watch?v=", 32) != 0)
      return false;
    *youtube_itag = (uint32_t)youtube->valuedouble;
  }
  const cJSON *height = cJSON_GetObjectItemCaseSensitive(root,
                                                         "youtube_height");
  if (height) {
    if (!cJSON_IsNumber(height) || height->valuedouble < 1 ||
        height->valuedouble > 4320 ||
        height->valuedouble != (double)(uint32_t)height->valuedouble)
      return false;
    context->youtube_height = (uint32_t)height->valuedouble;
  }
  if (context->hls_audio_url[0] && *media_kind != IPC_BROWSER_MEDIA_HLS)
    return false;
  if (!!context->youtube_sabr_url[0] != !!context->youtube_request_b64[0] ||
      (!!context->youtube_sabr_url[0] != !!context->youtube_height) ||
      (context->youtube_height && !*youtube_itag)) return false;
  const cJSON *total = cJSON_GetObjectItemCaseSensitive(root, "total_bytes");
  if (total && (!cJSON_IsNumber(total) || total->valuedouble < 0 ||
                total->valuedouble > 9007199254740991.0))
    return false;
  if (total)
    offer->total_bytes = (uint64_t)total->valuedouble;
  if (strncmp(offer->url, "https://", 8) != 0 &&
      strncmp(offer->url, "http://", 7) != 0)
    return false;
  if ((context->media_video[0] || context->media_audio[0] ||
       context->media_subtitle[0]) &&
      *media_kind != IPC_BROWSER_MEDIA_HLS &&
      *media_kind != IPC_BROWSER_MEDIA_DASH)
    return false;
  return true;
}

static void clear_context(HostRequestContext *context) {
  volatile unsigned char *bytes = (volatile unsigned char *)context;
  for (size_t i = 0; i < sizeof(*context); i++) bytes[i] = 0;
}

static void clear_field(cJSON *root, const char *name) {
  cJSON *field = cJSON_GetObjectItemCaseSensitive(root, name);
  if (cJSON_IsString(field) && field->valuestring) {
    size_t length = strlen(field->valuestring);
    volatile unsigned char *bytes = (volatile unsigned char *)field->valuestring;
    for (size_t j = 0; j < length; j++) bytes[j] = 0;
  }
}

static void clear_context_fields(cJSON *root) {
  const char *keys[] = {"cookie", "user_agent", "referer", "referrer",
                        "origin", "accept", "authorization",
                        "hls_audio_url", "youtube_sabr_url", "youtube_request"};
  cJSON *descriptor = cJSON_GetObjectItemCaseSensitive(root, "media_descriptor");
  cJSON *headers = cJSON_GetObjectItemCaseSensitive(descriptor, "request_headers");
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    clear_field(root, keys[i]);
    clear_field(headers, keys[i]);
  }
  clear_field(descriptor, "page_url");
  clear_field(descriptor, "thumbnail_url");
  const char *track_keys[] = {"video_tracks", "audio_tracks", "subtitle_tracks"};
  for (size_t i = 0; i < sizeof(track_keys) / sizeof(track_keys[0]); ++i) {
    cJSON *track;
    cJSON_ArrayForEach(track, cJSON_GetObjectItemCaseSensitive(descriptor, track_keys[i])) {
      clear_field(track, "url");
      clear_field(cJSON_GetObjectItemCaseSensitive(track, "initialization"), "url");
    }
  }
}

static char *context_offer_json(const IpcBrowserOffer *offer,
                                const HostRequestContext *context,
                                uint32_t media_kind, uint32_t youtube_itag) {
  cJSON *root = cJSON_CreateObject();
  if (!root) return NULL;
  bool ok = cJSON_AddStringToObject(root, "request_id", offer->request_id) &&
            cJSON_AddStringToObject(root, "url", offer->url) &&
            cJSON_AddStringToObject(root, "filename", offer->filename) &&
            cJSON_AddStringToObject(root, "mime", offer->mime) &&
            cJSON_AddStringToObject(root, "referrer", offer->referrer) &&
            cJSON_AddNumberToObject(root, "total_bytes", (double)offer->total_bytes) &&
            cJSON_AddStringToObject(root, "cookie", context->cookie) &&
            cJSON_AddStringToObject(root, "user_agent", context->user_agent) &&
            cJSON_AddStringToObject(root, "referer", context->referer) &&
            cJSON_AddStringToObject(root, "origin", context->origin) &&
            cJSON_AddStringToObject(root, "accept", context->accept) &&
            cJSON_AddStringToObject(root, "authorization",
                                    context->authorization);

  if (media_kind) {
    const char *kind = media_kind == IPC_BROWSER_MEDIA_HLS ? "hls" :
                       media_kind == IPC_BROWSER_MEDIA_DASH ? "dash" : "video";
    ok = ok && cJSON_AddStringToObject(root, "kind", kind);
  }
  if (ok && (context->media_title[0] || context->media_author[0] || context->cover_base64[0])) {
    cJSON *metadata = cJSON_AddObjectToObject(root, "media_metadata");
    ok = metadata && cJSON_AddNumberToObject(metadata, "version", 1) &&
         cJSON_AddStringToObject(metadata, "title", context->media_title) &&
         cJSON_AddStringToObject(metadata, "author", context->media_author);
    if (ok && context->cover_base64[0])
      ok = cJSON_AddStringToObject(metadata, "cover_base64", context->cover_base64) != NULL;
  }
  if (context->hls_audio_url[0])
    ok = ok && cJSON_AddStringToObject(root, "hls_audio_url", context->hls_audio_url);
  if (youtube_itag)
    ok = ok && cJSON_AddNumberToObject(root, "youtube_itag",
                                       youtube_itag);
  if (context->youtube_height)
    ok = ok && cJSON_AddNumberToObject(root, "youtube_height",
                                       context->youtube_height) &&
         cJSON_AddStringToObject(root, "youtube_sabr_url",
                                 context->youtube_sabr_url) &&
         cJSON_AddStringToObject(root, "youtube_request",
                                 context->youtube_request_b64);
  if (context->media_video[0] || context->media_audio[0] ||
      context->media_subtitle[0]) {
    cJSON *selection = cJSON_CreateObject();
    ok = ok && selection &&
         cJSON_AddStringToObject(selection, "video", context->media_video) &&
         cJSON_AddStringToObject(selection, "audio", context->media_audio) &&
         cJSON_AddStringToObject(selection, "subtitle", context->media_subtitle) &&
         cJSON_AddItemToObject(root, "selection", selection);
    if (!ok) cJSON_Delete(selection);
  }
  char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
  clear_context_fields(root);
  cJSON_Delete(root);
  return json;
}

static void clear_json(char *json) {
  if (!json) return;
  size_t length = strlen(json);
  volatile unsigned char *bytes = (volatile unsigned char *)json;
  for (size_t i = 0; i < length; i++) bytes[i] = 0;
  cJSON_free(json);
}

static int forward_context_offer(IpcConnection daemon, MsgType type, const char *json,
                                 IpcBrowserOffer *registered) {
  size_t length = strlen(json);
  int result = -1;
  if (length <= IPC_MAX_FRAME_SIZE) {
    MsgHeader header = {.length = (uint32_t)length, .type = type};
    if (ipc_write_exact(daemon, &header, sizeof(header)) == 0 &&
        ipc_write_exact(daemon, json, length) == 0 &&
        ipc_read_exact(daemon, registered, sizeof(*registered)) == 0 &&
        registered->offer_id)
      result = 0;
  }
  return result;
}

static bool send_error(const char *request_id, const char *message) {
  cJSON *reply = cJSON_CreateObject();
  if (!reply)
    return false;
  cJSON_AddStringToObject(reply, "type", "error");
  cJSON_AddStringToObject(reply, "request_id", request_id ? request_id : "");
  cJSON_AddStringToObject(reply, "error", message);
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static bool normalize_site(const char *input, char out[256]) {
  size_t length = strlen(input);
  if (!length || length >= 256) return false;
  for (size_t i = 0; i <= length; i++)
    out[i] = (char)tolower((unsigned char)input[i]);
  if (out[length - 1] == '.') out[--length] = '\0';
  const char *host = strncmp(out, "*.", 2) == 0 ? out + 2 : out;
  if (!*host || strlen(host) > 253) return false;
  size_t label_length = 0;
  for (const char *p = host;; p++) {
    if (*p == '.' || !*p) {
      if (!label_length || label_length > 63 || p[-1] == '-') return false;
      label_length = 0;
      if (!*p) return true;
    } else {
      if ((*p < 'a' || *p > 'z') && (*p < '0' || *p > '9') && *p != '-')
        return false;
      if (!label_length && *p == '-') return false;
      label_length++;
    }
  }
}

static bool configure_exclusions(const cJSON *root) {
  const cJSON *sites = cJSON_GetObjectItemCaseSensitive(root, "sites");
  int count = cJSON_GetArraySize(sites);
  if (!cJSON_IsArray(sites) || count > HOST_MAX_EXCLUSIONS)
    return send_error(NULL, tr("host.error.invalid_site_exclusions"));
  char replacement[HOST_MAX_EXCLUSIONS][256] = {{0}};
  for (int i = 0; i < count; i++) {
    const cJSON *site = cJSON_GetArrayItem(sites, i);
    if (!cJSON_IsString(site) || !site->valuestring ||
        !normalize_site(site->valuestring, replacement[i]))
      return send_error(NULL, tr("host.error.invalid_excluded_hostname"));
  }
  memcpy(g_excluded_sites, replacement, sizeof(replacement));
  g_excluded_count = (size_t)count;
  cJSON *reply = cJSON_CreateObject();
  if (!reply) return false;
  cJSON_AddStringToObject(reply, "type", "site_exclusions_set");
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

/* -1 invalid URL/unsupported IDN, 0 allowed, 1 excluded. */
static int site_excluded(const char *url) {
  CURLU *parsed = curl_url();
  if (!parsed) return -1;
  char *hostname = NULL;
  unsigned int flags = 0;
#if LIBCURL_VERSION_NUM >= 0x075800
  flags = CURLU_PUNYCODE;
#endif
  bool valid = curl_url_set(parsed, CURLUPART_URL, url, 0) == CURLUE_OK &&
               curl_url_get(parsed, CURLUPART_HOST, &hostname, flags) == CURLUE_OK;
  int result = valid ? 0 : -1;
  char host[256] = {0};
  if (valid) {
    size_t length = strlen(hostname);
    if (length >= sizeof(host)) result = -1;
    else {
      for (size_t i = 0; i <= length; i++)
        host[i] = (char)tolower((unsigned char)hostname[i]);
      if (length && host[length - 1] == '.') host[--length] = '\0';
      for (size_t i = 0; i < g_excluded_count; i++) {
        const char *pattern = g_excluded_sites[i];
        bool wildcard = strncmp(pattern, "*.", 2) == 0;
        const char *base = wildcard ? pattern + 2 : pattern;
        size_t base_length = strlen(base);
        if (strcmp(host, base) == 0 ||
            (wildcard && length > base_length &&
             host[length - base_length - 1] == '.' &&
             strcmp(host + length - base_length, base) == 0)) {
          result = 1;
          break;
        }
      }
    }
  }
  curl_free(hostname);
  curl_url_cleanup(parsed);
  return result;
}

static bool send_skipped(const char *request_id) {
  cJSON *reply = cJSON_CreateObject();
  if (!reply) return false;
  cJSON_AddStringToObject(reply, "type", "offer_skipped");
  cJSON_AddStringToObject(reply, "request_id", request_id);
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static bool send_registered(const IpcBrowserOffer *offer) {
  cJSON *reply = cJSON_CreateObject();
  if (!reply)
    return false;
  cJSON_AddStringToObject(reply, "type", "offer_registered");
  cJSON_AddStringToObject(reply, "request_id", offer->request_id);
  cJSON_AddNumberToObject(reply, "offer_id", offer->offer_id);
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static const char *state_name(IpcBrowserOfferState state) {
  switch (state) {
  case IPC_BROWSER_WAITING: return "waiting";
  case IPC_BROWSER_CONFIRMED: return "confirmed";
  case IPC_BROWSER_DISMISSED: return "dismissed";
  }
  return "error";
}

static bool send_state(const IpcBrowserOffer *offer,
                       const IpcBrowserProgress *progress,
                       const IpcProgressV2 *rich) {
  cJSON *reply = cJSON_CreateObject();
  if (!reply)
    return false;
  const char *state = state_name(offer->state);
  const char *status = rich ? rich->status : progress ? progress->status : "";
  if (strcasecmp(status, "DONE") == 0) state = "complete";
  else if (strcasecmp(status, "ERROR") == 0) state = "error";
  else if (strcasecmp(status, "CANCELED") == 0) state = "canceled";
  else if (strcasecmp(status, "ACTIVE") == 0 ||
           strcasecmp(status, "FINISHING") == 0) state = "started";
  cJSON_AddStringToObject(reply, "type", "offer_state");
  cJSON_AddStringToObject(reply, "request_id", offer->request_id);
  cJSON_AddStringToObject(reply, "state", state);
  cJSON_AddNumberToObject(reply, "offer_id", offer->offer_id);
  cJSON_AddNumberToObject(reply, "download_id", offer->download_id);
  if (progress || rich) {
    cJSON_AddNumberToObject(reply, "progress",
                            rich ? rich->progress : progress->progress);
    cJSON_AddNumberToObject(reply, "bytes_received",
        (double)(rich ? rich->bytes_received : progress->bytes_received));
    cJSON_AddNumberToObject(reply, "total_bytes",
        (double)(rich ? rich->total_bytes : progress->total_bytes));
    const char *error = rich ? rich->error : progress->error;
    if (status[0]) cJSON_AddStringToObject(reply, "status", status);
    if (error[0]) cJSON_AddStringToObject(reply, "error", error);
  }
  if (rich) {
    cJSON_AddNumberToObject(reply, "speed_bps", (double)rich->speed_bps);
    if (rich->eta_seconds != UINT64_MAX)
      cJSON_AddNumberToObject(reply, "eta_seconds", (double)rich->eta_seconds);
  }
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static HostOffer *find_offer_slot(const char *request_id) {
  for (size_t i = 0; i < HOST_MAX_OFFERS; i++)
    if (g_offers[i].offer.offer_id &&
        strcmp(g_offers[i].offer.request_id, request_id) == 0)
      return &g_offers[i];
  for (size_t i = 0; i < HOST_MAX_OFFERS; i++)
    if (!g_offers[i].offer.offer_id)
      return &g_offers[i];
  return NULL;
}

static bool handle_hello(const cJSON *root) {
  const cJSON *protocol = cJSON_GetObjectItemCaseSensitive(root, "protocol");
  const cJSON *browser = cJSON_GetObjectItemCaseSensitive(root, "browser");
  char request_id[128] = {0};
  if (!cJSON_IsNumber(protocol) || protocol->valuedouble != 1 ||
      !copy_field(root, "request_id", request_id, sizeof(request_id), false) ||
      (browser && (!cJSON_IsString(browser) ||
       (strcmp(browser->valuestring, "chromium") != 0 &&
        strcmp(browser->valuestring, "firefox") != 0))))
    return send_error(request_id[0] ? request_id : NULL,
                      "unsupported native messaging protocol");

  g_events_enabled = true;
  const cJSON *capabilities_in = cJSON_GetObjectItemCaseSensitive(root, "capabilities");
  const cJSON *capability;
  cJSON_ArrayForEach(capability, capabilities_in)
    if (cJSON_IsString(capability) && !strcmp(capability->valuestring, "youtube_context"))
      g_youtube_context_enabled = true;
  uint16_t daemon_version = 0;
  if (ensure_daemon_running()) {
    IpcConnection daemon = ipc_client_connect_compatible(1000, &daemon_version);
    if (ipc_connection_valid(daemon)) ipc_client_disconnect(daemon);
    else daemon_version = 0;
  }
  cJSON *reply = cJSON_CreateObject();
  if (!reply) return false;
  cJSON *capabilities = cJSON_AddArrayToObject(reply, "capabilities");
  if (!capabilities) {
    cJSON_Delete(reply);
    return false;
  }
  cJSON_AddStringToObject(reply, "type", "hello");
  cJSON_AddStringToObject(reply, "host_version", CDM_VERSION);
  cJSON_AddNumberToObject(reply, "protocol", 1);
  cJSON_AddNumberToObject(reply, "daemon_version", daemon_version);
  if (request_id[0]) cJSON_AddStringToObject(reply, "request_id", request_id);
  cJSON_AddItemToArray(capabilities, cJSON_CreateString("download_state"));
  cJSON_AddItemToArray(capabilities, cJSON_CreateString("offer_state"));
  cJSON_AddItemToArray(capabilities, cJSON_CreateString("rich_context"));
  if (daemon_version >= 20) {
    cJSON_AddItemToArray(capabilities, cJSON_CreateString("offer_events"));
    cJSON_AddItemToArray(capabilities, cJSON_CreateString("media_selection"));
  }
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static bool valid_batch_url(const char *url, CURLU *parsed) {
  const char *fragment = strchr(url, '#');
  if ((strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) ||
      strlen(url) >= IPC_MAX_URL_LEN || (fragment && !fragment[1]))
    return false;
  for (const unsigned char *p = (const unsigned char *)url; *p; p++)
    if (*p <= 0x20 || *p == 0x7f)
      return false;
  return curl_url_set(parsed, CURLUPART_URL, url, CURLU_DISALLOW_USER) == CURLUE_OK;
}

static bool handle_batch(const cJSON *root) {
  cJSON *urls = cJSON_GetObjectItemCaseSensitive(root, "urls");
  const cJSON *truncated = cJSON_GetObjectItemCaseSensitive(root, "truncated");
  int count = cJSON_GetArraySize(urls);
  if (!cJSON_IsArray(urls) || count < 1 || count > HOST_BATCH_MAX_URLS ||
      !cJSON_IsBool(truncated))
    return send_error(NULL, "Invalid batch link list");
  CURLU *parsed = curl_url();
  if (!parsed) return send_error(NULL, "Could not validate batch links");
  bool valid = true;
  const cJSON *item;
  cJSON_ArrayForEach(item, urls) {
    const cJSON *url = item;
    if (cJSON_IsObject(item)) {
      url = cJSON_GetObjectItemCaseSensitive(item, "url");
      const cJSON *field;
      cJSON_ArrayForEach(field, item) {
        if (field == url) continue;
        if (!cJSON_IsString(field) || strlen(field->valuestring) > 480 ||
            (strcmp(field->string, "label") && strcmp(field->string, "badge") &&
             strcmp(field->string, "download"))) valid = false;
      }
    }
    if (!valid || !cJSON_IsString(url) || !valid_batch_url(url->valuestring, parsed)) {
      valid = false;
      break;
    }
  }
  curl_url_cleanup(parsed);
  if (!valid) return send_error(NULL, "Invalid batch link");

  // Pass only the URL list and its truncation flag, through private stdin.
  cJSON *batch = cJSON_CreateObject();
  char *body = batch && cJSON_AddItemReferenceToObject(batch, "urls", urls) &&
      cJSON_AddBoolToObject(batch, "truncated", cJSON_IsTrue(truncated))
      ? cJSON_PrintUnformatted(batch) : NULL;
  cJSON_Delete(batch);
  size_t length = body ? strlen(body) : 0;
  FILE *input = length && length <= HOST_BATCH_MAX_BYTES ? file_open_scratch(NULL) : NULL;
  bool staged = input && fwrite(body, 1, length, input) == length &&
                fflush(input) == 0 && fseek(input, 0, SEEK_SET) == 0;
  cJSON_free(body);
  char gui_path[4096];
  const char *error = NULL;
  if (!staged)
    error = "Could not prepare batch links";
  else if (!rust_gui_executable(gui_path, sizeof(gui_path)))
    error = tr("host.error.popup_missing");
  else if (spawn_browser_batch_detached(gui_path, input) != 0)
    error = tr("host.error.popup_launch");
  if (input) fclose(input);
  if (error) return send_error(NULL, error);

  cJSON *reply = cJSON_CreateObject();
  bool ok = reply && cJSON_AddStringToObject(reply, "type", "batch_opened") && native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static void forward_youtube_context(cJSON *root) {
  char request_id[IPC_BROWSER_REQUEST_ID_MAX];
  if (!copy_field(root, "request_id", request_id, sizeof(request_id), true)) return;
  HostOffer *slot = find_offer_slot(request_id);
  const cJSON *challenge = cJSON_GetObjectItemCaseSensitive(root, "challenge");
  if (!slot || !slot->youtube_challenge || !cJSON_IsNumber(challenge) ||
      challenge->valuedouble != slot->youtube_challenge ||
      !ipc_connection_valid(g_event_daemon)) return;

  char url[2048], request[22000];
  cJSON *reply = cJSON_CreateObject();
  bool valid = reply && copy_field(root, "youtube_sabr_url", url, sizeof(url), false) &&
      copy_field(root, "youtube_request", request, sizeof(request), false) &&
      cJSON_AddNumberToObject(reply, "download_id", slot->offer.download_id) &&
      cJSON_AddNumberToObject(reply, "challenge", slot->youtube_challenge) &&
      cJSON_AddItemToObject(reply, "youtube_sabr_url", cJSON_CreateStringReference(url)) &&
      cJSON_AddItemToObject(reply, "youtube_request", cJSON_CreateStringReference(request));
  char *payload = valid ? cJSON_PrintUnformatted(reply) : NULL;
  if (payload && strlen(payload) <= IPC_MAX_FRAME_SIZE) {
    MsgHeader header = {.length = (uint32_t)strlen(payload), .type = MSG_YOUTUBE_CONTEXT_V1};
    if (ipc_write_exact(g_event_daemon, &header, sizeof(header)) == 0 &&
        ipc_write_exact(g_event_daemon, payload, header.length) == 0)
      slot->youtube_challenge = 0;
    else
      drop_event_daemon();
  }
  clear_json(payload);
  cJSON_Delete(reply);
  clear_bytes(url, sizeof(url));
  clear_bytes(request, sizeof(request));
}

static bool handle_message_impl(const char *json) {
  /* cJSON string values have no separate length; reject escaped NUL first. */
  for (const char *p = json; *p; p++) {
    if (*p == '\\' && p[1]) {
      if (p[1] == 'u' && strncmp(p + 2, "0000", 4) == 0)
        return send_error(NULL, tr("host.error.invalid_offer"));
      p++; // An escaped backslash does not start a Unicode escape.
    }
  }
  cJSON *root = cJSON_Parse(json);
  if (!root)
    return send_error(NULL, tr("host.error.invalid_json"));
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  if (cJSON_IsString(type) && strcmp(type->valuestring, "batch_add") == 0) {
    bool ok = handle_batch(root);
    cJSON_Delete(root);
    return ok;
  }
  if (cJSON_IsString(type) && strcmp(type->valuestring, "hello") == 0) {
    bool ok = handle_hello(root);
    cJSON_Delete(root);
    return ok;
  }
  if (cJSON_IsString(type) && strcmp(type->valuestring, "youtube_context") == 0) {
    forward_youtube_context(root);
    clear_context_fields(root);
    cJSON_Delete(root);
    return true;
  }
  if (cJSON_IsString(type) && strcmp(type->valuestring, "set_site_exclusions") == 0) {
    bool ok = configure_exclusions(root);
    cJSON_Delete(root);
    return ok;
  }
  if (cJSON_IsString(type) && strcmp(type->valuestring, "site_probe") == 0) {
    char request_id[128] = {0};
    bool valid_id = copy_field(root, "request_id", request_id,
                               sizeof(request_id), true);
    for (const unsigned char *p = (const unsigned char *)request_id; *p; p++)
      if (*p < 0x20 || *p == 0x7f) valid_id = false;
    bool ok = send_error(valid_id ? request_id : NULL,
                         "site downloads are not supported");
    cJSON_Delete(root);
    return ok;
  }
  IpcBrowserOffer offered = {0};
  HostRequestContext context = {0};
  uint32_t media_kind = IPC_BROWSER_MEDIA_NONE;
  uint32_t youtube_itag = 0;
  if (!parse_offer(root, &offered, &context, &media_kind,
                   &youtube_itag)) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
    bool ok = send_error(cJSON_IsString(id) ? id->valuestring : NULL,
                         tr("host.error.invalid_offer"));
    clear_context(&context);
    clear_context_fields(root);
    cJSON_Delete(root);
    return ok;
  }
  const cJSON *automatic = cJSON_GetObjectItemCaseSensitive(root, "automatic");
  int excluded = site_excluded(offered.url);
  if ((automatic && !cJSON_IsBool(automatic)) || excluded < 0 ||
      (excluded && (!automatic || cJSON_IsTrue(automatic)))) {
    bool ok = excluded == 1 && (!automatic || cJSON_IsTrue(automatic))
                  ? send_skipped(offered.request_id)
                  : send_error(offered.request_id, tr("host.error.invalid_url_or_mode"));
    clear_context(&context);
    clear_context_fields(root);
    cJSON_Delete(root);
    return ok;
  }
  clear_context_fields(root);
  cJSON_Delete(root);

  char offer_context[256];
  if (offered.offer_id)
    snprintf(offer_context, sizeof(offer_context), "%u", offered.offer_id);
  else
    snprintf(offer_context, sizeof(offer_context), "%s", offered.request_id);
  log_context_set("offer", offer_context);

  bool has_context = context.cookie[0] || context.user_agent[0] ||
                     context.referer[0] || context.origin[0] ||
                     context.accept[0] || context.authorization[0];
  bool has_selection = context.media_video[0] || context.media_audio[0] ||
                       context.media_subtitle[0];
  bool has_youtube_session = context.youtube_height != 0;
  bool refreshing = strncmp(offered.request_id, "refresh-", 8) == 0;
  bool use_json = refreshing || has_context || media_kind || youtube_itag;
  char *context_json = use_json
      ? context_offer_json(&offered, &context, media_kind,
                           youtube_itag) : NULL;
  if (context_json && strlen(context_json) > IPC_MAX_FRAME_SIZE && context.cover_base64[0]) {
    clear_json(context_json);
    context.cover_base64[0] = 0;
    context_json = context_offer_json(&offered, &context, media_kind, youtube_itag);
  }
  clear_context(&context);
  if (use_json) {
    /* Check the bounded daemon frame before starting or contacting it. */
    if (!context_json || strlen(context_json) > IPC_MAX_FRAME_SIZE) {
      clear_json(context_json);
      return send_error(offered.request_id, tr("host.error.invalid_or_oversized_offer"));
    }
  }

  HostOffer *slot = find_offer_slot(offered.request_id);
  if (!slot) {
    clear_json(context_json);
    return send_error(offered.request_id, tr("host.error.too_many_pending"));
  }
  if (!ensure_daemon_running()) {
    clear_json(context_json);
    LOG_WARN("Browser offer could not start the cdm daemon");
    return send_error(offered.request_id, tr("host.error.daemon_start"));
  }
  uint16_t daemon_version = 1;
  IpcConnection daemon = ipc_client_connect_compatible(refreshing ? 15000 : 1500, &daemon_version);
  if (!ipc_connection_valid(daemon)) {
    clear_json(context_json);
    LOG_WARN("Browser offer could not reach the cdm daemon");
    return send_error(offered.request_id, tr("host.error.daemon_unavailable"));
  }
  if (refreshing && daemon_version < 22) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id, "Update cdm daemon for address recovery");
  }
  if (media_kind && daemon_version < 10) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id, tr("host.error.media_unsupported"));
  }
  if (youtube_itag && daemon_version < 16) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id, "Update cdm daemon for YouTube formats");
  }
  if (has_youtube_session && daemon_version < 17) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id, "Update cdm daemon for browser playback");
  }
  if (has_context && daemon_version < 8) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id, tr("host.error.context_unsupported"));
  }
  if (has_selection && daemon_version < 20) {
    ipc_client_disconnect(daemon);
    clear_json(context_json);
    return send_error(offered.request_id,
                      "Update cdm daemon for media track selection");
  }
  bool media_v3 = daemon_version >= 20 &&
      (media_kind == IPC_BROWSER_MEDIA_HLS ||
       media_kind == IPC_BROWSER_MEDIA_DASH);
  IpcBrowserOffer registered = {0};
  int result = use_json && daemon_version >= 8 ? forward_context_offer(daemon,
      has_youtube_session ? MSG_BROWSER_OFFER_YOUTUBE_V2 :
      youtube_itag ? MSG_BROWSER_OFFER_YOUTUBE_V1 :
      media_v3 ? MSG_BROWSER_OFFER_MEDIA_V3 : MSG_BROWSER_OFFER_V2,
      context_json, &registered)
                           : ipc_browser_offer(daemon, &offered, &registered);
  clear_json(context_json);
  if (result != 0) {
    ipc_client_disconnect(daemon);
    return send_error(offered.request_id, tr("host.error.offer_rejected"));
  }
  bool launch = slot->offer.offer_id != registered.offer_id &&
                registered.state == IPC_BROWSER_WAITING;
  slot->offer = registered;
  slot->youtube_session = has_youtube_session;
  slot->youtube_challenge = 0;
  slot->reported_state = registered.state;
  slot->reported_bytes = 0;
  slot->reported_status[0] = '\0';
  snprintf(offer_context, sizeof(offer_context), "%u", registered.offer_id);
  log_context_set("offer", offer_context);
  LOG_DEBUG("Browser offer %u registered", registered.offer_id);
  bool sent = send_registered(&registered);
  if (sent && registered.state != IPC_BROWSER_WAITING)
    sent = send_state(&registered, NULL, NULL);
  const char *error = NULL;
  if (launch && sent) {
    char popup_path[4096];
    if (!rust_gui_executable(popup_path, sizeof(popup_path)))
      error = tr("host.error.popup_missing");
    else if (spawn_browser_popup_detached(popup_path, registered.offer_id) != 0)
      error = tr("host.error.popup_launch");
    if (error)
      sent = send_error(offered.request_id, error);
  }
#ifdef _WIN32
  /* The daemon rejects dismissal if another client already confirmed it. */
  if (launch && (!sent || error))
    ipc_browser_dismiss(daemon, registered.offer_id);
#endif
  ipc_client_disconnect(daemon);
  return sent;
}

static bool handle_message(const char *json) {
  log_context_clear();
  bool ok = handle_message_impl(json);
  log_context_clear();
  return ok;
}

static HostOffer *offer_by_download(uint32_t download_id) {
  for (size_t i = 0; i < HOST_MAX_OFFERS; i++)
    if (g_offers[i].offer.offer_id &&
        g_offers[i].offer.download_id == download_id)
      return &g_offers[i];
  return NULL;
}

static bool send_download_state(const IpcProgressV2 *progress) {
  cJSON *reply = cJSON_CreateObject();
  if (!reply) return false;
  cJSON_AddStringToObject(reply, "type", "download_state");
  cJSON_AddNumberToObject(reply, "download_id", progress->download_id);
  cJSON_AddStringToObject(reply, "status", progress->status);
  cJSON_AddNumberToObject(reply, "progress", progress->progress);
  cJSON_AddNumberToObject(reply, "bytes_received",
                          (double)progress->bytes_received);
  cJSON_AddNumberToObject(reply, "total_bytes", (double)progress->total_bytes);
  cJSON_AddNumberToObject(reply, "speed_bps", (double)progress->speed_bps);
  if (progress->eta_seconds != UINT64_MAX)
    cJSON_AddNumberToObject(reply, "eta_seconds", (double)progress->eta_seconds);
  if (progress->error[0]) cJSON_AddStringToObject(reply, "error", progress->error);
  HostOffer *offer = offer_by_download(progress->download_id);
  if (offer) cJSON_AddStringToObject(reply, "request_id", offer->offer.request_id);
  bool ok = native_send(reply);
  cJSON_Delete(reply);
  return ok;
}

static void drop_event_daemon(void) {
  if (ipc_connection_valid(g_event_daemon)) ipc_client_disconnect(g_event_daemon);
  g_event_daemon = IPC_INVALID_CONNECTION;
  g_event_used = 0;
  g_event_retry_at = time(NULL) + 1;
}

static bool reconcile_offers(void) {
  IpcConnection daemon = ipc_client_connect_compatible(1000, NULL);
  if (!ipc_connection_valid(daemon)) return true; // The next rich event or retry will reconcile.
  bool ok = true;
  for (size_t i = 0; i < HOST_MAX_OFFERS && ok; i++) {
    HostOffer *slot = &g_offers[i];
    if (!slot->offer.offer_id) continue;
    IpcBrowserOffer current = {0};
    if (ipc_browser_get_offer(daemon, slot->offer.offer_id, &current) != 0 ||
        !current.offer_id) {
      ok = send_error(slot->offer.request_id, tr("host.error.offer_expired"));
      memset(slot, 0, sizeof(*slot));
      continue;
    }
    slot->offer = current;
    ok = send_state(&current, NULL, NULL);
    if (!ok) break;
    if (current.state == IPC_BROWSER_DISMISSED) {
      memset(slot, 0, sizeof(*slot));
      continue;
    }
    if (current.state == IPC_BROWSER_CONFIRMED && current.download_id) {
      IpcConnection progress_sock = ipc_client_connect_compatible(1000, NULL);
      if (ipc_connection_valid(progress_sock)) {
        IpcBrowserProgress snapshot = {0};
        if (ipc_browser_subscribe_progress(progress_sock, current.download_id,
                                           &snapshot) == 0)
          ok = send_state(&current, &snapshot, NULL);
        ipc_client_disconnect(progress_sock);
      }
    }
  }
  ipc_client_disconnect(daemon);
  return ok;
}

static bool connect_event_daemon(void) {
#ifndef _WIN32
  if (!ensure_daemon_running()) {
    g_event_retry_at = time(NULL) + 1;
    return true;
  }
#endif
  uint16_t version = 1;
  IpcConnection daemon = ipc_client_connect_compatible(1000, &version);
  if (!ipc_connection_valid(daemon)) {
#ifdef _WIN32
    /* Launch a missing daemon and let a later pass connect while it starts. */
    IpcProcessId pid;
    if (ipc_server_get_pid(&pid) == 0)
      start_daemon();
#endif
    g_event_retry_at = time(NULL) + 1;
    return true;
  }
  if (version >= 25 && g_youtube_context_enabled) {
    /* Older v25 daemons close an unknown request. Negotiate before subscribing
     * to the regular events so the legacy connection still works. */
    MsgHeader header = {.length = 0, .type = MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1};
    uint8_t ready;
    if (ipc_write_exact(daemon, &header, sizeof(header)) != 0 ||
        ipc_read_exact(daemon, &ready, sizeof(ready)) != 0 || ready != IPC_RESULT_OK) {
      ipc_client_disconnect(daemon);
      daemon = ipc_client_connect_compatible(1000, &version);
      if (!ipc_connection_valid(daemon)) {
        g_event_retry_at = time(NULL) + 1;
        return true;
      }
    }
  }
  bool subscribed = ipc_send_subscribe_v2(daemon) == 0;
  if (subscribed && version >= 20) {
    MsgHeader header = {.length = 0, .type = MSG_BROWSER_OFFER_SUBSCRIBE_V1};
    subscribed = ipc_write_exact(daemon, &header, sizeof(header)) == 0;
  }
  if (!subscribed) {
    ipc_client_disconnect(daemon);
    g_event_retry_at = time(NULL) + 1;
    return true;
  }
  g_event_daemon = daemon;
  g_event_daemon_version = version;
  g_event_used = 0;
  g_event_retry_at = 0;
  return reconcile_offers();
}

static bool handle_offer_event(const IpcBrowserOffer *event) {
  for (size_t i = 0; i < HOST_MAX_OFFERS; i++) {
    HostOffer *slot = &g_offers[i];
    if (!slot->offer.offer_id || slot->offer.offer_id != event->offer_id)
      continue;
    slot->offer = *event;
    bool ok = send_state(event, NULL, NULL);
    if (event->state == IPC_BROWSER_DISMISSED) memset(slot, 0, sizeof(*slot));
    return ok;
  }
  return true;
}

static bool handle_rich_event(const IpcProgressV2 *progress) {
  if (!send_download_state(progress)) return false;
  HostOffer *slot = offer_by_download(progress->download_id);
  if (!slot) return true;
  if (slot->reported_bytes == progress->bytes_received &&
      strcmp(slot->reported_status, progress->status) == 0)
    return true;
  bool ok = send_state(&slot->offer, NULL, progress);
  slot->reported_bytes = progress->bytes_received;
  snprintf(slot->reported_status, sizeof(slot->reported_status), "%s",
           progress->status);
  if (strcasecmp(progress->status, "DONE") == 0 ||
      strcasecmp(progress->status, "CANCELED") == 0 ||
      strcasecmp(progress->status, "ERROR") == 0)
    memset(slot, 0, sizeof(*slot));
  return ok;
}

/* Returns false only when protocol stdout fails. Malformed/closed daemon
 * streams are dropped and retried, never allowed to desynchronize the loop. */
static bool consume_event_frames(void) {
  for (;;) {
    if (g_event_used < sizeof(MsgHeader)) return true;
    MsgHeader header;
    memcpy(&header, g_event_bytes, sizeof(header));
    size_t total = sizeof(header) + (size_t)header.length;
    bool known = (header.type == MSG_STATUS_EVENT_V2 &&
                  header.length == sizeof(IpcProgressV2)) ||
                 (header.type == MSG_BROWSER_OFFER_EVENT_V1 &&
                  header.length == sizeof(IpcBrowserOffer)) ||
                 (header.type == MSG_YOUTUBE_CONTEXT_NEEDED_V1 &&
                  header.length == sizeof(IpcYoutubeContextChallenge)) ||
                 (header.type == MSG_STATUS_EVENT &&
                  header.length >= 12 && header.length <= IPC_MAX_FRAME_SIZE) ||
                 ((header.type == MSG_CONFIG_CHANGED_V1 ||
                   header.type == MSG_UPDATE_AVAILABLE_V1) &&
                  header.length <= IPC_MAX_FRAME_SIZE);
    if (!known || total > sizeof(g_event_bytes)) {
      drop_event_daemon();
      return true;
    }
    if (g_event_used < total) return true;
    const unsigned char *payload = g_event_bytes + sizeof(header);
    bool ok = true;
    if (header.type == MSG_STATUS_EVENT_V2) {
      IpcProgressV2 progress;
      memcpy(&progress, payload, sizeof(progress));
      ok = handle_rich_event(&progress);
    } else if (header.type == MSG_BROWSER_OFFER_EVENT_V1) {
      IpcBrowserOffer offer;
      memcpy(&offer, payload, sizeof(offer));
      ok = handle_offer_event(&offer);
    } else if (header.type == MSG_YOUTUBE_CONTEXT_NEEDED_V1) {
      IpcYoutubeContextChallenge request;
      memcpy(&request, payload, sizeof(request));
      HostOffer *slot = offer_by_download(request.download_id);
      if (slot && slot->youtube_session) {
        slot->youtube_challenge = request.challenge;
        cJSON *reply = cJSON_CreateObject();
        ok = reply && cJSON_AddStringToObject(reply, "type", "youtube_context_needed") &&
            cJSON_AddStringToObject(reply, "request_id", slot->offer.request_id) &&
            cJSON_AddNumberToObject(reply, "challenge", request.challenge) &&
            native_send(reply);
        cJSON_Delete(reply);
      }
    }
    if (!ok) return false;
    g_event_used -= total;
    memmove(g_event_bytes, g_event_bytes + total, g_event_used);
  }
}

static bool poll_event_daemon(void) {
  if (!g_events_enabled) return true;
  if (!ipc_connection_valid(g_event_daemon)) {
    if (g_event_retry_at && time(NULL) < g_event_retry_at) return true;
    return connect_event_daemon();
  }
  for (int iteration = 0; iteration < 16; iteration++) {
    if (g_event_used == sizeof(g_event_bytes)) {
      drop_event_daemon();
      return true;
    }
    int received = ipc_client_try_read(g_event_daemon,
                                       g_event_bytes + g_event_used,
                                       sizeof(g_event_bytes) - g_event_used);
    if (received == 0)
      return consume_event_frames();
    if (received < 0) {
      drop_event_daemon();
      return true;
    }
    g_event_used += (size_t)received;
    if (!consume_event_frames()) return false;
  }
  return true;
}

static bool poll_offers(void) {
  bool has_offers = false;
  for (size_t i = 0; i < HOST_MAX_OFFERS; i++)
    has_offers |= g_offers[i].offer.offer_id != 0;
  if (!has_offers)
    return true;
  IpcConnection daemon = ipc_client_connect_compatible(500, NULL);
  if (!ipc_connection_valid(daemon)) {
    for (size_t i = 0; i < HOST_MAX_OFFERS; i++) {
      if (g_offers[i].offer.offer_id) {
        if (!send_error(g_offers[i].offer.request_id,
                        tr("host.error.daemon_disconnected")))
          return false;
        memset(&g_offers[i], 0, sizeof(g_offers[i]));
      }
    }
    return true;
  }
  bool ok = true;
  for (size_t i = 0; i < HOST_MAX_OFFERS && ok; i++) {
    HostOffer *slot = &g_offers[i];
    if (!slot->offer.offer_id)
      continue;
    IpcBrowserOffer current = {0};
    if (ipc_browser_get_offer(daemon, slot->offer.offer_id, &current) != 0) {
      ok = send_error(slot->offer.request_id, tr("host.error.offer_expired"));
      memset(slot, 0, sizeof(*slot));
      continue;
    }
    if (current.state != slot->reported_state) {
      ok = send_state(&current, NULL, NULL);
      if (!ok) break;
      slot->reported_state = current.state;
    }
    slot->offer = current;
    if (current.state == IPC_BROWSER_DISMISSED) {
      memset(slot, 0, sizeof(*slot));
      continue;
    }
    if (current.state != IPC_BROWSER_CONFIRMED || !current.download_id)
      continue;
    IpcBrowserProgress snapshot = {0};
    IpcConnection progress_sock = ipc_client_connect_compatible(500, NULL);
    if (!ipc_connection_valid(progress_sock))
      continue;
    int progress_result = ipc_browser_subscribe_progress(
        progress_sock, current.download_id, &snapshot);
    ipc_client_disconnect(progress_sock);
    if (progress_result != 0)
      continue;
    if (snapshot.bytes_received != slot->reported_bytes ||
        strcmp(snapshot.status, slot->reported_status) != 0) {
      ok = send_state(&current, &snapshot, NULL);
      slot->reported_bytes = snapshot.bytes_received;
      snprintf(slot->reported_status, sizeof(slot->reported_status), "%s",
               snapshot.status);
    }
    if (strcmp(snapshot.status, "DONE") == 0 ||
        strcmp(snapshot.status, "CANCELED") == 0 ||
        strcmp(snapshot.status, "ERROR") == 0)
      memset(slot, 0, sizeof(*slot));
  }
  ipc_client_disconnect(daemon);
  return ok;
}

static int run_host(void) {
#ifdef _WIN32
  NativeHostInput *input = native_host_input_start(native_read, discard_native_frame);
  if (!input)
    return 1;
  int64_t next_offer_poll = 0;
#else
  setvbuf(stdin, NULL, _IONBF, 0);
#endif
  int exit_code = 1;
  for (;;) {
    char *json = NULL;
#ifdef _WIN32
    /* A browser read can remain pending while the owner drains daemon events. */
    int read_result = native_host_input_wait(input, g_events_enabled ? 50 : 250,
                                             &json);
#else
    fd_set input;
    FD_ZERO(&input);
    FD_SET(STDIN_FILENO, &input);
    int maximum_fd = STDIN_FILENO;
    if (ipc_connection_valid(g_event_daemon)) {
      FD_SET(g_event_daemon, &input);
      if (g_event_daemon > maximum_fd) maximum_fd = g_event_daemon;
    }
    struct timeval timeout = g_event_daemon_version >= 20
        ? (struct timeval){.tv_sec = 1, .tv_usec = 0}
        : (struct timeval){.tv_sec = 0, .tv_usec = 250000};
    int ready = select(maximum_fd + 1, &input, NULL, NULL, &timeout);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int read_result = ready > 0 && FD_ISSET(STDIN_FILENO, &input)
                          ? native_read(&json) : 2;
#endif
    if (read_result <= 0) {
      if (read_result == 0)
        exit_code = 0;
      else
        LOG_WARN("Malformed or truncated native messaging frame");
      break;
    }
    if (read_result == 1) {
      bool ok = handle_message(json);
      discard_native_frame(json);
      if (!ok) break;
    }
    if (!poll_event_daemon()) break;
    if (!g_events_enabled || g_event_daemon_version < 20) {
#ifdef _WIN32
      int64_t now = dm_monotonic_ms();
      if (now < next_offer_poll) continue;
      next_offer_poll = now + 250;
#endif
      if (!poll_offers()) break;
    }
  }
#ifdef _WIN32
  native_host_input_stop(input);
#endif
  ipc_client_disconnect(g_event_daemon);
  return exit_code;
}

int main(void) {
  /* Native Messaging reserves stdout for JSON; diagnostics go to the state
   * log file and, when the browser leaves stderr attached, a stderr copy. */
  LogConfig log_config = {.level = "warn", .file = NULL, .stderr_copy = true};
  LogInitOptions log_options = {.role = "native-host",
                                .config = &log_config};
  (void)log_init(&log_options);
  config_init(NULL);
  LOG_INFO("Native host started (protocol %u)", IPC_PROTOCOL_VERSION);
  return run_host();
}
