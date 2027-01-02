// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "ipc_socket.h"
#ifdef _WIN32
#include "ipc_transport_windows.h"
#else
#include "ipc_transport_unix.h"
#endif

#include "../core/queue_manager.h"
#include "../engine/dash.h"
#include "../engine/hls.h"
#include "../engine/media_assets.h"
#include "../engine/youtube_download.h"
#include "../persistence/export.h"
#include "../persistence/db.h"
#include "../update/service.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/notify.h"
#include "../utils/url.h"
#include "../utils/path.h"
#include "../vendor/cJSON.h"
#include "curl_client.h"
#include "file_io.h"
#include "thread.h"
#include "../engine/media_remux.h"

#include "cdm_version.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#ifdef _WIN32
#include <bcrypt.h>
#define strncasecmp _strnicmp
#else
#include <strings.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

/* Constants */
#define MAX_CLIENTS 16
#define MAX_BROWSER_OFFERS 64
#define BROWSER_OFFER_TTL_SECONDS 600

#ifndef _WIN32
static bool join_path(char *out, size_t out_size, const char *base,
                      const char *suffix) {
  size_t base_len = strlen(base);
  size_t suffix_len = strlen(suffix);
  if (base_len + suffix_len + 1 > out_size)
    return false;
  memcpy(out, base, base_len);
  memcpy(out + base_len, suffix, suffix_len + 1);
  return true;
}

typedef enum { IPC_BASE_RUNTIME, IPC_BASE_HOME, IPC_BASE_TMP } IpcBaseKind;

static bool socket_path_fits(const char *base, const char *suffix) {
  size_t capacity = sizeof(((struct sockaddr_un *)0)->sun_path);
  size_t base_len = strlen(base);
  return base_len < capacity && strlen(suffix) < capacity - base_len;
}

static bool format_tmp_path(char *out, size_t size, const char *extension) {
  int written = snprintf(out, size, "/tmp/cdm_%u.%s", (unsigned)getuid(),
                         extension);
  return written >= 0 && (size_t)written < size;
}

/* Socket and lock must make the same runtime/home/tmp choice. */
static int get_ipc_base(char *out, size_t size, IpcBaseKind *kind) {
  const char *runtime_dir = getenv("CDM_RUNTIME_DIR");
  if (!runtime_dir || runtime_dir[0] != '/')
    runtime_dir = getenv("XDG_RUNTIME_DIR");
  const char *home = getenv("HOME");
  if (runtime_dir && runtime_dir[0] == '/' &&
      socket_path_fits(runtime_dir, "/cdm.sock")) {
    *kind = IPC_BASE_RUNTIME;
    int written = snprintf(out, size, "%s", runtime_dir);
    return written >= 0 && (size_t)written < size ? 0 : -1;
  }
  if (home && home[0] == '/' &&
      socket_path_fits(home, "/.local/share/cdm/ipc.sock")) {
    *kind = IPC_BASE_HOME;
    return join_path(out, size, home, "/.local/share") ? 0 : -1;
  }
  *kind = IPC_BASE_TMP;
  return join_path(out, size, "", "/tmp") ? 0 : -1;
}

/** Get user-isolated IPC socket path (XDG_RUNTIME_DIR,
 * ~/.local/share/cdm, or /tmp/cdm_UID.sock). */
static void get_socket_path(char *out, size_t out_size) {
  static char cached_path[1024] = {0};
  if (cached_path[0] != '\0') {
    strncpy(out, cached_path, out_size - 1);
    out[out_size - 1] = '\0';
    return;
  }

  char base[2048];
  IpcBaseKind kind;
  if (get_ipc_base(base, sizeof(base), &kind) != 0) {
    out[0] = '\0';
    return;
  }
  bool formatted = false;
  if (kind == IPC_BASE_RUNTIME)
    formatted = join_path(cached_path, sizeof(cached_path), base, "/cdm.sock");
  else if (kind == IPC_BASE_HOME)
    /* Probing clients must not create the new directory before migration. */
    formatted = join_path(cached_path, sizeof(cached_path), base,
                          "/cdm/ipc.sock");
  else
    formatted = format_tmp_path(cached_path, sizeof(cached_path), "sock");

  if (!formatted) {
    out[0] = '\0';
    return;
  }

  strncpy(out, cached_path, out_size - 1);
  out[out_size - 1] = '\0';
}

void ipc_socket_path(char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  get_socket_path(out, out_size);
}

int ipc_daemon_lock_acquire(IpcDaemonLock *fd_out) {
  if (!fd_out)
    return -1;
  *fd_out = -1;
  char path[2048];
  char base[2048];
  IpcBaseKind kind;
  if (get_ipc_base(base, sizeof(base), &kind) != 0 ||
      (kind == IPC_BASE_HOME && file_ensure_directory(base) != 0))
    return -1;
  if (kind == IPC_BASE_TMP) {
    if (!format_tmp_path(path, sizeof(path), "lock"))
      return -1;
  }
  else if (!join_path(path, sizeof(path), base, "/cdm.lock"))
    return -1;
  int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    LOG_ERROR("Daemon lock: open %s: %s", path, strerror(errno));
    return -1;
  }
  struct stat info;
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
      info.st_uid != getuid()) {
    LOG_ERROR("Daemon lock: unsafe file at %s", path);
    close(fd);
    return -1;
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    int saved_errno = errno;
    close(fd);
    if (saved_errno == EWOULDBLOCK || saved_errno == EAGAIN)
      return 1;
    LOG_ERROR("Daemon lock: flock %s: %s", path, strerror(saved_errno));
    return -1;
  }
  if (fchmod(fd, 0600) != 0) {
    LOG_ERROR("Daemon lock: chmod %s: %s", path, strerror(errno));
    close(fd);
    return -1;
  }
  *fd_out = fd;
  return 0;
}

void ipc_daemon_lock_release(IpcDaemonLock lock) {
  if (lock >= 0)
    close(lock);
}

bool ipc_daemon_shutdown_requested(void) { return false; }

int ipc_server_request_shutdown(void) {
  IpcProcessId pid;
  if (ipc_server_get_pid(&pid) != 1)
    return -1;
  return kill(pid, SIGTERM);
}
#else
static IpcWinEndpoint *g_win_endpoint;

void ipc_socket_path(char *out, size_t out_size) {
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(0);
  ipc_win_endpoint_path(endpoint, out, out_size);
  ipc_win_endpoint_destroy(endpoint);
}

int ipc_daemon_lock_acquire(IpcDaemonLock *lock_out) {
  return ipc_win_daemon_lock_acquire(0, lock_out);
}

int ipc_win_daemon_lock_acquire(uint32_t instance, IpcDaemonLock *lock_out) {
  if (!lock_out)
    return -1;
  *lock_out = IPC_INVALID_DAEMON_LOCK;
  if (g_win_endpoint)
    return 1;
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(instance);
  if (!endpoint)
    return -1;
  int result = ipc_win_singleton_acquire(endpoint);
  if (result) {
    ipc_win_endpoint_destroy(endpoint);
    return result;
  }
  g_win_endpoint = endpoint;
  *lock_out = endpoint;
  return 0;
}

void ipc_daemon_lock_release(IpcDaemonLock lock) {
  if (lock == g_win_endpoint)
    g_win_endpoint = NULL;
  ipc_win_endpoint_destroy(lock);
}

bool ipc_daemon_shutdown_requested(void) {
  return g_win_endpoint && ipc_win_shutdown_requested(g_win_endpoint);
}

int ipc_server_request_shutdown(void) {
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(0);
  bool ok = endpoint && ipc_win_request_shutdown(endpoint);
  ipc_win_endpoint_destroy(endpoint);
  return ok ? 0 : -1;
}

int ipc_read_exact(IpcConnection connection, void *buf, size_t len) {
  if (ipc_win_pipe_read(connection, buf, len, ipc_win_pipe_timeout(connection)))
    return 0;
  ipc_win_pipe_cancel(connection);
  return -1;
}

int ipc_write_exact(IpcConnection connection, const void *buf, size_t len) {
  if (ipc_win_pipe_write(connection, buf, len, ipc_win_pipe_timeout(connection)))
    return 0;
  ipc_win_pipe_cancel(connection);
  return -1;
}
#endif

static IpcConnection retain_connection(IpcConnection connection) {
#ifdef _WIN32
  return ipc_win_pipe_retain(connection);
#else
  return dup(connection);
#endif
}

static bool send_event(IpcConnection connection, const void *frame,
                       size_t size) {
#ifdef _WIN32
  return ipc_win_pipe_write(connection, frame, size, 0);
#else
  int flags = 0;
#if defined(MSG_NOSIGNAL)
  flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
  flags |= MSG_DONTWAIT;
#endif
  return send(connection, frame, size, flags) == (ssize_t)size;
#endif
}

/* Server state */
static IpcConnection g_listen_fd = IPC_INVALID_CONNECTION;
static IpcConnection g_client_fds[MAX_CLIENTS];
static int g_client_count = 0;
static bool g_client_subscribed[MAX_CLIENTS];
static bool g_client_v2_subscribed[MAX_CLIENTS];
static bool g_client_offers_subscribed[MAX_CLIENTS];
static bool g_client_youtube_subscribed[MAX_CLIENTS];
static uint32_t g_client_browser_download[MAX_CLIENTS];
static unsigned char g_client_header[MAX_CLIENTS][sizeof(MsgHeader)];
static size_t g_client_header_bytes[MAX_CLIENTS];
static dm_mutex_t g_client_mutex;
static once_flag g_client_mutex_once = ONCE_FLAG_INIT;
/* Set by a config mutation and flushed after the client poll loop, so a
 * broadcast's slow-subscriber cleanup cannot reshuffle the list being read. */
static bool g_config_broadcast_pending = false;

typedef struct {
  IpcBrowserOffer offer;
  uint32_t media_kind; // IPC poll thread owns offer metadata
  uint32_t offer_version; // 2 for legacy JSON offers, 3 for media selections
  uint32_t youtube_itag; // selected adaptive format; 0 for ordinary offers
  IpcBrowserSiteFormatV1 site_format;
  bool public_site;
  char media_selection[64]; // non-secret catalog identity; survives context clear
  RequestOptions context; // IPC-thread-owned until copied on confirmation
  time_t touched_at;
  bool duplicate;
} BrowserOfferSlot;

/* Only the daemon's IPC poll thread reads or mutates these slots. */
static BrowserOfferSlot g_browser_offers[MAX_BROWSER_OFFERS];
static const char *status_to_string(DownloadStatus s);
static float snapshot_progress(const DownloadRuntimeSnapshot *snapshot);
static void browser_broadcast_offer(const IpcBrowserOffer *offer);

static void browser_clear(void *data, size_t length) {
  volatile unsigned char *bytes = data;
  for (size_t i = 0; i < length; i++) bytes[i] = 0;
}

/* Owned by the IPC dispatcher. Only the first capture from the armed source
 * is consumed. A mismatching session lives here until confirmation or expiry. */
static struct {
  uint32_t id;
  int64_t until;
  char source[2049], candidate[2048], prefix[32];
  RequestOptions session;
  int result;
  bool captured;
} refresh_wait;

static void expire_refresh_wait(void) {
  if (refresh_wait.id && dm_monotonic_ms() >= refresh_wait.until)
    browser_clear(&refresh_wait, sizeof(refresh_wait));
}

static void browser_expire_offers(void) {
  expire_refresh_wait();
  time_t now = time(NULL);
  for (size_t i = 0; i < MAX_BROWSER_OFFERS; i++) {
    BrowserOfferSlot *slot = &g_browser_offers[i];
    if (!slot->offer.offer_id)
      continue;
    if (now - slot->touched_at <= BROWSER_OFFER_TTL_SECONDS)
      continue;
    if (slot->offer.state == IPC_BROWSER_CONFIRMED) {
      DownloadStatus status;
      if (queue_manager_get_status(slot->offer.download_id, &status) &&
          status != DOWNLOAD_DONE && status != DOWNLOAD_ERROR &&
          status != DOWNLOAD_CANCELED)
        continue;
    } else if (slot->offer.state == IPC_BROWSER_WAITING) {
      slot->offer.state = IPC_BROWSER_DISMISSED;
      browser_broadcast_offer(&slot->offer);
    }
    browser_clear(slot, sizeof(*slot));
  }
}

static BrowserOfferSlot *browser_find_offer(uint32_t id) {
  for (size_t i = 0; i < MAX_BROWSER_OFFERS; i++)
    if (id && g_browser_offers[i].offer.offer_id == id)
      return &g_browser_offers[i];
  return NULL;
}

static BrowserOfferSlot *browser_find_request(const char *request_id) {
  for (size_t i = 0; i < MAX_BROWSER_OFFERS; i++)
    if (g_browser_offers[i].offer.offer_id &&
        strcmp(g_browser_offers[i].offer.request_id, request_id) == 0)
      return &g_browser_offers[i];
  return NULL;
}

static uint32_t browser_random_id(void) {
#ifdef _WIN32
  uint32_t id;
  return BCryptGenRandom(NULL, (unsigned char *)&id, sizeof(id),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? id : 0;
#else
  int fd = open("/dev/urandom", O_RDONLY);
  if (fd < 0)
    return 0;
  uint32_t id = 0;
  ssize_t n = read(fd, &id, sizeof(id));
  close(fd);
  return n == (ssize_t)sizeof(id) ? id : 0;
#endif
}

static bool browser_json_string(const cJSON *root, const char *key,
                                char *out, size_t capacity, bool required) {
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
  if (!value && !required) {
    out[0] = '\0';
    return true;
  }
  if (!cJSON_IsString(value) || !value->valuestring ||
      (required && !value->valuestring[0]) ||
      strlen(value->valuestring) >= capacity)
    return false;
  strcpy(out, value->valuestring);
  return true;
}

static bool browser_header_valid(const char *value) {
  const unsigned char *p = (const unsigned char *)value;
  while (*p) {
    if (*p == '\r' || *p == '\n' || *p < 0x20 || *p == 0x7f) return false;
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

static bool browser_selection_id(const char *value, char kind, bool video) {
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

static bool browser_selection_json(const cJSON *root, char out[64]) {
  out[0] = '\0';
  const cJSON *selection = cJSON_GetObjectItemCaseSensitive(root, "selection");
  if (!selection) return true;
  if (!cJSON_IsObject(selection)) return false;
  const char *ids[3] = {"", "", ""};
  const char *keys[] = {"video", "audio", "subtitle"};
  const char kinds[] = {'v', 'a', 's'};
  for (const cJSON *field = selection->child; field; field = field->next) {
    int index = -1;
    for (int i = 0; i < 3; i++)
      if (field->string && strcmp(field->string, keys[i]) == 0) index = i;
    if (index < 0 || !cJSON_IsString(field) || !field->valuestring) return false;
    if (field->valuestring[0] &&
        !browser_selection_id(field->valuestring, kinds[index], index == 0))
      return false;
    ids[index] = field->valuestring;
  }
  int written = snprintf(out, 64, "%s%s%s%s%s", ids[0],
                         *ids[1] || *ids[2] ? "|" : "", ids[1],
                         *ids[2] ? "|" : "", ids[2]);
  return written >= 0 && written < 64;
}

static bool browser_append_header(const cJSON *root, const char *key,
                                  const char *name, RequestOptions *context) {
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
  if (!value) return true;
  if (!cJSON_IsString(value) || !value->valuestring ||
      !browser_header_valid(value->valuestring)) return false;
  if (!value->valuestring[0]) return true;
  size_t used = strlen(context->extra_headers), length = strlen(value->valuestring);
  size_t separator = used ? 1 : 0, needed = strlen(name) + 2 + length;
  if (separator + needed >= sizeof(context->extra_headers) - used) return false;
  int written = snprintf(context->extra_headers + used,
                         sizeof(context->extra_headers) - used, "%s%s: %s",
                         separator ? "\n" : "", name, value->valuestring);
  return written >= 0 && (size_t)written == separator + needed;
}

static bool browser_parse_offer(const char *json, IpcBrowserOffer *out,
                                 RequestOptions *context, uint32_t *media_kind,
                                 uint32_t *youtube_itag, bool media_v3) {
  /* cJSON strings have no length; reject escaped NUL in all offer fields. */
  for (const char *p = json; *p; p++) {
    if (*p == '\\' && p[1]) {
      if (p[1] == 'u' && strncmp(p + 2, "0000", 4) == 0)
        return false;
      p++;
    }
  }
  cJSON *root = cJSON_Parse(json);
  if (!root)
    return false;
  memset(out, 0, sizeof(*out));
  *media_kind = IPC_BROWSER_MEDIA_NONE;
  *youtube_itag = 0;
  const cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
  bool kind_valid = !kind;
  if (cJSON_IsString(kind) && context) {
    if (strcmp(kind->valuestring, "hls") == 0) *media_kind = IPC_BROWSER_MEDIA_HLS;
    else if (strcmp(kind->valuestring, "dash") == 0) *media_kind = IPC_BROWSER_MEDIA_DASH;
    else if (strcmp(kind->valuestring, "video") == 0) *media_kind = IPC_BROWSER_MEDIA_VIDEO;
    kind_valid = *media_kind != IPC_BROWSER_MEDIA_NONE;
  }
  bool valid = kind_valid && browser_json_string(root, "request_id", out->request_id,
                                   sizeof(out->request_id), true) &&
               browser_json_string(root, "url", out->url,
                                   sizeof(out->url), true) &&
               browser_json_string(root, "filename", out->filename,
                                   sizeof(out->filename), false) &&
               browser_json_string(root, "mime", out->mime,
                                   sizeof(out->mime), false) &&
               browser_json_string(root, "referrer", out->referrer,
                                   sizeof(out->referrer), false);
  if (context) {
    valid = valid &&
        browser_json_string(root, "cookie", context->cookie,
                             sizeof(context->cookie), false) &&
        browser_json_string(root, "user_agent", context->user_agent,
                             sizeof(context->user_agent), false) &&
        browser_json_string(root, "referer", context->referrer,
                             sizeof(context->referrer), false) &&
        browser_append_header(root, "origin", "Origin", context) &&
        browser_append_header(root, "accept", "Accept", context) &&
        browser_append_header(root, "authorization", "Authorization", context) &&
        browser_json_string(root, "hls_audio_url", context->hls_audio_url,
                            sizeof(context->hls_audio_url), false) &&
        browser_json_string(root, "youtube_sabr_url",
                             context->youtube_sabr_url,
                             sizeof(context->youtube_sabr_url), false) &&
        browser_json_string(root, "youtube_request",
                             context->youtube_request_b64,
                             sizeof(context->youtube_request_b64), false) &&
        browser_header_valid(context->cookie) &&
        browser_header_valid(context->user_agent) &&
        browser_header_valid(context->referrer);
    const cJSON *metadata = cJSON_GetObjectItemCaseSensitive(root, "media_metadata");
    if (metadata) {
      const cJSON *version = cJSON_GetObjectItemCaseSensitive(metadata, "version");
      valid = valid && *media_kind != IPC_BROWSER_MEDIA_NONE &&
          cJSON_IsObject(metadata) && cJSON_IsNumber(version) && version->valuedouble == 1 &&
          browser_json_string(metadata, "title", context->media_title,
                              sizeof(context->media_title), false) &&
          browser_json_string(metadata, "author", context->media_author,
                              sizeof(context->media_author), false) &&
          browser_json_string(metadata, "cover_base64", context->media_cover_base64,
                              sizeof(context->media_cover_base64), false) &&
          browser_header_valid(context->media_title) &&
          browser_header_valid(context->media_author);
    }
    const cJSON *height = cJSON_GetObjectItemCaseSensitive(root,
                                                           "youtube_height");
    if (height) {
      if (!cJSON_IsNumber(height) || height->valuedouble < 1 ||
          height->valuedouble > 4320 ||
          height->valuedouble != (double)(uint32_t)height->valuedouble)
        valid = false;
      else context->youtube_height = (uint32_t)height->valuedouble;
    }
    if (context->hls_audio_url[0] &&
        (!media_v3 || *media_kind != IPC_BROWSER_MEDIA_HLS ||
         !browser_header_valid(context->hls_audio_url) ||
         (strncmp(context->hls_audio_url, "https://", 8) != 0 &&
          strncmp(context->hls_audio_url, "http://", 7) != 0))) valid = false;
    bool has_youtube_session = context->youtube_sabr_url[0] &&
        context->youtube_request_b64[0] && context->youtube_height;
    if ((context->youtube_sabr_url[0] || context->youtube_request_b64[0] ||
         height) && (!has_youtube_session || *media_kind != IPC_BROWSER_MEDIA_VIDEO))
      valid = false;
    valid = valid && browser_selection_json(root, context->site_format_id);
    if ((!media_v3 && cJSON_GetObjectItemCaseSensitive(root, "selection")) ||
        (media_v3 && *media_kind != IPC_BROWSER_MEDIA_HLS &&
         *media_kind != IPC_BROWSER_MEDIA_DASH)) valid = false;
    context->browser_context = context->cookie[0] || context->user_agent[0] ||
        context->referrer[0] || context->extra_headers[0] || has_youtube_session;
    context->public_audio_context = context->hls_audio_url[0] && !context->browser_context;
    context->browser_context |= context->public_audio_context;
    // Dailymotion checks the player origin on public HLS requests. Accept
    // only origin-only values for this handoff, with no account or page data.
    if (media_v3 && *media_kind == IPC_BROWSER_MEDIA_HLS &&
        !context->referrer[0] &&
        (strcmp(out->referrer, "https://geo.dailymotion.com/") == 0 ||
         strcmp(out->referrer, "https://www.dailymotion.com/") == 0 ||
         strcmp(out->referrer, "https://dailymotion.com/") == 0))
      strcpy(context->referrer, out->referrer);
    /* Sensitive Referer must never travel in the raw popup reply. */
    memset(out->referrer, 0, sizeof(out->referrer));
    for (cJSON *field = root->child; field; field = field->next)
      if (field->string && cJSON_IsString(field) && field->valuestring &&
          (strcmp(field->string, "cookie") == 0 ||
           strcmp(field->string, "user_agent") == 0 ||
           strcmp(field->string, "referer") == 0 ||
           strcmp(field->string, "referrer") == 0 ||
           strcmp(field->string, "origin") == 0 ||
           strcmp(field->string, "accept") == 0 ||
           strcmp(field->string, "authorization") == 0 ||
           strcmp(field->string, "hls_audio_url") == 0 ||
           strcmp(field->string, "youtube_sabr_url") == 0 ||
           strcmp(field->string, "youtube_request") == 0))
        browser_clear(field->valuestring, strlen(field->valuestring));
  }
  if (cJSON_GetObjectItemCaseSensitive(root, "site_format_id") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_format_label") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_format_has_audio") ||
      cJSON_GetObjectItemCaseSensitive(root, "site_public_consent"))
    valid = false;
  const cJSON *youtube = cJSON_GetObjectItemCaseSensitive(root, "youtube_itag");
  if (youtube) {
    if (!cJSON_IsNumber(youtube) || youtube->valuedouble < 1 ||
        youtube->valuedouble > 100000 ||
        youtube->valuedouble != (double)(uint32_t)youtube->valuedouble ||
        *media_kind != IPC_BROWSER_MEDIA_VIDEO)
      valid = false;
    else
      *youtube_itag = (uint32_t)youtube->valuedouble;
  }
  const cJSON *total = cJSON_GetObjectItemCaseSensitive(root, "total_bytes");
  if (total) {
    if (!cJSON_IsNumber(total) || total->valuedouble < 0 ||
        total->valuedouble > 9007199254740991.0)
      valid = false;
    else
      out->total_bytes = (uint64_t)total->valuedouble;
  }
  if (valid && strncmp(out->url, "https://", 8) != 0 &&
      strncmp(out->url, "http://", 7) != 0)
    valid = false;
  if (*youtube_itag &&
      strncmp(out->url, "https://www.youtube.com/watch?v=", 32) != 0)
    valid = false;
  if (context && context->youtube_height && !*youtube_itag) valid = false;
#ifdef _WIN32
  if (valid && context && context->youtube_height)
    valid = youtube_browser_offer_valid(out->url, *youtube_itag, context);
#endif
  if (valid && out->filename[0] == '\0')
    path_filename_from_url(out->url, out->filename, sizeof(out->filename));
  if (valid && (strchr(out->filename, '/') || strchr(out->filename, '\\') ||
                strcmp(out->filename, ".") == 0 ||
                strcmp(out->filename, "..") == 0))
    valid = false;
  cJSON_Delete(root);
  return valid;
}

static IpcBrowserProgress browser_progress_snapshot(uint32_t id,
                                                    const char *error) {
  IpcBrowserProgress event = {.download_id = id};
  DownloadRuntimeSnapshot snapshot = {0};
  if (!queue_manager_get_runtime_snapshot(id, &snapshot)) {
    snprintf(event.status, sizeof(event.status), "NOT_FOUND");
    return event;
  }
  snprintf(event.status, sizeof(event.status), "%s",
           status_to_string(snapshot.status));
  if (snapshot.status == DOWNLOAD_ACTIVE && snapshot.finishing)
    snprintf(event.status, sizeof(event.status), "FINISHING");
  event.total_bytes = snapshot.total_size;
  memcpy(event.dest_path, snapshot.dest_path, sizeof(event.dest_path));
  if (snapshot.status == DOWNLOAD_ACTIVE ||
      (!snapshot.address_expired && snapshot.media_kind != DOWNLOAD_MEDIA_NONE))
    event.bytes_received = snapshot.bytes_downloaded;
  else if (snapshot.status == DOWNLOAD_DONE)
    event.bytes_received = snapshot.total_size ? snapshot.total_size
                                               : snapshot.bytes_downloaded;
  else {
    for (int i = 0; i < snapshot.chunk_count; i++)
      event.bytes_received += snapshot.chunks[i].bytes_done;
  }
  event.progress = snapshot_progress(&snapshot);
  if (snapshot.status == DOWNLOAD_DONE)
    event.progress = 1.0f;
  if (error)
    snprintf(event.error, sizeof(event.error), "%s", error);
  /* Polling clients pass no event text; keep the stored failure reason. */
  if (snapshot.status == DOWNLOAD_ERROR) {
    char detail[sizeof(event.error)] = {0};
    if (queue_manager_get_error(id, detail, sizeof(detail)) && detail[0])
      memcpy(event.error, detail, sizeof(event.error));
  }
  return event;
}

static void initialize_client_mutex(void) { dm_mutex_init(&g_client_mutex); }

/* Internal helpers */

static const char *status_to_string(DownloadStatus s) {
  switch (s) {
  case DOWNLOAD_QUEUED:
    return "QUEUED";
  case DOWNLOAD_ACTIVE:
    return "ACTIVE";
  case DOWNLOAD_PAUSED:
    return "PAUSED";
  case DOWNLOAD_DONE:
    return "DONE";
  case DOWNLOAD_ERROR:
    return "ERROR";
  case DOWNLOAD_CANCELED:
    return "CANCELED";
  default:
    return "UNKNOWN";
  }
}

/** Send a length‑prefixed string. */
static int write_string(IpcConnection fd, const char *s) {
  uint32_t len = s ? (uint32_t)strlen(s) : 0;
  if (ipc_write_exact(fd, &len, sizeof(len)) != 0)
    return -1;
  return len ? ipc_write_exact(fd, s, len) : 0;
}

/**
 * Receive a length‑prefixed string (max `max_len` bytes including NUL).
 *
 * If the incoming string length exceeds `max_len - 1`, all bytes are drained
 * from the wire so that subsequent messages remain synchronized, but the
 * field is rejected instead of silently truncated.
 *
 * @return 0 on success, -1 on read error or connection closed.
 */
static int read_string(IpcConnection fd, char *out, size_t max_len) {
  if (!out || max_len == 0)
    return -1;

  uint32_t len = 0;
  if (ipc_read_exact(fd, &len, sizeof(len)) != 0) {
    out[0] = '\0';
    return -1;
  }

  size_t to_read = (len >= max_len) ? (max_len - 1) : (size_t)len;
  if (to_read > 0) {
    if (ipc_read_exact(fd, out, to_read) != 0) {
      out[0] = '\0';
      return -1;
    }
  }
  out[to_read] = '\0';

  bool oversized = (size_t)len >= max_len;
  if (oversized) {
    size_t excess = (size_t)len - to_read;
    char dummy[256];
    while (excess > 0) {
      size_t chunk = (excess < sizeof(dummy)) ? excess : sizeof(dummy);
      if (ipc_read_exact(fd, dummy, chunk) != 0)
        return -1;
      excess -= chunk;
    }
  }

  return oversized ? -1 : 0;
}

/** Remove a client from the array and compact. */
static void remove_client(int index) {
#ifdef _WIN32
  ipc_win_pipe_cancel(g_client_fds[index]);
#endif
  ipc_client_disconnect(g_client_fds[index]);
  for (int i = index; i < g_client_count - 1; i++) {
    g_client_fds[i] = g_client_fds[i + 1];
    g_client_subscribed[i] = g_client_subscribed[i + 1];
    g_client_v2_subscribed[i] = g_client_v2_subscribed[i + 1];
    g_client_offers_subscribed[i] = g_client_offers_subscribed[i + 1];
    g_client_youtube_subscribed[i] = g_client_youtube_subscribed[i + 1];
    g_client_browser_download[i] = g_client_browser_download[i + 1];
    g_client_header_bytes[i] = g_client_header_bytes[i + 1];
    memcpy(g_client_header[i], g_client_header[i + 1], sizeof(MsgHeader));
  }
  g_client_fds[g_client_count - 1] = IPC_INVALID_CONNECTION;
  g_client_subscribed[g_client_count - 1] = false;
  g_client_v2_subscribed[g_client_count - 1] = false;
  g_client_offers_subscribed[g_client_count - 1] = false;
  g_client_youtube_subscribed[g_client_count - 1] = false;
  g_client_browser_download[g_client_count - 1] = 0;
  g_client_header_bytes[g_client_count - 1] = 0;
  g_client_count--;
}

typedef struct {
  IpcConnection client_fd;
  bool show_expiry;
} ListResponseContext;

typedef struct {
  DbDownloadRow *rows;
  int count;
} PageCollectContext;

static int collect_download_row(const DbDownloadRow *row, void *ctx) {
  PageCollectContext *page = ctx;
  page->rows[page->count++] = *row;
  return 0;
}

static float snapshot_progress(const DownloadRuntimeSnapshot *snapshot) {
  if (snapshot->total_size == 0)
    return 0.0f;

  bool live_bytes = snapshot->status == DOWNLOAD_ACTIVE ||
                    (!snapshot->address_expired && snapshot->media_kind != DOWNLOAD_MEDIA_NONE);
  uint64_t done = live_bytes ? snapshot->bytes_downloaded : 0;
  if (!live_bytes) {
    for (int i = 0; i < snapshot->chunk_count; i++)
      done += snapshot->chunks[i].bytes_done;
  }
  double fraction = (double)done / (double)snapshot->total_size;
  return (float)(fraction > 1.0 ? 1.0 : fraction);
}

static int send_download_row(const DbDownloadRow *row, void *ctx) {
  ListResponseContext *response = (ListResponseContext *)ctx;
  char status[16];
  float progress = 0.0f;
  DownloadRuntimeSnapshot snapshot;
  bool live = queue_manager_get_runtime_snapshot(row->id, &snapshot);

  if (live) {
    strncpy(status, status_to_string(snapshot.status), sizeof(status) - 1);
    status[sizeof(status) - 1] = '\0';
    if (response->show_expiry && snapshot.address_expired) strcpy(status, "Address expired");
    progress = snapshot_progress(&snapshot);
  } else {
    strncpy(status, row->status, sizeof(status) - 1);
    status[sizeof(status) - 1] = '\0';
  }

  if (strcmp(status, "DONE") == 0)
    progress = 1.0f;

  if (ipc_write_exact(response->client_fd, &row->id, sizeof(row->id)) != 0)
    return -1;
  write_string(response->client_fd, row->url);
  write_string(response->client_fd, row->dest_path);
  write_string(response->client_fd, status);
  return ipc_write_exact(response->client_fd, &progress, sizeof(progress));
}

static void send_command_result(IpcConnection client_fd, IpcResult result) {
  uint8_t wire_result = (uint8_t)result;
  ipc_write_exact(client_fd, &wire_result, sizeof(wire_result));
}

/** Write a length-prefixed JSON reply (config get/set). */
static void send_json_reply(IpcConnection client_fd, const char *json) {
  if (!json)
    return;
  size_t length = strlen(json);
  if (length > IPC_MAX_FRAME_SIZE)
    return;
  uint32_t wire_length = (uint32_t)length;
  if (ipc_write_exact(client_fd, &wire_length, sizeof(wire_length)) == 0)
    ipc_write_exact(client_fd, json, length);
}

/* Update checks run on a short-lived worker so a slow feed never blocks the
 * scheduler tick or another IPC command. A duplicated socket keeps the reply
 * valid even if the client disconnects and its fd is reused. */
typedef struct {
  IpcConnection client_fd;
  bool force;
} UpdateCheckJob;

static _Atomic bool g_update_check_active = false;
static atomic_uint g_update_check_workers;
static _Atomic bool g_update_install_active = false;
static _Atomic(const char *) g_update_phase = "";
static atomic_uint g_update_progress;
static atomic_int_fast64_t g_update_restart_at;
static char g_update_error[256];

static void update_status(DownloadManagerConfig *config, CdmUpdateResult *result) {
  config_get(config);
  cdm_update_status_snapshot(config, CDM_VERSION, result);
  const char *phase = atomic_load(&g_update_phase);
  if (phase[0])
    snprintf(result->phase, sizeof(result->phase), "%s", phase);
  result->progress = atomic_load(&g_update_progress);
  if (strcmp(phase, "failed") == 0) {
    dm_mutex_lock(&g_client_mutex);
    snprintf(result->error, sizeof(result->error), "%s", g_update_error);
    dm_mutex_unlock(&g_client_mutex);
  }
}

static void update_progress(const char *phase, unsigned progress, void *context) {
  (void)context;
  atomic_store(&g_update_progress, progress);
  atomic_store(&g_update_phase, phase);
}

static int update_install_worker(void *arg) {
  bool download_only = arg != NULL;
  DownloadManagerConfig config;
  config_get(&config);
  CdmUpdateInstallOptions options = {.download_only = download_only,
                                     .restart = !download_only,
                                     .reopen = !download_only,
                                     .wait_pid = (unsigned long)dm_current_process_id()};
  CdmUpdateResult result;
  bool ok = cdm_update_install(&config, CDM_VERSION, &options,
                                update_progress, NULL, &result);
  dm_mutex_lock(&g_client_mutex);
  snprintf(g_update_error, sizeof(g_update_error), "%s", result.error);
  dm_mutex_unlock(&g_client_mutex);
  const char *phase = ok ? (download_only ? "" : "restarting") : "failed";
  update_progress(phase, 0, NULL);
  update_status(&config, &result);
  char *json = cdm_update_result_json(&result);
  if (json)
    ipc_broadcast_update_available(json);
  cdm_update_result_json_free(json);
  if (ok && !download_only)
    /* Let polling clients observe the handoff before closing IPC. */
    atomic_store(&g_update_restart_at, dm_monotonic_ms() + 750);
  atomic_store(&g_update_install_active, false);
  return 0;
}

static bool start_update_install(bool download_only) {
  bool expected = false;
  if (strcmp(atomic_load(&g_update_phase), "restarting") == 0 ||
      !atomic_compare_exchange_strong(&g_update_install_active, &expected, true))
    return false;
  update_progress("checking", 0, NULL);
  dm_thread_t thread;
  if (dm_thread_create(&thread, update_install_worker,
                       download_only ? &g_update_install_active : NULL) != 0) {
    update_progress("", 0, NULL);
    atomic_store(&g_update_install_active, false);
    return false;
  }
  dm_thread_detach(&thread);
  return true;
}

static void announce_update(const CdmUpdateResult *result, const char *json) {
  if (!result->available || !result->notify)
    return;
  if (json)
    ipc_broadcast_update_available(json);
  char title[128];
  snprintf(title, sizeof(title), "cdm %s is available", result->latest_version);
  char body[512];
  if (result->managed)
    snprintf(body, sizeof(body),
             "You are running %s. Update with: %s", result->current_version,
             cdm_install_source_update_command(result->install_source));
  else
    snprintf(body, sizeof(body),
             "You are running %s. Open cdm to review the release.",
             result->current_version);
  dm_notify_send(title, body, DM_NOTIFY_INFO);
}

static int update_check_worker(void *arg) {
  UpdateCheckJob *job = arg;
  DownloadManagerConfig config;
  config_get(&config);
  CdmUpdateResult result;
  (void)cdm_update_check_run(&config, CDM_VERSION, job->force, &result);
  char *json = cdm_update_result_json(&result);
  /* Publish the completed check before another request can start. */
  announce_update(&result, json);
  atomic_store(&g_update_check_active, false);
  if (json)
    send_json_reply(job->client_fd, json);
  cdm_update_result_json_free(json);
  ipc_client_disconnect(job->client_fd);
  free(job);
  atomic_fetch_sub(&g_update_check_workers, 1);
  return 0;
}

/** Start a detached check; the caller owns `client_fd` until this succeeds. */
static bool start_update_check(IpcConnection client_fd, bool force) {
  bool expected = false;
  if (!atomic_compare_exchange_strong(&g_update_check_active, &expected, true))
    return false;
  UpdateCheckJob *job = malloc(sizeof(*job));
  if (!job) {
    atomic_store(&g_update_check_active, false);
    return false;
  }
  job->client_fd = client_fd;
  job->force = force;
  dm_thread_t thread;
  atomic_fetch_add(&g_update_check_workers, 1);
  if (dm_thread_create(&thread, update_check_worker, job) != 0) {
    atomic_fetch_sub(&g_update_check_workers, 1);
    atomic_store(&g_update_check_active, false);
    free(job);
    return false;
  }
  dm_thread_detach(&thread);
  return true;
}

static bool queue_ipc_valid(const Queue *queue) {
  return queue && queue->priority >= 0 && queue->priority <= 1000 &&
         queue->max_concurrent >= 0 && queue->max_concurrent <= 64 &&
         queue->name[0] && memchr(queue->name, 0, sizeof(queue->name)) &&
         memchr(queue->schedule_start, 0, sizeof(queue->schedule_start)) &&
         memchr(queue->schedule_stop, 0, sizeof(queue->schedule_stop)) &&
         memchr(queue->post_action, 0, sizeof(queue->post_action)) &&
         memchr(queue->post_action_arg, 0, sizeof(queue->post_action_arg));
}

static bool optional_category_id(const cJSON *root, uint32_t *id) {
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "category_id");
  if (!value)
    return true;
  if (!cJSON_IsNumber(value) || value->valuedouble < 1 ||
      value->valuedouble > UINT32_MAX ||
      value->valuedouble != (double)(uint32_t)value->valuedouble)
    return false;
  *id = (uint32_t)value->valuedouble;
  return true;
}

static bool prepare_category_destination(const char *dest, RequestOptions *opts,
                                         bool auto_directory, bool auto_filename,
                                         char *routed, size_t capacity,
                                         const char **requested) {
  Category category;
  if (!category_resolve(path_last_component(dest), opts->category_mime,
                        opts->category_id, &category))
    return false;
  ConfigCategories config;
  config_get_categories(&config);
  *requested = dest;
  if (!auto_directory || !config.auto_route)
    return true;
  /* HTTP response headers can supply a better filename or a MIME hint. */
  if (auto_filename && !strpbrk(category.default_dir, "/\\:")) {
    opts->auto_category_directory = true;
    return true;
  }
  if (!category.default_dir[0])
    return true;
  if (!category_destination(dest, path_last_component(dest), &category, routed, capacity))
    return false;
  *requested = routed;
  return true;
}

static uint32_t reserve_download(const char *url, const char *dest,
                                 const RequestOptions *opts,
                                 bool auto_filename) {
  char unique_dest[IPC_MAX_PATH_LEN];
  uint32_t id = 0;
  for (unsigned int attempt = 0; attempt < 1000000; attempt++) {
    if (!path_make_unique_available(dest, NULL, unique_dest, sizeof(unique_dest),
                                    db_destination_exists))
      break;
#ifdef _WIN32
    if ((opts->media_kind == DOWNLOAD_MEDIA_HLS || opts->media_kind == DOWNLOAD_MEDIA_DASH ||
         (opts->media_kind == DOWNLOAD_MEDIA_VIDEO && opts->site_format_id[0])) &&
        !media_job_path_allowed(unique_dest, opts->media_kind))
      break;
#endif
    id = auto_filename ? queue_manager_add_auto(url, unique_dest, opts)
                       : queue_manager_add(url, unique_dest, opts);
    if (id == 0)
      break;
    Download *download = queue_manager_find_by_id(id);
    if (!download)
      return 0;
#ifdef _WIN32
    int claim = file_download_reserve(unique_dest, 0, &download->file_identity);
#else
    int claim = file_preallocate(unique_dest, 0);
#endif
    if (claim == 0) {
      download->reserved_file = true;
#ifdef _WIN32
      download->has_file_identity = true;
      int saved = db_insert_owned_download(id, url, unique_dest, opts, auto_filename,
                                          &download->file_identity);
#else
      int saved = auto_filename
                      ? db_insert_reserved_download_auto(id, url, unique_dest,
                                                         opts)
                      : db_insert_reserved_download(id, url, unique_dest, opts);
#endif
      if (saved == 0)
        break;
#ifdef _WIN32
      (void)file_download_remove_owned(unique_dest, &download->file_identity);
#else
      file_remove(unique_dest);
#endif
    }
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    queue_manager_forget_locked(id);
    dm_mutex_unlock(mutex);
    id = 0;
    if (claim != -2)
      break;
  }
  if (id != 0 && strcmp(unique_dest, dest) != 0)
    LOG_INFO("Selected unique destination '%s'", unique_dest);
  return id;
}

static bool browser_http_file_offer(const BrowserOfferSlot *slot) {
  return slot->media_kind == IPC_BROWSER_MEDIA_NONE ||
         (slot->media_kind == IPC_BROWSER_MEDIA_VIDEO && !slot->youtube_itag);
}

static IpcAddResponse confirm_browser_offer(uint32_t offer_id, const char *dest,
                                            const char *selection,
                                            bool media_confirmation,
                                            bool auto_filename,
                                            uint32_t category_id,
                                            bool auto_directory) {
  IpcAddResponse response = {.result = IPC_RESULT_ERROR, .id = 0};
  BrowserOfferSlot *slot = browser_find_offer(offer_id);
  if (!slot) return response;
  if (slot->offer.state == IPC_BROWSER_CONFIRMED) {
    if (media_confirmation &&
        strcmp(slot->media_selection, selection ? selection : "") != 0)
      return response;
    response.id = slot->offer.download_id;
    response.result = slot->duplicate ? IPC_RESULT_REJECTED : IPC_RESULT_OK;
    return response;
  }
  if (slot->offer.state != IPC_BROWSER_WAITING ||
      (media_confirmation && slot->offer_version != 3) ||
      (!media_confirmation && slot->offer_version == 3)) return response;

  RequestOptions opts = slot->context;
  opts.media_kind = (DownloadMediaKind)slot->media_kind;
  opts.category_id = category_id;
  snprintf(opts.category_mime, sizeof(opts.category_mime), "%s",
           slot->offer.mime[0] ? slot->offer.mime :
           opts.media_kind != DOWNLOAD_MEDIA_NONE ? "video/unknown" : "");
  if (media_confirmation) {
    int count = snprintf(opts.site_format_id, sizeof(opts.site_format_id),
                         "%s", selection ? selection : "");
    if (count < 0 || (size_t)count >= sizeof(opts.site_format_id)) {
      browser_clear(&opts, sizeof(opts));
      return response;
    }
  }
  char rendition_path[IPC_MAX_PATH_LEN];
  const char *extension = opts.media_kind == DOWNLOAD_MEDIA_HLS
                             ? hls_selection_extension(opts.site_format_id) : NULL;
  if (extension) {
    const char *leaf = dest;
    for (const char *p = dest; *p; ++p)
      if (*p == '/' || *p == '\\')
        leaf = p + 1;
    const char *dot = strrchr(leaf, '.');
    size_t stem = dot && dot != leaf ? (size_t)(dot - dest) : strlen(dest);
    if (stem + strlen(extension) >= sizeof(rendition_path)) {
      browser_clear(&opts, sizeof(opts));
      return response;
    }
    memcpy(rendition_path, dest, stem);
    strcpy(rendition_path + stem, extension);
    dest = rendition_path;
  }
  if (slot->youtube_itag) {
    int count = snprintf(opts.site_format_id, sizeof(opts.site_format_id),
                         "%u", slot->youtube_itag);
    if (count < 0 || (size_t)count >= sizeof(opts.site_format_id)) {
      browser_clear(&opts, sizeof(opts));
      return response;
    }
    opts.site_format_has_audio = true;
  }
  if (browser_http_file_offer(slot) || slot->youtube_itag)
    opts.browser_expected_size = slot->offer.total_bytes;
  if (!opts.referrer[0]) strcpy(opts.referrer, slot->offer.referrer);

  char normalized[IPC_MAX_URL_LEN];
  uint32_t download_id = 0;
  int found = 0;
  if (url_normalize(slot->offer.url, normalized, sizeof(normalized)))
    found = db_find_active_by_url(normalized, &download_id);
  if (found == 1) {
    DownloadMediaKind existing_kind = DOWNLOAD_MEDIA_NONE;
    bool existing_site = false, existing_has_audio = false;
    char existing_format[64] = {0};
    bool have_kind = queue_manager_get_media_kind(download_id, &existing_kind);
    bool have_site = queue_manager_get_site_grab(download_id, &existing_site);
    bool have_format = queue_manager_get_site_format(
        download_id, existing_format, &existing_has_audio);
    bool different_format = strcmp(existing_format, opts.site_format_id) != 0;
    if (have_kind && have_site && have_format && different_format &&
        !existing_site && existing_kind == opts.media_kind &&
        (slot->youtube_itag || slot->offer_version == 3)) {
      found = 0;
      download_id = 0;
    } else if (!have_kind || !have_site || !have_format || existing_site ||
               different_format ||
               ((existing_kind == DOWNLOAD_MEDIA_HLS ||
                 existing_kind == DOWNLOAD_MEDIA_DASH ||
                 opts.media_kind == DOWNLOAD_MEDIA_HLS ||
                 opts.media_kind == DOWNLOAD_MEDIA_DASH) &&
                existing_kind != opts.media_kind)) {
      found = -1;
      download_id = 0;
    }
  }
  if (found == 0) {
    char routed[IPC_MAX_PATH_LEN];
    const char *requested;
    bool rename = auto_filename && browser_http_file_offer(slot);
    if (prepare_category_destination(dest, &opts, auto_directory, rename,
                                     routed, sizeof(routed), &requested))
      download_id = reserve_download(slot->offer.url, requested, &opts, rename);
  }
  int refresh_result = found == 1
      ? queue_manager_refresh_browser_context(download_id, &opts) : 0;
  bool refreshed = refresh_result == 1;
  if (refresh_result < 0) download_id = 0;
  browser_clear(&opts, sizeof(opts));
  if (download_id) {
    browser_clear(&slot->context, sizeof(slot->context));
    slot->duplicate = found == 1 && !refreshed;
    if (media_confirmation)
      snprintf(slot->media_selection, sizeof(slot->media_selection), "%s",
               selection ? selection : "");
    slot->offer.download_id = download_id;
    slot->offer.state = IPC_BROWSER_CONFIRMED;
    slot->touched_at = time(NULL);
    response.id = download_id;
    response.result = slot->duplicate ? IPC_RESULT_REJECTED : IPC_RESULT_OK;
    LOG_INFO("Browser offer %u confirmed as download %u", offer_id, download_id);
  }
  return response;
}

typedef struct MediaInfoJob {
  IpcConnection client_fd;
  uint32_t offer_id, offer_version, media_kind;
  char url[IPC_MAX_URL_LEN];
  RequestOptions context;
  char dest[IPC_MAX_PATH_LEN];
  bool auto_filename, auto_directory;
  bool selection_valid;
  unsigned generation;
  struct MediaInfoJob *next;
} MediaInfoJob;

/* The IPC poll thread owns queue admission. Workers only fetch and validate. */
static MediaInfoJob *g_manifest_add_completed;
static unsigned g_manifest_generation; // protected by g_client_mutex
static atomic_uint g_manifest_workers;

static cJSON *media_info_envelope(uint32_t offer_id, uint32_t offer_version,
                                  const char *status) {
  cJSON *root = cJSON_CreateObject();
  if (!root) return NULL;
  cJSON *variants = cJSON_AddArrayToObject(root, "variants");
  cJSON *audio = cJSON_AddArrayToObject(root, "audio");
  cJSON *subtitles = cJSON_AddArrayToObject(root, "subtitles");
  cJSON *capabilities = cJSON_AddObjectToObject(root, "capabilities");
  if (!variants || !audio || !subtitles || !capabilities ||
      !cJSON_AddBoolToObject(root, "ok", true) ||
      !cJSON_AddNumberToObject(root, "version", 1) ||
      !cJSON_AddNumberToObject(root, "offer_id", offer_id) ||
      !cJSON_AddNumberToObject(root, "offer_version", offer_version) ||
      !cJSON_AddStringToObject(root, "status", status) ||
      !cJSON_AddBoolToObject(capabilities, "alternate_audio", false) ||
      !cJSON_AddBoolToObject(capabilities, "subtitles", false)) {
    cJSON_Delete(root);
    return NULL;
  }
  return root;
}

static bool media_info_track(cJSON *array, const char *id, const char *label,
                             uint64_t bandwidth, uint64_t width, uint64_t height,
                             const char *codecs, const char *language,
                             bool supported) {
  cJSON *track = cJSON_CreateObject();
  return track &&
         cJSON_AddStringToObject(track, "id", id) &&
         cJSON_AddStringToObject(track, "label", label) &&
         cJSON_AddNumberToObject(track, "bandwidth", (double)bandwidth) &&
         cJSON_AddNumberToObject(track, "width", (double)width) &&
         cJSON_AddNumberToObject(track, "height", (double)height) &&
         cJSON_AddStringToObject(track, "codecs", codecs ? codecs : "") &&
         cJSON_AddStringToObject(track, "language", language ? language : "") &&
         cJSON_AddBoolToObject(track, "supported", supported) &&
         cJSON_AddItemToArray(array, track);
}

static void media_info_json_reply(IpcConnection client_fd, cJSON *root) {
  if (!root) {
    send_json_reply(client_fd,
        "{\"ok\":false,\"status\":\"error\",\"error\":\"out of memory\"}");
    return;
  }
  char *json = cJSON_PrintUnformatted(root);
  if (!json || strlen(json) > IPC_MAX_FRAME_SIZE) {
    cJSON_free(json);
    cJSON_Delete(root);
    send_json_reply(client_fd,
        "{\"ok\":false,\"status\":\"error\",\"error\":\"media catalog exceeds the IPC limit\"}");
    return;
  }
  send_json_reply(client_fd, json);
  cJSON_free(json);
  cJSON_Delete(root);
}

static cJSON *media_info_status(uint32_t offer_id, uint32_t offer_version,
                               const char *status, const char *error) {
  cJSON *root = media_info_envelope(offer_id, offer_version, status);
  if (root && error) cJSON_AddStringToObject(root, "error", error);
  return root;
}

static void media_info_simple(IpcConnection client_fd, uint32_t offer_id,
                              uint32_t offer_version, const char *status,
                              const char *error) {
  media_info_json_reply(client_fd,
                        media_info_status(offer_id, offer_version, status, error));
}

static void media_info_hls(cJSON *root, const HlsPlaylist *playlist) {
  if (!playlist->is_master) return;
  cJSON *videos = cJSON_GetObjectItemCaseSensitive(root, "variants");
  cJSON *audio = cJSON_GetObjectItemCaseSensitive(root, "audio");
  cJSON *subtitles = cJSON_GetObjectItemCaseSensitive(root, "subtitles");
  for (size_t i = 0; i < playlist->variant_count; i++) {
    const HlsVariant *variant = &playlist->variants[i];
    char id[48], label[160];
    snprintf(id, sizeof(id), "v%zu.%llu", i,
             (unsigned long long)variant->bandwidth);
    if (variant->height)
      snprintf(label, sizeof(label), "%up · %.1f Mbps · %.96s", variant->height,
               (double)variant->bandwidth / 1000000.0, variant->codecs);
    else
      snprintf(label, sizeof(label), "%llu kbps · %.96s",
               (unsigned long long)(variant->bandwidth / 1000), variant->codecs);
    media_info_track(videos, id, label, variant->bandwidth, variant->width,
                     variant->height, variant->codecs, "", true);
  }
  const HlsRendition *groups[] = {playlist->audio_renditions,
                                  playlist->subtitle_renditions};
  size_t counts[] = {playlist->audio_rendition_count,
                     playlist->subtitle_rendition_count};
  cJSON *arrays[] = {audio, subtitles};
  for (size_t kind = 0; kind < 2; kind++)
    for (size_t i = 0; i < counts[kind]; i++) {
      const HlsRendition *rendition = &groups[kind][i];
      char id[24];
      snprintf(id, sizeof(id), "%c%zu", kind ? 's' : 'a', i);
      media_info_track(arrays[kind], id, rendition->name, 0, 0, 0, "",
                       rendition->language, true);
    }
  cJSON *capabilities = cJSON_GetObjectItemCaseSensitive(root, "capabilities");
  cJSON_SetBoolValue(cJSON_GetObjectItemCaseSensitive(capabilities, "alternate_audio"),
                     playlist->audio_rendition_count != 0);
  cJSON_SetBoolValue(cJSON_GetObjectItemCaseSensitive(capabilities, "subtitles"),
                     playlist->subtitle_rendition_count != 0);
}

static void media_info_dash(cJSON *root, const DashManifest *manifest) {
  cJSON *videos = cJSON_GetObjectItemCaseSensitive(root, "variants");
  cJSON *audio = cJSON_GetObjectItemCaseSensitive(root, "audio");
  cJSON *subtitles = cJSON_GetObjectItemCaseSensitive(root, "subtitles");
  for (size_t i = 0; i < manifest->video_catalog_count; i++) {
    const DashRepresentation *entry = &manifest->video_catalog[i];
    char id[48], label[160];
    snprintf(id, sizeof(id), "v%zu.%llu", i,
             (unsigned long long)entry->bandwidth);
    if (entry->height)
      snprintf(label, sizeof(label), "%up · %.1f Mbps · %.96s", (unsigned)entry->height,
               (double)entry->bandwidth / 1000000.0, entry->codecs);
    else
      snprintf(label, sizeof(label), "%llu kbps · %.96s",
               (unsigned long long)(entry->bandwidth / 1000), entry->codecs);
    media_info_track(videos, id, label, entry->bandwidth, entry->width,
                     entry->height, entry->codecs, entry->language, true);
  }
  for (size_t i = 0; i < manifest->audio_catalog_count; i++) {
    const DashRepresentation *entry = &manifest->audio_catalog[i];
    char id[24], label[160];
    snprintf(id, sizeof(id), "a%zu", i);
    snprintf(label, sizeof(label), "%s · %llu kbps",
             entry->language[0] ? entry->language : "Audio",
             (unsigned long long)(entry->bandwidth / 1000));
    media_info_track(audio, id, label, entry->bandwidth, 0, 0, entry->codecs,
                     entry->language, true);
  }
  for (size_t i = 0; i < manifest->text_catalog_count; i++) {
    const DashRepresentation *entry = &manifest->text_catalog[i];
    char id[24], label[160];
    snprintf(id, sizeof(id), "s%zu", i);
    snprintf(label, sizeof(label), "%s",
             entry->language[0] ? entry->language : "Subtitles");
    bool supported = dash_subtitle_supported(entry);
    media_info_track(subtitles, id, label, entry->bandwidth, 0, 0,
                     entry->codecs, entry->language, supported);
    if (supported) {
      cJSON *capabilities = cJSON_GetObjectItemCaseSensitive(root, "capabilities");
      cJSON *flag = cJSON_GetObjectItemCaseSensitive(capabilities, "subtitles");
      cJSON_SetBoolValue(flag, true);
    }
  }
}

static cJSON *load_media_catalog(MediaInfoJob *job) {
  unsigned char *buffer = malloc(HLS_MAX_PLAYLIST_BYTES + 1);
  if (!buffer)
    return NULL;

  bool direct = job->offer_id == 0;
  const char *selection = job->context.site_format_id;
  const char *status = "ready";
  const char *message = NULL;
  Download download = {0};
  download.request = &job->context;
  download.requires_browser_context = job->context.browser_context;
  snprintf(download.url, sizeof(download.url), "%s", job->url);
  char base[HLS_URL_MAX], fingerprint[65];
  size_t length = 0;
  int fetched = hls_fetch_manifest(&download, buffer, HLS_MAX_PLAYLIST_BYTES,
                                   &length, base, fingerprint);

  cJSON *root = NULL;
  if (fetched != 0) {
    status = "error";
    message = direct ? "Could not load the manifest. Check the URL and request options."
        : fetched == -10
            ? "The video server refused the request. Reload the video and try again."
            : "Could not load the video. Keep it playing and try again.";
  } else if (job->media_kind == IPC_BROWSER_MEDIA_HLS) {
    HlsPlaylist playlist = {0};
    HlsResult parsed = hls_parse((char *)buffer, length, base, &playlist, NULL, 0);
    if (parsed != HLS_OK) {
      status = parsed == HLS_UNSUPPORTED ? "unsupported" : "error";
      message = "HLS catalog is unsupported";
    } else if (!direct && !playlist.is_master && !playlist.end_list) {
      status = "unsupported";
      message = "Live HLS downloads are unsupported";
    } else if (*selection && hls_select_variant(&playlist, selection, NULL, 0) != HLS_OK) {
      status = "error";
      message = direct ? "The selected HLS tracks are unavailable together."
                       : "The selected video quality is no longer available";
    } else {
      status = playlist.is_master ? "ready" : "automatic";
      root = media_info_envelope(job->offer_id, job->offer_version, status);
      if (root) {
        cJSON_AddBoolToObject(root, "mp4_output", true);
        media_info_hls(root, &playlist);
      }
    }
    hls_playlist_free(&playlist);
  } else {
    DashManifest manifest = {0};
    DashResult parsed = dash_parse_selected((char *)buffer, length, base,
                                            selection, &manifest, NULL, 0);
    if (parsed != DASH_OK) {
      status = parsed == DASH_UNSUPPORTED ? "unsupported" : "error";
      message = direct && *selection ? "The selected DASH tracks are unavailable or unsupported."
                                     : "DASH catalog is unsupported";
    } else {
      root = media_info_envelope(job->offer_id, job->offer_version, status);
      if (root) {
        media_info_dash(root, &manifest);
        if (direct) {
          cJSON *capabilities = cJSON_GetObjectItemCaseSensitive(root, "capabilities");
          cJSON_SetBoolValue(cJSON_GetObjectItemCaseSensitive(capabilities, "alternate_audio"),
                            manifest.audio_catalog_count != 0);
        }
      }
    }
    dash_manifest_free(&manifest);
  }
  browser_clear(buffer, HLS_MAX_PLAYLIST_BYTES + 1);
  free(buffer);
  if (message)
    return media_info_status(job->offer_id, job->offer_version, status, message);
  if (root)
    cJSON_AddStringToObject(root, "selection", selection);
  return root;
}

static int media_info_worker(void *argument) {
  MediaInfoJob *job = argument;
  media_info_json_reply(job->client_fd, load_media_catalog(job));
  ipc_client_disconnect(job->client_fd);
  browser_clear(job, sizeof(*job));
  free(job);
  return 0;
}

static void free_manifest_job(MediaInfoJob *job) {
  ipc_client_disconnect(job->client_fd);
  browser_clear(job, sizeof(*job));
  free(job);
  atomic_fetch_sub(&g_manifest_workers, 1);
}

static int direct_manifest_worker(void *argument) {
  MediaInfoJob *job = argument;
  cJSON *catalog = load_media_catalog(job);
  if (!job->dest[0]) {
    media_info_json_reply(job->client_fd, catalog);
  } else {
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(catalog, "status"));
    job->selection_valid = status && (!strcmp(status, "ready") || !strcmp(status, "automatic"));
    cJSON_Delete(catalog);
    dm_mutex_lock(&g_client_mutex);
    if (job->generation == g_manifest_generation) {
      /* Keep admissions in completion order. The list is bounded by MAX_CLIENTS. */
      MediaInfoJob **tail = &g_manifest_add_completed;
      while (*tail) tail = &(*tail)->next;
      *tail = job;
      dm_mutex_unlock(&g_client_mutex);
      return 0;
    }
    dm_mutex_unlock(&g_client_mutex);
  }
  free_manifest_job(job);
  return 0;
}

static void complete_manifest_adds(void) {
  dm_mutex_lock(&g_client_mutex);
  MediaInfoJob *job = g_manifest_add_completed;
  g_manifest_add_completed = NULL;
  dm_mutex_unlock(&g_client_mutex);
  while (job) {
    MediaInfoJob *next = job->next;
    IpcAddResponse response = {.result = IPC_RESULT_REJECTED};
    RequestOptions *opts = &job->context;
    Queue queue;
    char normalized[IPC_MAX_URL_LEN];
    if (job->selection_valid && (!opts->queue_id || queue_get(opts->queue_id, &queue) == 0) &&
        url_normalize(job->url, normalized, sizeof(normalized)) &&
        db_find_active_by_url(normalized, &response.id) == 0) {
      const char *ext = opts->media_kind == DOWNLOAD_MEDIA_HLS
          ? hls_selection_extension(opts->site_format_id) : NULL;
      bool destination_valid = true;
      if (ext) {
        const char *leaf = path_last_component(job->dest);
        const char *dot = strrchr(leaf, '.');
        size_t stem = dot && dot != leaf ? (size_t)(dot - job->dest) : strlen(job->dest);
        destination_valid = stem + strlen(ext) < sizeof(job->dest);
        if (destination_valid)
          strcpy(job->dest + stem, ext);
      }
      char routed[IPC_MAX_PATH_LEN];
      const char *requested;
      if (destination_valid && prepare_category_destination(job->dest, opts, job->auto_directory,
                                                            false, routed, sizeof(routed), &requested)) {
        response.id = reserve_download(job->url, requested, opts, job->auto_filename);
        response.result = response.id ? IPC_RESULT_OK : IPC_RESULT_ERROR;
      }
    }
    ipc_write_exact(job->client_fd, &response, sizeof(response));
    free_manifest_job(job);
    job = next;
  }
}

static void send_media_info(IpcConnection client_fd, uint32_t offer_id) {
  BrowserOfferSlot *slot = browser_find_offer(offer_id);
  if (!slot) {
    media_info_simple(client_fd, offer_id, 0, "error", "Offer not found");
    return;
  }
  if (slot->offer_version < 3) {
    media_info_simple(client_fd, offer_id, slot->offer_version, "automatic", NULL);
    return;
  }
  MediaInfoJob *job = calloc(1, sizeof(*job));
  if (!job) {
    media_info_simple(client_fd, offer_id, slot->offer_version, "error",
                      "out of memory");
    return;
  }
  job->offer_id = offer_id;
  job->offer_version = slot->offer_version;
  job->media_kind = slot->media_kind;
  snprintf(job->url, sizeof(job->url), "%s", slot->offer.url);
  job->context = slot->context;
  job->client_fd = retain_connection(client_fd);
  if (!ipc_connection_valid(job->client_fd)) {
    browser_clear(job, sizeof(*job));
    free(job);
    media_info_simple(client_fd, offer_id, slot->offer_version, "error",
                      "could not duplicate the reply socket");
    return;
  }
  dm_thread_t thread;
  if (dm_thread_create(&thread, media_info_worker, job) != 0) {
    ipc_client_disconnect(job->client_fd);
    browser_clear(job, sizeof(*job));
    free(job);
    media_info_simple(client_fd, offer_id, slot->offer_version, "error",
                      "could not start media discovery");
    return;
  }
  dm_thread_detach(&thread);
}

#ifdef CDM_WINDOWS_LIFECYCLE
/* Protocol 21 uses several reply layouts. Consume the request and reject it
 * using its original layout, including the zero sentinel for legacy clients. */
static bool reject_deferred_request(IpcConnection client, const MsgHeader *header) {
  enum {
    REPLY_RESULT, REPLY_ZERO, REPLY_ADD,
    REPLY_OFFER, REPLY_FORMAT
  } reply;
  switch (header->type) {
  case MSG_BROWSER_SITE_CAPABILITY_V1:
    reply = REPLY_ZERO;
    break;
  case MSG_BROWSER_CONFIRM_SITE_V1:
    reply = REPLY_ADD;
    break;
  case MSG_BROWSER_OFFER_FORMAT_V1:
  case MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1:
    reply = REPLY_OFFER;
    break;
  case MSG_BROWSER_FORMAT_INFO_V1:
    reply = REPLY_FORMAT;
    break;
  case MSG_REFRESH_URL:
    reply = REPLY_RESULT;
    break;
  default:
    return false;
  }

  if (header->length) {
    unsigned char payload[IPC_MAX_FRAME_SIZE];
    int result = ipc_read_exact(client, payload, header->length);
    browser_clear(payload, header->length);
    if (result != 0)
      return true;
  }
  LOG_DEBUG("IPC message %d is unsupported in the Windows lifecycle build",
            header->type);

  switch (reply) {
  case REPLY_OFFER: {
    IpcBrowserOffer response = {0};
    ipc_write_exact(client, &response, sizeof(response));
    break;
  }
  case REPLY_ADD: {
    IpcAddResponse response = {.result = IPC_RESULT_REJECTED};
    ipc_write_exact(client, &response, sizeof(response));
    break;
  }
  case REPLY_FORMAT: {
    IpcBrowserSiteFormatV1 response = {0};
    ipc_write_exact(client, &response, sizeof(response));
    break;
  }
  case REPLY_ZERO: {
    uint32_t unavailable = 0;
    ipc_write_exact(client, &unavailable, sizeof(unavailable));
    break;
  }
  case REPLY_RESULT:
    send_command_result(client, IPC_RESULT_REJECTED);
    break;
  }
  return true;
}
#endif

static bool refresh_headers_valid(const char *headers) {
  while (*headers) {
    size_t length = strcspn(headers, "\n");
    const char *colon = memchr(headers, ':', length);
    if (!colon || colon == headers) return false;
    for (const char *p = headers; p < headers + length; ++p) {
      unsigned char ch = (unsigned char)*p;
      if (ch < 32 || ch == 127 || (p < colon && !isalnum(ch) && ch != '-'))
        return false;
    }
    headers += length;
    if (*headers) headers++;
  }
  return true;
}

static DownloadMediaKind direct_manifest_kind(const char *url) {
  const char *path = strstr(url, "://");
  if (!path) return DOWNLOAD_MEDIA_NONE;
  path += 3;
  path += strcspn(path, "/?#");
  size_t length = strcspn(path, "?#");
  if (length >= 5 && !strncasecmp(path + length - 5, ".m3u8", 5))
    return DOWNLOAD_MEDIA_HLS;
  if (length >= 4 && !strncasecmp(path + length - 4, ".mpd", 4))
    return DOWNLOAD_MEDIA_DASH;
  return DOWNLOAD_MEDIA_NONE;
}

static bool manifest_request_options(const cJSON *root, RequestOptions *opts) {
  const cJSON *credentials = cJSON_GetObjectItemCaseSensitive(root, "negotiated_auth");
  const cJSON *speed = cJSON_GetObjectItemCaseSensitive(root, "speed_limit_bps");
  const cJSON *queue = cJSON_GetObjectItemCaseSensitive(root, "queue_id");
  opts->negotiated_auth = credentials != NULL;
  if (credentials && !cJSON_IsObject(credentials)) return false;
  if (!credentials) credentials = root;
  if (speed) {
    if (!cJSON_IsNumber(speed) || speed->valuedouble < 0 ||
        speed->valuedouble >= (double)INT64_MAX ||
        speed->valuedouble != (double)(uint64_t)speed->valuedouble) return false;
    opts->speed_limit_bps = (uint64_t)speed->valuedouble;
  }
  if (queue) {
    if (!cJSON_IsNumber(queue) || queue->valuedouble < 1 || queue->valuedouble > UINT32_MAX ||
        queue->valuedouble != (double)(uint32_t)queue->valuedouble) return false;
    opts->queue_id = (uint32_t)queue->valuedouble;
  }
  if (!browser_json_string(root, "expected_sha256", opts->expected_sha256,
                           sizeof(opts->expected_sha256), false)) return false;
  size_t checksum = strlen(opts->expected_sha256);
  if ((checksum && checksum != 32 && checksum != 40 && checksum != 64 && checksum != 128) ||
      strspn(opts->expected_sha256, "0123456789abcdefABCDEF") != checksum) return false;

  return !cJSON_GetObjectItemCaseSensitive(root, "mirrors") &&
      optional_category_id(root, &opts->category_id) &&
      browser_selection_json(root, opts->site_format_id) &&
      browser_json_string(root, "cookie", opts->cookie, sizeof(opts->cookie), false) &&
      browser_json_string(root, "referrer", opts->referrer, sizeof(opts->referrer), false) &&
      browser_json_string(root, "extra_headers", opts->extra_headers, sizeof(opts->extra_headers), false) &&
      browser_json_string(credentials, "auth_user", opts->auth_user, sizeof(opts->auth_user), false) &&
      browser_json_string(credentials, "auth_password", opts->auth_password, sizeof(opts->auth_password), false) &&
      browser_header_valid(opts->cookie) && browser_header_valid(opts->referrer) &&
      refresh_headers_valid(opts->extra_headers);
}

static void handle_direct_manifest(IpcConnection client, const MsgHeader *hdr) {
  char json[IPC_MAX_FRAME_SIZE + 1];
  if (ipc_read_exact(client, json, hdr->length) != 0) return;
  json[hdr->length] = 0;
  cJSON *root = !memchr(json, 0, hdr->length) && !strstr(json, "\\u0000")
      ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
  bool adding = hdr->type == MSG_ADD_MANIFEST_V1;
  bool accepted = false;
  IpcResult result = IPC_RESULT_REJECTED;
  const char *error = "Enter an HTTP or HTTPS manifest URL ending in .m3u8 or .mpd with valid request options.";
  MediaInfoJob *job = calloc(1, sizeof(*job));
  char normalized[IPC_MAX_URL_LEN];
  if (!job) {
    result = IPC_RESULT_ERROR;
    error = "Out of memory.";
  } else if (cJSON_IsObject(root) && browser_json_string(root, "url", job->url, sizeof(job->url), true) &&
      url_normalize(job->url, normalized, sizeof(normalized)) &&
      (job->context.media_kind = direct_manifest_kind(normalized)) != DOWNLOAD_MEDIA_NONE &&
      manifest_request_options(root, &job->context) &&
      (!adding || browser_json_string(root, "dest_path", job->dest, sizeof(job->dest), true))) {
    const cJSON *rename = cJSON_GetObjectItemCaseSensitive(root, "auto_filename");
    const cJSON *route = cJSON_GetObjectItemCaseSensitive(root, "auto_directory");
    job->auto_filename = cJSON_IsTrue(rename);
    job->auto_directory = cJSON_IsTrue(route);
    if ((!rename || cJSON_IsBool(rename)) && (!route || cJSON_IsBool(route)) &&
        (!job->auto_directory || job->auto_filename)) {
      result = IPC_RESULT_ERROR;
      error = "Manifest discovery is busy. Try again.";
      if (atomic_load(&g_manifest_workers) < MAX_CLIENTS) {
        job->media_kind = job->context.media_kind;
        job->generation = g_manifest_generation;
        job->client_fd = retain_connection(client);
        if (ipc_connection_valid(job->client_fd)) {
          dm_thread_t thread;
          atomic_fetch_add(&g_manifest_workers, 1);
          if (dm_thread_create(&thread, direct_manifest_worker, job) == 0) {
            accepted = true;
            dm_thread_detach(&thread);
          } else {
            ipc_client_disconnect(job->client_fd);
            atomic_fetch_sub(&g_manifest_workers, 1);
          }
        }
      }
    }
  }
  cJSON_Delete(root);
  browser_clear(json, sizeof(json));
  if (accepted) return;
  if (job) {
    browser_clear(job, sizeof(*job));
    free(job);
  }
  if (adding) {
    IpcAddResponse response = {.result = result};
    ipc_write_exact(client, &response, sizeof(response));
  } else {
    media_info_simple(client, 0, 0, "error", error);
  }
}

static uint32_t positive_json_id(const cJSON *root, const char *key) {
  const cJSON *number = cJSON_GetObjectItemCaseSensitive(root, key);
  uint32_t id = cJSON_IsNumber(number) && number->valuedouble >= 1 &&
      number->valuedouble <= UINT32_MAX ? (uint32_t)number->valuedouble : 0;
  return id && id == number->valuedouble ? id : 0;
}

static void handle_refresh(IpcConnection client, MsgHeader *hdr) {
  char json[IPC_MAX_FRAME_SIZE + 1];
  if (ipc_read_exact(client, json, hdr->length) != 0) return;
  json[hdr->length] = 0;
  cJSON *root = !memchr(json, 0, hdr->length) && !strstr(json, "\\u0000")
      ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
  uint32_t id = positive_json_id(root, "id");
  if (hdr->type == MSG_REPLACE_ADDRESS_V1) {
    RequestOptions options = {0};
    char url[2048];
    const cJSON *force = cJSON_GetObjectItemCaseSensitive(root, "force");
    int result = IPC_RESULT_REJECTED;
    if (id && (!force || cJSON_IsBool(force)) &&
        browser_json_string(root, "url", url, sizeof(url), true) &&
        browser_json_string(root, "headers", options.extra_headers, sizeof(options.extra_headers), false) &&
        browser_json_string(root, "referrer", options.referrer, sizeof(options.referrer), false) &&
        browser_header_valid(options.referrer) && refresh_headers_valid(options.extra_headers))
      result = queue_manager_replace_address(id, url, &options, cJSON_IsTrue(force));
    uint8_t reply = (uint8_t)result;
    ipc_write_exact(client, &reply, 1);
    browser_clear(&options, sizeof(options));
  } else {
    char action[16];
    expire_refresh_wait();
    cJSON *reply = cJSON_CreateObject();
    const char *state = "expired";
    if (id && browser_json_string(root, "action", action, sizeof(action), true)) {
      if (!strcmp(action, "start") && !refresh_wait.id &&
          queue_manager_refresh_source(id, refresh_wait.source)) {
        refresh_wait.id = id;
        refresh_wait.until = dm_monotonic_ms() + 120000;
        snprintf(refresh_wait.prefix, sizeof(refresh_wait.prefix), "refresh-%08x%08x-",
                 browser_random_id(), browser_random_id());
        cJSON_AddStringToObject(reply, "source", refresh_wait.source);
        cJSON_AddStringToObject(reply, "token", refresh_wait.prefix);
      }
      if (refresh_wait.id == id) {
        if (!strcmp(action, "cancel"))
          browser_clear(&refresh_wait, sizeof(refresh_wait));
        else if (!strcmp(action, "restart") && refresh_wait.captured &&
                 refresh_wait.result == IPC_REFRESH_MISMATCH)
          refresh_wait.result = queue_manager_replace_address(id, refresh_wait.candidate,
              &refresh_wait.session, true);
        state = !refresh_wait.id ? "canceled" : !refresh_wait.captured ? "waiting" :
            refresh_wait.result == IPC_RESULT_OK ? "resumed" :
            refresh_wait.result == IPC_REFRESH_MISMATCH ? "mismatch" : "failed";
        if (refresh_wait.captured && refresh_wait.result != IPC_REFRESH_MISMATCH)
          browser_clear(&refresh_wait, sizeof(refresh_wait));
      }
    }
    cJSON_AddStringToObject(reply, "state", state);
    media_info_json_reply(client, reply);
  }
  cJSON_Delete(root);
  browser_clear(json, sizeof(json));
}

static void receive_youtube_context(IpcConnection client, const MsgHeader *hdr) {
  char json[IPC_MAX_FRAME_SIZE + 1];
  if (ipc_read_exact(client, json, hdr->length) != 0) return;
  json[hdr->length] = 0;
  cJSON *root = !memchr(json, 0, hdr->length) && !strstr(json, "\\u0000")
      ? cJSON_ParseWithOpts(json, NULL, true) : NULL;
  uint32_t id = positive_json_id(root, "download_id");
  uint32_t challenge = positive_json_id(root, "challenge");
  char url[2048], request[22000];
  if (id && challenge &&
      browser_json_string(root, "youtube_sabr_url", url, sizeof(url), false) &&
      browser_json_string(root, "youtube_request", request, sizeof(request), false))
    youtube_submit_context(id, challenge, url, request);
  browser_clear(url, sizeof(url));
  browser_clear(request, sizeof(request));
  browser_clear(json, sizeof(json));
  cJSON *field;
  cJSON_ArrayForEach(field, root)
    if (cJSON_IsString(field)) browser_clear(field->valuestring, strlen(field->valuestring));
  cJSON_Delete(root);
}

/** Dispatch an incoming message. */
static void handle_message(IpcConnection client_fd, MsgHeader *hdr) {
#ifdef CDM_WINDOWS_LIFECYCLE
  if (reject_deferred_request(client_fd, hdr))
    return;
#endif
  switch (hdr->type) {
  case MSG_YOUTUBE_CONTEXT_V1:
    receive_youtube_context(client_fd, hdr);
    break;
  case MSG_MANIFEST_PROBE_V1:
  case MSG_ADD_MANIFEST_V1:
    handle_direct_manifest(client_fd, hdr);
    break;
  case MSG_REPLACE_ADDRESS_V1:
  case MSG_REFRESH_WAIT_V1:
    handle_refresh(client_fd, hdr);
    break;
  case MSG_HELLO: {
    uint16_t version = IPC_PROTOCOL_VERSION;
    ipc_write_exact(client_fd, &version, sizeof(version));
    break;
  }
  case MSG_ADD_DOWNLOAD:
  case MSG_ADD_DOWNLOAD_AUTO:
  case MSG_ADD_DOWNLOAD_V2:
  case MSG_ADD_DOWNLOAD_V3:
  case MSG_ADD_DOWNLOAD_MIRRORS_V1:
  case MSG_ADD_DOWNLOAD_V4: {
    char url[IPC_MAX_URL_LEN];
    char dest[IPC_MAX_PATH_LEN];
    char options_json[IPC_MAX_FRAME_SIZE];
    const char *mirrors[IPC_MAX_MIRRORS];
    cJSON *options_root = NULL;
    if (read_string(client_fd, url, sizeof(url)) != 0 ||
        read_string(client_fd, dest, sizeof(dest)) != 0 ||
        read_string(client_fd, options_json, hdr->type == MSG_ADD_DOWNLOAD_MIRRORS_V1
                                             ? sizeof(options_json) : 8192) != 0)
      return;
    LOG_INFO("MSG_ADD_DOWNLOAD received");

    RequestOptions opts = {0};
    size_t url_path_len = strcspn(url, "?#");
    if (url_path_len >= 5 &&
        strncasecmp(url + url_path_len - 5, ".m3u8", 5) == 0)
      opts.media_kind = DOWNLOAD_MEDIA_HLS;
    else if (url_path_len >= 4 &&
             strncasecmp(url + url_path_len - 4, ".mpd", 4) == 0)
      opts.media_kind = DOWNLOAD_MEDIA_DASH;
    bool invalid_options = false;
    bool with_mirrors = hdr->type == MSG_ADD_DOWNLOAD_MIRRORS_V1;
    bool directory_option = with_mirrors || hdr->type == MSG_ADD_DOWNLOAD_V3 ||
                            hdr->type == MSG_ADD_DOWNLOAD_V4;
    bool structured_add = directory_option || hdr->type == MSG_ADD_DOWNLOAD_V2;
    bool auto_filename = hdr->type == MSG_ADD_DOWNLOAD_AUTO;
    bool auto_directory = false;
    if (hdr->type == MSG_ADD_DOWNLOAD_MIRRORS_V1 && !options_json[0])
      invalid_options = true;
    if (options_json[0] != '\0') {
      cJSON *root = options_root = cJSON_Parse(options_json);
      if (root) {
        cJSON *v;
        v = cJSON_GetObjectItemCaseSensitive(root, "cookie");
        if (cJSON_IsString(v) && v->valuestring)
          strncpy(opts.cookie, v->valuestring, sizeof(opts.cookie) - 1);
        v = cJSON_GetObjectItemCaseSensitive(root, "referrer");
        if (cJSON_IsString(v) && v->valuestring)
          strncpy(opts.referrer, v->valuestring, sizeof(opts.referrer) - 1);
        v = cJSON_GetObjectItemCaseSensitive(root, "extra_headers");
        if (cJSON_IsString(v) && v->valuestring)
          strncpy(opts.extra_headers, v->valuestring,
                  sizeof(opts.extra_headers) - 1);
        v = cJSON_GetObjectItemCaseSensitive(root, "expected_sha256");
        if (v) {
          const char *hex = cJSON_GetStringValue(v);
          size_t n = hex ? strlen(hex) : 0;
          if (!hex || (n && n != 32 && n != 40 && n != 64 && n != 128) ||
              strspn(hex, "0123456789abcdefABCDEF") != n)
            invalid_options = true;
          else
            memcpy(opts.expected_sha256, hex, n + 1);
        }
        v = cJSON_GetObjectItemCaseSensitive(root, "speed_limit_bps");
        if (cJSON_IsNumber(v) && v->valuedouble > 0 &&
            v->valuedouble < (double)INT64_MAX)
          opts.speed_limit_bps = (uint64_t)v->valuedouble;
        cJSON *credentials = cJSON_GetObjectItemCaseSensitive(root, "negotiated_auth");
        opts.negotiated_auth = cJSON_IsObject(credentials);
        if (!opts.negotiated_auth)
          credentials = root;
        v = cJSON_GetObjectItemCaseSensitive(credentials, "auth_user");
        if (cJSON_IsString(v) && v->valuestring)
          strncpy(opts.auth_user, v->valuestring,
                  sizeof(opts.auth_user) - 1);
        v = cJSON_GetObjectItemCaseSensitive(credentials, "auth_password");
        if (cJSON_IsString(v) && v->valuestring)
          strncpy(opts.auth_password, v->valuestring,
                  sizeof(opts.auth_password) - 1);
        if (structured_add) {
          v = cJSON_GetObjectItemCaseSensitive(root, "auto_filename");
          auto_filename = cJSON_IsTrue(v);
          if (directory_option) {
            v = cJSON_GetObjectItemCaseSensitive(root, "auto_directory");
            auto_directory = cJSON_IsTrue(v);
          }
          if ((with_mirrors || hdr->type == MSG_ADD_DOWNLOAD_V4) &&
              !optional_category_id(root, &opts.category_id))
            invalid_options = true;
          v = cJSON_GetObjectItemCaseSensitive(root, "queue_id");
          if (v) {
            if (!cJSON_IsNumber(v) || v->valuedouble < 1 ||
                v->valuedouble > UINT32_MAX ||
                v->valuedouble != (double)(uint32_t)v->valuedouble)
              invalid_options = true;
            else
              opts.queue_id = (uint32_t)v->valuedouble;
          }
        }
        if (hdr->type == MSG_ADD_DOWNLOAD_MIRRORS_V1) {
          cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "mirrors");
          invalid_options |= !cJSON_IsArray(array) || opts.media_kind != DOWNLOAD_MEDIA_NONE;
          char normalized[IPC_MAX_URL_LEN];
          invalid_options |= !url_normalize(url, normalized, sizeof(normalized));
          cJSON *item;
          cJSON_ArrayForEach(item, array) {
            const char *mirror = cJSON_GetStringValue(item);
            if (!mirror || strlen(mirror) >= IPC_MAX_URL_LEN ||
                !url_normalize(mirror, normalized, sizeof(normalized)) ||
                opts.initial_mirror_count >= IPC_MAX_MIRRORS) {
              invalid_options = true;
              break;
            }
            mirrors[opts.initial_mirror_count++] = mirror;
          }
          opts.initial_mirrors = mirrors;
        }
      } else {
        invalid_options = hdr->type == MSG_ADD_DOWNLOAD_MIRRORS_V1;
        LOG_WARN("MSG_ADD_DOWNLOAD: malformed options JSON, ignoring");
      }
    }

    uint32_t id = 0;
    int found = 0;
    char normalized[IPC_MAX_URL_LEN];
    if (!invalid_options && opts.queue_id) {
      Queue selected;
      invalid_options = queue_get(opts.queue_id, &selected) != 0;
    }
    if (!invalid_options &&
        url_normalize(url, normalized, sizeof(normalized)))
      found = db_find_active_by_url(normalized, &id);
    const char *requested = dest;
    char routed[IPC_MAX_PATH_LEN];
    if (auto_directory && !auto_filename)
      invalid_options = true;
    if (!invalid_options && found == 0 &&
        !prepare_category_destination(dest, &opts, auto_directory,
            auto_filename && opts.media_kind == DOWNLOAD_MEDIA_NONE,
            routed, sizeof(routed), &requested))
      invalid_options = true;
    if (!invalid_options && found == 0)
      id = reserve_download(url, requested, &opts, auto_filename);
    cJSON_Delete(options_root);
    LOG_INFO("MSG_ADD_DOWNLOAD: queue_manager_add returned id=%u", id);
    if (structured_add) {
      IpcAddResponse response = {
          .result = invalid_options || found == 1 ? IPC_RESULT_REJECTED
                               : id ? IPC_RESULT_OK : IPC_RESULT_ERROR,
          .id = id};
      ipc_write_exact(client_fd, &response, sizeof(response));
    } else {
      ipc_write_exact(client_fd, &id, sizeof(id));
    }
    break;
  }
  case MSG_BROWSER_OFFER:
  case MSG_BROWSER_OFFER_V2:
  case MSG_BROWSER_OFFER_YOUTUBE_V1:
  case MSG_BROWSER_OFFER_YOUTUBE_V2:
  case MSG_BROWSER_OFFER_MEDIA_V3:
  case MSG_BROWSER_OFFER_FORMAT_V1:
  case MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1: {
    char json[IPC_MAX_FRAME_SIZE + 1];
    IpcBrowserOffer response = {0};
    if (ipc_read_exact(client_fd, json, hdr->length) != 0)
      return;
    json[hdr->length] = '\0';
    IpcBrowserOffer proposed = {0};
    RequestOptions context = {0};
    uint32_t media_kind = IPC_BROWSER_MEDIA_NONE;
    uint32_t youtube_itag = 0;
    if (hdr->type != MSG_BROWSER_OFFER_FORMAT_V1 &&
        hdr->type != MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1 &&
        !memchr(json, '\0', hdr->length) &&
        browser_parse_offer(json, &proposed,
            hdr->type == MSG_BROWSER_OFFER ? NULL : &context, &media_kind,
            &youtube_itag, hdr->type == MSG_BROWSER_OFFER_MEDIA_V3) &&
        (((hdr->type == MSG_BROWSER_OFFER_YOUTUBE_V1 ||
           hdr->type == MSG_BROWSER_OFFER_YOUTUBE_V2) ==
          (youtube_itag != 0))) &&
        ((hdr->type == MSG_BROWSER_OFFER_YOUTUBE_V2) ==
         (context.youtube_height != 0))) {
      expire_refresh_wait();
      bool refreshing = strncmp(proposed.request_id, "refresh-", 8) == 0;
      bool armed = refresh_wait.id && !refresh_wait.captured &&
          strncmp(proposed.request_id, refresh_wait.prefix, strlen(refresh_wait.prefix)) == 0;
      BrowserOfferSlot *slot = browser_find_request(proposed.request_id);
      if (slot && (strcmp(slot->offer.url, proposed.url) != 0 ||
                   slot->media_kind != media_kind ||
                   slot->offer_version !=
                       (hdr->type == MSG_BROWSER_OFFER_MEDIA_V3 ? 3u : 2u) ||
                   strcmp(slot->media_selection, context.site_format_id) != 0 ||
                   slot->youtube_itag != youtube_itag ||
                   strcmp(slot->context.youtube_request_b64,
                          context.youtube_request_b64) != 0)) {
        LOG_WARN("Browser request ID reused with different offer metadata");
        slot = NULL;
      } else if (!slot && (!refreshing || armed)) {
        for (size_t i = 0; i < MAX_BROWSER_OFFERS; i++) {
          if (!g_browser_offers[i].offer.offer_id) {
            slot = &g_browser_offers[i];
            break;
          }
        }
        if (slot) {
          uint32_t id = 0;
          for (int attempt = 0; attempt < 16 && !id; attempt++) {
            id = browser_random_id();
            if (browser_find_offer(id))
              id = 0;
          }
          if (id) {
            slot->offer = proposed;
            slot->context = context;
            snprintf(slot->media_selection, sizeof(slot->media_selection),
                     "%s", context.site_format_id);
            slot->media_kind = media_kind;
            slot->offer_version =
                hdr->type == MSG_BROWSER_OFFER_MEDIA_V3 ? 3u : 2u;
            slot->youtube_itag = youtube_itag;
            slot->offer.offer_id = id;
            slot->touched_at = time(NULL);
            if (armed) {
              context.media_kind = (DownloadMediaKind)media_kind;
              if (youtube_itag)
                snprintf(context.site_format_id, sizeof(context.site_format_id), "%u", youtube_itag);
              refresh_wait.captured = true;
              refresh_wait.result = queue_manager_replace_address(refresh_wait.id,
                  proposed.url, &context, false);
              if (refresh_wait.result == IPC_REFRESH_MISMATCH) {
                strcpy(refresh_wait.candidate, proposed.url);
                refresh_wait.session = context;
                // The desktop dialog owns the decision. Conclude this browser
                // offer so a mismatch cannot also start a browser replay.
                slot->offer.state = IPC_BROWSER_DISMISSED;
              }
              if (refresh_wait.result == IPC_RESULT_OK) {
                slot->offer.state = IPC_BROWSER_CONFIRMED;
                slot->offer.download_id = refresh_wait.id;
              } else if (refresh_wait.result != IPC_REFRESH_MISMATCH) {
                browser_clear(slot, sizeof(*slot));
                slot = NULL;
              }
              if (slot) browser_clear(&slot->context, sizeof(slot->context));
            }
            LOG_INFO("Browser offer %u registered", id);
          } else {
            slot = NULL;
          }
        }
      }
      if (slot)
        response = slot->offer;
    }
    browser_clear(&context, sizeof(context));
    browser_clear(json, sizeof(json));
    ipc_write_exact(client_fd, &response, sizeof(response));
    if (response.offer_id) browser_broadcast_offer(&response);
    break;
  }
  case MSG_BROWSER_GET_OFFER: {
    uint32_t id = 0;
    IpcBrowserOffer response = {0};
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    BrowserOfferSlot *slot = browser_find_offer(id);
    if (slot) {
      slot->touched_at = time(NULL);
      response = slot->offer;
    }
    ipc_write_exact(client_fd, &response, sizeof(response));
    break;
  }
  case MSG_BROWSER_KIND_INFO_V1: {
    uint32_t id = 0, kind = IPC_BROWSER_MEDIA_NONE;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0) return;
    BrowserOfferSlot *slot = browser_find_offer(id);
    if (slot) kind = slot->media_kind;
    ipc_write_exact(client_fd, &kind, sizeof(kind));
    break;
  }
  case MSG_BROWSER_FORMAT_INFO_V1: {
    uint32_t id = 0;
    IpcBrowserSiteFormatV1 info = {0};
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0) return;
    (void)id; /* Retired metadata is always empty. */
    ipc_write_exact(client_fd, &info, sizeof(info));
    break;
  }
  case MSG_BROWSER_SITE_CAPABILITY_V1: {
    uint32_t id = 0, eligible = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0) return;
    (void)id; /* Retired message number remains reserved for old clients. */
    ipc_write_exact(client_fd, &eligible, sizeof(eligible));
    break;
  }
  case MSG_BROWSER_CONTEXT_INFO_V1: {
    uint32_t id = 0, flags = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0) return;
    BrowserOfferSlot *slot = browser_find_offer(id);
    if (slot) {
      if (slot->context.cookie[0]) flags |= IPC_BROWSER_HAS_COOKIE;
      if (slot->context.user_agent[0]) flags |= IPC_BROWSER_HAS_USER_AGENT;
      if (slot->context.referrer[0]) flags |= IPC_BROWSER_HAS_REFERER;
      if (slot->context.extra_headers[0]) {
        flags |= IPC_BROWSER_HAS_EXTRA_HEADERS;
        if (strstr(slot->context.extra_headers, "Authorization:"))
          flags |= IPC_BROWSER_HAS_AUTHORIZATION;
        if (strstr(slot->context.extra_headers, "Origin:"))
          flags |= IPC_BROWSER_HAS_ORIGIN;
        if (strstr(slot->context.extra_headers, "Accept:"))
          flags |= IPC_BROWSER_HAS_ACCEPT;
      }
    }
    ipc_write_exact(client_fd, &flags, sizeof(flags));
    break;
  }
  case MSG_BROWSER_CONFIRM:
  case MSG_BROWSER_CONFIRM_V2:
  case MSG_BROWSER_CONFIRM_AUTO_V1:
  case MSG_BROWSER_CONFIRM_SITE_V1: {
    char payload[sizeof(uint32_t) * 2 + IPC_MAX_PATH_LEN];
    uint32_t download_id = 0;
    if (ipc_read_exact(client_fd, payload, hdr->length) != 0) return;
    if (hdr->type != MSG_BROWSER_CONFIRM_SITE_V1) {
      uint32_t offer_id = 0, path_len = 0;
      IpcAddResponse response = {.result = IPC_RESULT_ERROR, .id = 0};
      memcpy(&offer_id, payload, sizeof(offer_id));
      memcpy(&path_len, payload + sizeof(offer_id), sizeof(path_len));
      if (path_len > 0 && path_len < IPC_MAX_PATH_LEN &&
          hdr->length == sizeof(uint32_t) * 2 + path_len &&
          !memchr(payload + sizeof(uint32_t) * 2, '\0', path_len)) {
        char dest[IPC_MAX_PATH_LEN];
        memcpy(dest, payload + sizeof(uint32_t) * 2, path_len);
        dest[path_len] = '\0';
        response = confirm_browser_offer(offer_id, dest, NULL, false,
                                         hdr->type == MSG_BROWSER_CONFIRM_AUTO_V1, 0, false);
      }
      if (hdr->type != MSG_BROWSER_CONFIRM)
        ipc_write_exact(client_fd, &response, sizeof(response));
      else
        ipc_write_exact(client_fd, &response.id, sizeof(response.id));
      download_id = response.id;
      BrowserOfferSlot *slot = browser_find_offer(offer_id);
      if (download_id && slot) browser_broadcast_offer(&slot->offer);
    } else {
      IpcAddResponse response = {.result = IPC_RESULT_ERROR, .id = 0};
      ipc_write_exact(client_fd, &response, sizeof(response));
    }
    break;
  }
  case MSG_BROWSER_MEDIA_INFO_V1: {
    uint32_t offer_id = 0;
    if (ipc_read_exact(client_fd, &offer_id, sizeof(offer_id)) != 0) return;
    send_media_info(client_fd, offer_id);
    break;
  }
  case MSG_BROWSER_CONFIRM_MEDIA_V1:
  case MSG_BROWSER_CONFIRM_CATEGORY_V1: {
    char json[IPC_MAX_FRAME_SIZE + 1];
    IpcAddResponse response = {.result = IPC_RESULT_ERROR, .id = 0};
    uint32_t offer_id = 0;
    if (ipc_read_exact(client_fd, json, hdr->length) != 0) return;
    json[hdr->length] = '\0';
    cJSON *root = !memchr(json, '\0', hdr->length) ? cJSON_Parse(json) : NULL;
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "offer_id");
    char dest[IPC_MAX_PATH_LEN] = {0}, selection[64] = {0};
    bool category_request = hdr->type == MSG_BROWSER_CONFIRM_CATEGORY_V1;
    const cJSON *media = cJSON_GetObjectItemCaseSensitive(root, "media");
    const cJSON *rename = cJSON_GetObjectItemCaseSensitive(root, "auto_filename");
    const cJSON *route = cJSON_GetObjectItemCaseSensitive(root, "auto_directory");
    uint32_t category_id = 0;
    bool media_confirmation = !category_request || cJSON_IsTrue(media);
    if (cJSON_IsNumber(id) && id->valuedouble >= 1 &&
        id->valuedouble <= UINT32_MAX &&
        id->valuedouble == (double)(uint32_t)id->valuedouble &&
        browser_json_string(root, "dest_path", dest, sizeof(dest), true) &&
        (!media_confirmation || browser_selection_json(root, selection)) &&
        (!category_request || (cJSON_IsBool(media) && cJSON_IsBool(rename) &&
          cJSON_IsBool(route) && optional_category_id(root, &category_id)))) {
      offer_id = (uint32_t)id->valuedouble;
      response = confirm_browser_offer(offer_id, dest, selection, media_confirmation,
                                       category_request && cJSON_IsTrue(rename),
                                       category_id, category_request && cJSON_IsTrue(route));
    }
    cJSON_Delete(root);
    browser_clear(json, sizeof(json));
    ipc_write_exact(client_fd, &response, sizeof(response));
    BrowserOfferSlot *slot = browser_find_offer(offer_id);
    if (response.id && slot) browser_broadcast_offer(&slot->offer);
    break;
  }
  case MSG_BROWSER_DISMISS: {
    uint32_t id = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    BrowserOfferSlot *slot = browser_find_offer(id);
    IpcResult result = IPC_RESULT_NOT_FOUND;
    if (slot && slot->offer.state == IPC_BROWSER_WAITING) {
      browser_clear(&slot->context, sizeof(slot->context));
      slot->offer.state = IPC_BROWSER_DISMISSED;
      slot->touched_at = time(NULL);
      result = IPC_RESULT_OK;
      LOG_INFO("Browser offer %u dismissed", id);
    } else if (slot && slot->offer.state == IPC_BROWSER_DISMISSED) {
      result = IPC_RESULT_OK;
    } else if (slot) {
      result = IPC_RESULT_REJECTED;
    }
    send_command_result(client_fd, result);
    if (slot && result == IPC_RESULT_OK) browser_broadcast_offer(&slot->offer);
    break;
  }
  case MSG_BROWSER_SUBSCRIBE_PROGRESS: {
    uint32_t id = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    IpcBrowserProgress event = browser_progress_snapshot(id, NULL);
    dm_mutex_lock(&g_client_mutex);
    if (strcmp(event.status, "NOT_FOUND") != 0) {
      for (int i = 0; i < g_client_count; i++) {
        if (g_client_fds[i] == client_fd) {
          g_client_browser_download[i] = id;
          break;
        }
      }
    }
    ipc_write_exact(client_fd, &event, sizeof(event));
    dm_mutex_unlock(&g_client_mutex);
    break;
  }
  case MSG_RELOAD_CONFIG:
    config_init(NULL);
    send_command_result(client_fd, IPC_RESULT_OK);
    g_config_broadcast_pending = true;
    break;
  case MSG_CONFIG_GET_V1: {
    char *json = config_describe_json();
    send_json_reply(client_fd, json);
    free(json);
    break;
  }
  case MSG_CONFIG_SET_V1: {
    char *payload = malloc((size_t)hdr->length + 1);
    if (!payload) {
      char *response =
          config_json_error("out_of_memory", "Could not read settings");
      send_json_reply(client_fd, response);
      free(response);
      break;
    }
    if (ipc_read_exact(client_fd, payload, hdr->length) != 0) {
      free(payload);
      return;
    }
    payload[hdr->length] = '\0';
    char error[256] = {0};
    char *response = NULL;
    bool applied =
        config_apply_json(payload, &response, error, sizeof(error));
    free(payload);
    if (!response)
      response = config_json_error("internal_error", error);
    send_json_reply(client_fd, response);
    free(response);
    if (applied)
      g_config_broadcast_pending = true;
    break;
  }
  case MSG_UPDATE_STATUS_V1: {
    DownloadManagerConfig config;
    CdmUpdateResult result;
    update_status(&config, &result);
    char *json = cdm_update_result_json(&result);
    send_json_reply(client_fd, json);
    cdm_update_result_json_free(json);
    break;
  }
  case MSG_UPDATE_CHECK_V1: {
    bool force = false;
    bool valid = true;
    if (hdr->length > 0) {
      char *payload = malloc((size_t)hdr->length + 1);
      if (!payload) {
        send_json_reply(
            client_fd,
            "{\"ok\":false,\"code\":\"out_of_memory\",\"error\":\"out of memory\"}");
        break;
      }
      if (ipc_read_exact(client_fd, payload, hdr->length) != 0) {
        free(payload);
        return;
      }
      payload[hdr->length] = '\0';
      cJSON *root = cJSON_Parse(payload);
      free(payload);
      if (!cJSON_IsObject(root)) {
        valid = false;
      } else {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "force");
        force = cJSON_IsTrue(value);
      }
      cJSON_Delete(root);
    }
    if (!valid) {
      send_json_reply(
          client_fd,
          "{\"ok\":false,\"code\":\"invalid_request\",\"error\":\"invalid update check request\"}");
      break;
    }
    IpcConnection worker_fd = retain_connection(client_fd);
    if (!ipc_connection_valid(worker_fd) || !start_update_check(worker_fd, force)) {
      if (ipc_connection_valid(worker_fd))
        ipc_client_disconnect(worker_fd);
      send_json_reply(
          client_fd,
          "{\"ok\":false,\"code\":\"busy\",\"error\":\"an update check is already running\"}");
    }
    break;
  }
  case MSG_UPDATE_DOWNLOAD_V1:
  case MSG_UPDATE_APPLY_V1:
    if (start_update_install(hdr->type == MSG_UPDATE_DOWNLOAD_V1))
      send_json_reply(client_fd, "{\"ok\":true}");
    else
      send_json_reply(client_fd,
          "{\"ok\":false,\"error\":\"an update is already running or could not start\"}");
    break;
  case MSG_IMPORT_JSON_V1: {
    char payload[IPC_MAX_PATH_LEN];
    if (ipc_read_exact(client_fd, payload, hdr->length) != 0)
      return;
    size_t length = hdr->length - 1;
    IpcResult result = IPC_RESULT_REJECTED;
    if ((payload[0] == 1 || payload[0] == 2) &&
        !memchr(payload + 1, 0, length)) {
      char path[IPC_MAX_PATH_LEN];
      memcpy(path, payload + 1, length);
      path[length] = 0;
      int imported = import_json_file(path, payload[0] == 2);
      result = imported == 0 ? IPC_RESULT_OK
               : imported == -3 ? IPC_RESULT_ERROR : IPC_RESULT_REJECTED;
    }
    send_command_result(client_fd, result);
    if (result == IPC_RESULT_OK) {
      ipc_broadcast_status(0, "HISTORY_CHANGED", 0.0f);
      if (payload[0] == 2)
        g_config_broadcast_pending = true;
    }
    break;
  }
  case MSG_PAUSE: {
    uint32_t id;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    DownloadStatus before;
    if (!queue_manager_get_status(id, &before)) {
      send_command_result(client_fd, IPC_RESULT_NOT_FOUND);
      break;
    }
    if (before != DOWNLOAD_ACTIVE && before != DOWNLOAD_QUEUED) {
      send_command_result(client_fd, IPC_RESULT_REJECTED);
      break;
    }
    bool was_active = queue_manager_pause(id);
    if (!was_active) {
      DownloadStatus after;
      if (!queue_manager_get_status(id, &after) || after != DOWNLOAD_PAUSED) {
        send_command_result(client_fd, IPC_RESULT_REJECTED);
        break;
      }
      db_update_status(id, "PAUSED");
      ipc_broadcast_status(id, "Paused", 0.0f);
    }
    send_command_result(client_fd, IPC_RESULT_OK);
    break;
  }
#ifndef CDM_WINDOWS_LIFECYCLE
  case MSG_REFRESH_URL: {
    uint32_t id;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    send_command_result(client_fd, (IpcResult)queue_manager_refresh_url(id));
    break;
  }
#endif
  case MSG_RESUME: {
    uint32_t id;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    DownloadStatus before;
    if (!queue_manager_get_status(id, &before)) {
      send_command_result(client_fd, IPC_RESULT_NOT_FOUND);
      break;
    }
    if (queue_manager_resume(id)) {
      db_update_status(id, "QUEUED");
      ipc_broadcast_status(id, "QUEUED", 0.0f);
      send_command_result(client_fd, IPC_RESULT_OK);
    } else {
      send_command_result(client_fd, IPC_RESULT_REJECTED);
    }
    break;
  }
  case MSG_CANCEL: {
    uint32_t id;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    DownloadStatus before;
    if (!queue_manager_get_status(id, &before)) {
      send_command_result(client_fd, IPC_RESULT_NOT_FOUND);
      break;
    }
    if (before == DOWNLOAD_DONE) {
      send_command_result(client_fd, IPC_RESULT_REJECTED);
      break;
    }
    bool was_active = queue_manager_cancel(id);
    if (!was_active) {
      DownloadStatus after;
      if (!queue_manager_get_status(id, &after) || after != DOWNLOAD_CANCELED) {
        send_command_result(client_fd, IPC_RESULT_REJECTED);
        break;
      }
      Download *download = queue_manager_find_by_id(id);
      int removed = download ? queue_manager_remove_owned_output(download) : -1;
      if (removed != 0)
        LOG_WARN("Could not remove owned output for download %u", id);
      queue_manager_clear_resume_state(id);
      db_delete_chunks(id);
      if (removed == 0)
        db_update_total_size(id, 0);
      db_update_status(id, "CANCELED");
      ipc_broadcast_status(id, "Canceled", 0.0f);
    }
    send_command_result(client_fd, IPC_RESULT_OK);
    break;
  }
  case MSG_REMOVE_DOWNLOAD: {
    uint32_t id = 0;
    uint8_t delete_file = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0 ||
        ipc_read_exact(client_fd, &delete_file, sizeof(delete_file)) != 0)
      return;
    IpcResult result = IPC_RESULT_ERROR;
    dm_mutex_t *queue_mutex = (dm_mutex_t *)queue_manager_get_mutex();
    dm_mutex_lock(queue_mutex);
    /* Keep the queue state stable through the DB transaction. A scheduler
     * cannot start a queued row while it is being deleted. */
    int db_result = queue_manager_can_forget_locked(id)
                        ? db_delete_download(id, delete_file != 0)
                        : 1;
    if (db_result == 0) {
      queue_manager_forget_locked(id);
      result = IPC_RESULT_OK;
    } else if (db_result == 1) {
      result = IPC_RESULT_REJECTED;
    } else if (db_result == 2) {
      result = IPC_RESULT_NOT_FOUND;
    }
    dm_mutex_unlock(queue_mutex);
    send_command_result(client_fd, result);
    if (result == IPC_RESULT_OK)
      ipc_broadcast_status(id, "REMOVED", 0.0f);
    break;
  }
  case MSG_ASSIGN_CATEGORY_V1: {
    uint32_t payload[IPC_MAX_FRAME_SIZE / sizeof(uint32_t)];
    if (ipc_read_exact(client_fd, payload, hdr->length) != 0)
      return;
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    int result = db_assign_category(payload[0], payload + 1,
                                   hdr->length / sizeof(uint32_t) - 1);
    dm_mutex_unlock(mutex);
    send_command_result(client_fd, result == 0 ? IPC_RESULT_OK : IPC_RESULT_REJECTED);
    if (result == 0)
      ipc_broadcast_status(0, "HISTORY_CHANGED", 0.0f);
    break;
  }
  case MSG_CATEGORY_LIST_V1: {
    Category *rows = NULL;
    size_t count = 0;
    uint32_t wire_count = UINT32_MAX;
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    if (db_category_list(&rows, &count) == 0 && count <= IPC_CATEGORY_MAX)
      wire_count = (uint32_t)count;
    if (ipc_write_exact(client_fd, &wire_count, sizeof(wire_count)) == 0 &&
        wire_count != UINT32_MAX) {
      for (size_t i = 0; i < count; ++i) {
        IpcCategoryV1 wire = {0};
        wire.id = rows[i].id;
        memcpy(wire.name, rows[i].name, sizeof(wire.name));
        memcpy(wire.extensions, rows[i].extensions, sizeof(wire.extensions));
        memcpy(wire.default_dir, rows[i].default_dir,
               sizeof(wire.default_dir));
        wire.created_at = rows[i].created_at;
        if (ipc_write_exact(client_fd, &wire, sizeof(wire)) != 0)
          break;
      }
    }
    free(rows);
    dm_mutex_unlock(mutex);
    break;
  }
  case MSG_CATEGORY_CREATE_V1:
  case MSG_CATEGORY_UPDATE_V1: {
    IpcCategoryV1 wire = {0};
    if (ipc_read_exact(client_fd, &wire, sizeof(wire)) != 0)
      return;
    Category category = {.id = wire.id, .created_at = wire.created_at};
    memcpy(category.name, wire.name, sizeof(category.name));
    memcpy(category.extensions, wire.extensions, sizeof(category.extensions));
    memcpy(category.default_dir, wire.default_dir,
           sizeof(category.default_dir));
    IpcResult result = IPC_RESULT_REJECTED;
    uint32_t id = 0;
    if ((hdr->type == MSG_CATEGORY_CREATE_V1 && wire.id == 0) ||
        (hdr->type == MSG_CATEGORY_UPDATE_V1 && wire.id > 1)) {
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      int rc = hdr->type == MSG_CATEGORY_CREATE_V1
                   ? db_category_create(&category, &id)
                   : db_category_update(&category);
      dm_mutex_unlock(mutex);
      result = rc == 0 ? IPC_RESULT_OK : IPC_RESULT_ERROR;
    }
    send_command_result(client_fd, result);
    if (hdr->type == MSG_CATEGORY_CREATE_V1)
      ipc_write_exact(client_fd, &id, sizeof(id));
    if (result == IPC_RESULT_OK)
      ipc_broadcast_status(0, "CATS_CHANGED", 0.0f);
    break;
  }
  case MSG_CATEGORY_DELETE_V1: {
    uint32_t id = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0)
      return;
    IpcResult result = IPC_RESULT_REJECTED;
    if (id > 1) {
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      result = db_category_delete(id) == 0 ? IPC_RESULT_OK
                                            : IPC_RESULT_ERROR;
      dm_mutex_unlock(mutex);
    }
    send_command_result(client_fd, result);
    if (result == IPC_RESULT_OK)
      ipc_broadcast_status(0, "CATS_CHANGED", 0.0f);
    break;
  }
  case MSG_QUEUE_LIST:
  case MSG_QUEUE_LIST_V2: {
    Queue *rows = NULL;
    size_t count = 0;
    if (queue_list(&rows, &count) != 0 || count > UINT32_MAX) {
      uint32_t error = UINT32_MAX;
      ipc_write_exact(client_fd, &error, sizeof(error));
    } else {
      uint32_t wire_count = (uint32_t)count;
      if (ipc_write_exact(client_fd, &wire_count, sizeof(wire_count)) == 0)
        for (size_t i = 0; i < count; ++i)
          if (ipc_write_exact(client_fd, &rows[i],
                              hdr->type == MSG_QUEUE_LIST
                                  ? offsetof(Queue, rules)
                                  : sizeof(Queue)) != 0)
            break;
    }
    free(rows);
    break;
  }
  case MSG_QUEUE_CREATE:
  case MSG_QUEUE_CREATE_V2:
  case MSG_QUEUE_UPDATE_V2:
  case MSG_QUEUE_UPDATE: {
    bool create =
        hdr->type == MSG_QUEUE_CREATE || hdr->type == MSG_QUEUE_CREATE_V2;
    Queue queue = {0};
    if (ipc_read_exact(client_fd, &queue, hdr->length) != 0)
      return;
    uint32_t id = 0;
    IpcResult result = IPC_RESULT_REJECTED;
    if (queue_ipc_valid(&queue) &&
        (!queue.post_action[0] || !strcmp(queue.post_action, "none") ||
         config_post_action_enabled(queue.post_action)) &&
        (queue.id != 1 || !strcmp(queue.name, "Default")) &&
        (!create || queue.id == 0)) {
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      Queue existing;
      int rc = -1;
      if (create) {
        rc = queue_create(&queue, &id);
      } else if (hdr->type == MSG_QUEUE_UPDATE_V2) {
        rc = queue_update(&queue);
      } else if (queue_get(queue.id, &existing) == 0) {
        queue.rules = existing.rules;
        rc = queue_update(&queue);
      }
      dm_mutex_unlock(mutex);
      result = rc == 0 ? IPC_RESULT_OK : IPC_RESULT_ERROR;
    }
    send_command_result(client_fd, result);
    if (create)
      ipc_write_exact(client_fd, &id, sizeof(id));
    if (result == IPC_RESULT_OK)
      ipc_broadcast_status(0, "QUEUES_CHANGED", 0.0f);
    break;
  }
  case MSG_SET_SPEED_LIMIT_V1: {
    uint32_t id;
    uint64_t cap;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) ||
        ipc_read_exact(client_fd, &cap, sizeof(cap)))
      return;
    send_command_result(client_fd, queue_manager_set_speed_limit(id, cap) ?
                        IPC_RESULT_OK : IPC_RESULT_REJECTED);
    break;
  }
  case MSG_QUEUE_DELETE:
  case MSG_QUEUE_REORDER: {
    uint32_t id = 0;
    int32_t priority = 0;
    if (ipc_read_exact(client_fd, &id, sizeof(id)) != 0 ||
        (hdr->type == MSG_QUEUE_REORDER &&
         ipc_read_exact(client_fd, &priority, sizeof(priority)) != 0))
      return;
    IpcResult result = IPC_RESULT_REJECTED;
    if (id > 0 && (hdr->type != MSG_QUEUE_DELETE || id > 1) &&
        (hdr->type != MSG_QUEUE_REORDER ||
         (priority >= 0 && priority <= 1000))) {
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      Queue existing;
      if (queue_get(id, &existing) != 0)
        result = IPC_RESULT_NOT_FOUND;
      else {
        int rc = hdr->type == MSG_QUEUE_DELETE ? queue_delete(id)
                                                : queue_reorder(id, priority);
        if (rc == 0 && hdr->type == MSG_QUEUE_DELETE)
          queue_manager_reassign_queue_locked(id);
        result = rc == 0 ? IPC_RESULT_OK : IPC_RESULT_ERROR;
      }
      dm_mutex_unlock(mutex);
    }
    send_command_result(client_fd, result);
    if (result == IPC_RESULT_OK)
      ipc_broadcast_status(0, "QUEUES_CHANGED", 0.0f);
    break;
  }
  case MSG_LIST: {
    int count = queue_manager_count_by_status(DOWNLOAD_ACTIVE) +
                queue_manager_count_by_status(DOWNLOAD_QUEUED);
    uint32_t ucount = (uint32_t)count;
    ipc_write_exact(client_fd, &ucount, sizeof(ucount));
    break;
  }
  case MSG_LIST_ALL: {
    int n = db_count_downloads(IPC_LIST_ALL_MAX);
    if (n < 0) {
      uint32_t count = 0;
      ipc_write_exact(client_fd, &count, sizeof(count));
      break;
    }
    uint32_t count = (uint32_t)n;
    ipc_write_exact(client_fd, &count, sizeof(count));
    ListResponseContext response = {.client_fd = client_fd};
    db_visit_downloads(send_download_row, &response, IPC_LIST_ALL_MAX);
    break;
  }
  case MSG_LIST_PAGE:
  case MSG_LIST_PAGE_WITH_SIZE:
  case MSG_LIST_PAGE_WITH_CATEGORY_V1:
  case MSG_LIST_PAGE_WITH_CATEGORY_V2:
  case MSG_EXPORT_PAGE_V1: {
    uint32_t request[2];
    if (ipc_read_exact(client_fd, request, sizeof(request)) != 0)
      return;
    uint32_t limit = request[1] > IPC_LIST_PAGE_MAX ? IPC_LIST_PAGE_MAX
                                                     : request[1];
    int64_t db_total = db_count_downloads_total();
    uint32_t total = db_total < 0 ? 0
                     : db_total > UINT32_MAX ? UINT32_MAX
                                              : (uint32_t)db_total;
    PageCollectContext page = {0};
    if (db_total >= 0 && limit > 0 && request[0] < total) {
      page.rows = calloc(limit, sizeof(*page.rows));
      if (page.rows) {
        int count = db_visit_downloads_page(collect_download_row, &page,
                                            request[0], limit);
        if (count < 0)
          page.count = 0;
      }
    }
    uint32_t returned = (uint32_t)page.count;
    ipc_write_exact(client_fd, &total, sizeof(total));
    ipc_write_exact(client_fd, &returned, sizeof(returned));
    ListResponseContext response = {.client_fd = client_fd,
        .show_expiry = hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V1 ||
                       hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V2};
    for (int i = 0; i < page.count; i++) {
      if (send_download_row(&page.rows[i], &response) != 0)
        break;
      if ((hdr->type == MSG_LIST_PAGE_WITH_SIZE ||
           hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V1 ||
           hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V2 ||
           hdr->type == MSG_EXPORT_PAGE_V1) &&
          ipc_write_exact(client_fd, &page.rows[i].total_size,
                          sizeof(page.rows[i].total_size)) != 0)
        break;
      if ((hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V1 ||
           hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V2 ||
           hdr->type == MSG_EXPORT_PAGE_V1) &&
          ipc_write_exact(client_fd, &page.rows[i].category_id,
                          sizeof(page.rows[i].category_id)) != 0)
        break;
      if (hdr->type == MSG_LIST_PAGE_WITH_CATEGORY_V2 &&
          write_string(client_fd, page.rows[i].last_error) != 0)
        break;
      if (hdr->type == MSG_EXPORT_PAGE_V1 &&
          (ipc_write_exact(client_fd, &page.rows[i].media_kind, sizeof(uint32_t)) != 0 ||
           ipc_write_exact(client_fd, &page.rows[i].site_grab, sizeof(uint32_t)) != 0 ||
           ipc_write_exact(client_fd, &page.rows[i].requires_browser_context,
                           sizeof(uint32_t)) != 0))
        break;
    }
    free(page.rows);
    break;
  }
  case MSG_MIRROR_ADD_V1:
  case MSG_MIRROR_REMOVE_V1: {
    uint32_t id;
    char url[IPC_MAX_URL_LEN];
    size_t n = hdr->length - sizeof(id);
    if (ipc_read_exact(client_fd, &id, sizeof(id)) || ipc_read_exact(client_fd, url, n))
      return;
    url[n] = 0;
    int rc = -1;
    if (!memchr(url, 0, n))
      rc = hdr->type == MSG_MIRROR_ADD_V1 ? db_add_mirror(id, url) : db_remove_mirror(id, url);
    send_command_result(client_fd, rc == 0 ? IPC_RESULT_OK : IPC_RESULT_REJECTED);
    break;
  }
  case MSG_GET_DETAILS_V3:
  case MSG_MIRROR_LIST_V1:
  case MSG_GET_DETAILS:
  case MSG_GET_DETAILS_V2: {
    uint32_t id;
    if (ipc_read_exact(client_fd, &id, sizeof(id)))
      return;

    IpcDownloadDetails details = {0};
    uint8_t found = (db_get_download_details(id, &details) == 0) ? 1 : 0;

    if (hdr->type != MSG_MIRROR_LIST_V1)
      ipc_write_exact(client_fd, &found, sizeof(found));
    if (found && hdr->type != MSG_MIRROR_LIST_V1) {
      write_string(client_fd, details.cookie);
      write_string(client_fd, details.referrer);
      write_string(client_fd, details.extra_headers);
      write_string(client_fd, details.expected_sha256);
      ipc_write_exact(client_fd, &details.speed_limit_bps,
                      sizeof(details.speed_limit_bps));
      if (hdr->type != MSG_GET_DETAILS) {
        write_string(client_fd, details.auth_user);
        uint8_t has_password = details.has_password ? 1 : 0;
        ipc_write_exact(client_fd, &has_password, sizeof(has_password));
      }
    }
    if (hdr->type == MSG_MIRROR_LIST_V1 || (found && hdr->type == MSG_GET_DETAILS_V3)) {
      DbMirror *rows = NULL;
      size_t count = 0;
      uint32_t n = found && db_list_mirrors(id, &rows, &count) == 0 ? (uint32_t)count : UINT32_MAX;
      ipc_write_exact(client_fd, &n, sizeof(n));
      for (size_t i = 0; i < count; ++i)
        if (write_string(client_fd, rows[i].url) || write_string(client_fd, rows[i].status) ||
            write_string(client_fd, rows[i].last_error))
          break;
      free(rows);
    }
    break;
  }
  case MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1:
  case MSG_BROWSER_OFFER_SUBSCRIBE_V1: {
    if (hdr->type == MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1) {
      uint8_t ready = IPC_RESULT_OK;
      if (ipc_write_exact(client_fd, &ready, sizeof(ready)) != 0) break;
    }
    dm_mutex_lock(&g_client_mutex);
    for (int i = 0; i < g_client_count; i++)
      if (g_client_fds[i] == client_fd) {
        if (hdr->type == MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1)
          g_client_youtube_subscribed[i] = true;
        else
          g_client_offers_subscribed[i] = true;
        break;
      }
    dm_mutex_unlock(&g_client_mutex);
    break;
  }
  case MSG_SUBSCRIBE:
  case MSG_SUBSCRIBE_V2: {
    dm_mutex_lock(&g_client_mutex);
    for (int i = 0; i < g_client_count; i++) {
      if (g_client_fds[i] == client_fd) {
        if (hdr->type == MSG_SUBSCRIBE ||
            g_client_browser_download[i] == 0)
          g_client_subscribed[i] = true;
        g_client_v2_subscribed[i] = hdr->type == MSG_SUBSCRIBE_V2;
        break;
      }
    }
    dm_mutex_unlock(&g_client_mutex);
    break;
  }
  default:
    LOG_WARN("Unknown message type: %d", hdr->type);
    break;
  }
}

/* Server lifecycle */

static IpcConnection connect_daemon_socket(uint32_t timeout_ms) {
#ifdef _WIN32
  IpcWinEndpoint *endpoint = ipc_win_endpoint_create(0);
  if (!endpoint)
    return IPC_INVALID_CONNECTION;
  IpcConnection connection = ipc_win_pipe_connect(endpoint, timeout_ms);
  DWORD error = GetLastError();
  ipc_win_endpoint_destroy(endpoint);
  SetLastError(error);
  return connection;
#else
  (void)timeout_ms;
  char socket_path[1024];
  get_socket_path(socket_path, sizeof(socket_path));
  return ipc_unix_connect(socket_path);
#endif
}

bool ipc_server_is_running(void) {
  IpcConnection fd = connect_daemon_socket(100);
  if (!ipc_connection_valid(fd))
    return false;
  ipc_client_disconnect(fd);
  return true;
}

int ipc_server_get_pid(IpcProcessId *pid_out) {
  if (!pid_out) {
    errno = EINVAL;
    return -1;
  }
  *pid_out = 0;
#ifdef _WIN32
  IpcConnection connection = connect_daemon_socket(100);
  if (!ipc_connection_valid(connection)) {
    DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
      return 0;
    errno = error == ERROR_ACCESS_DENIED ? EACCES : EIO;
    return -1;
  }
  bool found = ipc_win_pipe_server_pid(connection, pid_out);
  ipc_client_disconnect(connection);
  if (!found) {
    errno = EIO;
    return -1;
  }
  return 1;
#else
  int fd = connect_daemon_socket(0);
  if (fd < 0)
    return errno == ENOENT || errno == ECONNREFUSED ? 0 : -1;
#ifdef SO_PEERCRED
  struct {
    pid_t pid;
    uid_t uid;
    gid_t gid;
  } credentials;
  socklen_t length = sizeof(credentials);
  int result = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length);
  int saved_errno = errno;
  close(fd);
  if (result != 0) {
    errno = saved_errno;
    return -1;
  }
  if (length != sizeof(credentials) || credentials.pid <= 0 ||
      credentials.uid != getuid()) {
    errno = EPROTO;
    return -1;
  }
  if (kill(credentials.pid, 0) != 0 && errno == ESRCH)
    return 0;
  *pid_out = credentials.pid;
  return 1;
#else
  close(fd);
  errno = ENOTSUP;
  return -1;
#endif
#endif
}

int ipc_server_start(void) {
  char socket_path[1024];
#ifdef _WIN32
  if (!g_win_endpoint || ipc_connection_valid(g_listen_fd))
    return -1;
  ipc_win_endpoint_path(g_win_endpoint, socket_path, sizeof(socket_path));
  g_listen_fd = ipc_win_pipe_listen(g_win_endpoint, true);
  if (!ipc_connection_valid(g_listen_fd)) {
    LOG_ERROR("IPC server: CreateNamedPipeW failed: %lu", GetLastError());
    return -1;
  }
#else
  if (ipc_server_is_running()) {
    LOG_ERROR("IPC server: Another daemon is already running.");
    return -1;
  }

  ipc_socket_path(socket_path, sizeof(socket_path));

  unlink(socket_path);

  g_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (g_listen_fd < 0) {
    LOG_ERROR("IPC server: socket() failed: %s", strerror(errno));
    return -1;
  }

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

  if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("IPC server: bind() failed");
    close(g_listen_fd);
    g_listen_fd = -1;
    return -1;
  }

  if (fchmod(g_listen_fd, S_IRUSR | S_IWUSR) != 0) {
    LOG_ERROR("IPC server: could not restrict socket permissions: %s",
              strerror(errno));
    close(g_listen_fd);
    unlink(socket_path);
    g_listen_fd = -1;
    return -1;
  }

  if (listen(g_listen_fd, 5) < 0) {
    LOG_ERROR("IPC server: listen() failed: %s", strerror(errno));
    close(g_listen_fd);
    unlink(socket_path);
    g_listen_fd = -1;
    return -1;
  }
#endif

  for (int i = 0; i < MAX_CLIENTS; i++) {
    g_client_fds[i] = IPC_INVALID_CONNECTION;
    g_client_subscribed[i] = false;
    g_client_browser_download[i] = 0;
    g_client_header_bytes[i] = 0;
  }
  browser_clear(&refresh_wait, sizeof(refresh_wait));
  browser_clear(g_browser_offers, sizeof(g_browser_offers));
  browser_clear(&refresh_wait, sizeof(refresh_wait));
  g_client_count = 0;

  call_once(&g_client_mutex_once, initialize_client_mutex);

  LOG_DEBUG("IPC server: Listening on %s", socket_path);
  return 0;
}

static void accept_client(IpcConnection connection) {
  dm_mutex_lock(&g_client_mutex);
  if (g_client_count < MAX_CLIENTS) {
    g_client_subscribed[g_client_count] = false;
    g_client_v2_subscribed[g_client_count] = false;
    g_client_offers_subscribed[g_client_count] = false;
    g_client_youtube_subscribed[g_client_count] = false;
    g_client_browser_download[g_client_count] = 0;
    g_client_header_bytes[g_client_count] = 0;
    g_client_fds[g_client_count++] = connection;
    LOG_DEBUG("IPC: Client connected, total=%d", g_client_count);
  } else {
    ipc_client_disconnect(connection);
    LOG_DEBUG("IPC: Too many clients, rejected connection");
  }
  dm_mutex_unlock(&g_client_mutex);
}

#ifdef _WIN32
static bool poll_windows_clients(void) {
  bool activity = false;
  if (!g_listen_fd)
    g_listen_fd = ipc_win_pipe_listen(g_win_endpoint, false);
  if (g_listen_fd && ipc_win_pipe_accept(g_listen_fd, 0)) {
    IpcConnection client = g_listen_fd;
    accept_client(client);
    g_listen_fd = ipc_win_pipe_listen(g_win_endpoint, false);
    activity = true;
  } else if (g_listen_fd && GetLastError() == ERROR_NO_DATA) {
    /* A PID probe can disconnect before accept. Keep the pipe name alive
     * while replacing that instance so a following CLI connection can wait. */
    IpcConnection abandoned = g_listen_fd;
    g_listen_fd = ipc_win_pipe_listen(g_win_endpoint, false);
    ipc_client_disconnect(abandoned);
  }

  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count;) {
    size_t remaining = sizeof(MsgHeader) - g_client_header_bytes[i];
    int count = ipc_win_pipe_try_read(
        g_client_fds[i], g_client_header[i] + g_client_header_bytes[i], remaining);
    if (count <= 0) {
      if (count < 0) {
        remove_client(i);
        activity = true;
      } else {
        ++i;
      }
      continue;
    }
    activity = true;
    g_client_header_bytes[i] += (size_t)count;
    if (g_client_header_bytes[i] != sizeof(MsgHeader)) {
      ++i;
      continue;
    }
    MsgHeader header;
    memcpy(&header, g_client_header[i], sizeof(header));
    g_client_header_bytes[i] = 0;
    if (!ipc_request_header_valid(&header)) {
      remove_client(i);
      continue;
    }

    IpcConnection client = retain_connection(g_client_fds[i]);
    dm_mutex_unlock(&g_client_mutex);
    handle_message(client, &header);
    dm_mutex_lock(&g_client_mutex);
    if (i < g_client_count && g_client_fds[i] == client)
      ++i;
    ipc_client_disconnect(client);
  }
  dm_mutex_unlock(&g_client_mutex);
  return activity;
}
#endif

void ipc_server_poll(int timeout_ms) {
  complete_manifest_adds();
  int64_t restart_at = atomic_load(&g_update_restart_at);
  if (restart_at && dm_monotonic_ms() >= restart_at) {
    atomic_store(&g_update_restart_at, 0);
#ifdef _WIN32
    if (ipc_server_request_shutdown() != 0)
      LOG_ERROR("Could not stop the daemon for the update");
#else
    (void)kill(getpid(), SIGTERM);
#endif
  }

  browser_expire_offers();
#ifdef _WIN32
  ULONGLONG deadline = GetTickCount64() + (timeout_ms > 0 ? timeout_ms : 0);
  while (!ipc_daemon_shutdown_requested() && !poll_windows_clients()) {
    ULONGLONG now = GetTickCount64();
    if (now >= deadline)
      break;
    dm_thread_sleep_ms(deadline - now < 10 ? (unsigned)(deadline - now) : 10);
  }
#else
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(g_listen_fd, &rfds);
  int max_fd = g_listen_fd;

  for (int i = 0; i < g_client_count; i++) {
    FD_SET(g_client_fds[i], &rfds);
    if (g_client_fds[i] > max_fd)
      max_fd = g_client_fds[i];
  }

  struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);

  if (ready < 0) {
    if (errno == EINTR)
      return;
    LOG_ERROR("select() error: %s", strerror(errno));
    return;
  }
  if (ready == 0)
    return;

  if (FD_ISSET(g_listen_fd, &rfds)) {
    int new_fd = accept(g_listen_fd, NULL, NULL);
    if (new_fd >= 0)
      accept_client(new_fd);
  }

  for (int i = 0; i < g_client_count; i++) {
    if (!FD_ISSET(g_client_fds[i], &rfds))
      continue;

    size_t remaining = sizeof(MsgHeader) - g_client_header_bytes[i];
    ssize_t n =
        recv(g_client_fds[i], g_client_header[i] + g_client_header_bytes[i],
             remaining, MSG_DONTWAIT);

    if (n == 0) {
      LOG_DEBUG("IPC: Client disconnected (fd=%d)", g_client_fds[i]);
      dm_mutex_lock(&g_client_mutex);
      remove_client(i);
      dm_mutex_unlock(&g_client_mutex);
      i--;
    } else if (n > 0) {
      g_client_header_bytes[i] += (size_t)n;
      if (g_client_header_bytes[i] != sizeof(MsgHeader))
        continue;

      MsgHeader hdr;
      memcpy(&hdr, g_client_header[i], sizeof(hdr));
      g_client_header_bytes[i] = 0;
      if (!ipc_request_header_valid(&hdr)) {
        LOG_WARN("IPC: Invalid frame type=%d len=%u from fd=%d", hdr.type,
                 hdr.length, g_client_fds[i]);
        dm_mutex_lock(&g_client_mutex);
        remove_client(i);
        dm_mutex_unlock(&g_client_mutex);
        i--;
        continue;
      }
      LOG_DEBUG("IPC: Received type=%d len=%u from fd=%d", hdr.type, hdr.length,
                g_client_fds[i]);
      handle_message(g_client_fds[i], &hdr);
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      dm_mutex_lock(&g_client_mutex);
      remove_client(i);
      dm_mutex_unlock(&g_client_mutex);
      i--;
    }
  }
#endif

  if (g_config_broadcast_pending) {
    g_config_broadcast_pending = false;
    ipc_broadcast_config_changed();
  }
}

void ipc_server_stop(void) {
  while (atomic_load(&g_update_check_workers) || atomic_load(&g_update_install_active))
    dm_thread_sleep_ms(20);
  update_progress("", 0, NULL);
  atomic_store(&g_update_restart_at, 0);
#ifdef _WIN32
  if (g_win_endpoint)
    ipc_win_request_shutdown(g_win_endpoint);
#endif
  call_once(&g_client_mutex_once, initialize_client_mutex);
  dm_mutex_lock(&g_client_mutex);
  g_manifest_generation++;
  MediaInfoJob *pending = g_manifest_add_completed;
  g_manifest_add_completed = NULL;
  for (int i = 0; i < g_client_count; i++)
    ipc_client_disconnect(g_client_fds[i]);
  g_client_count = 0;
  ipc_client_disconnect(g_listen_fd);
  g_listen_fd = IPC_INVALID_CONNECTION;
  dm_mutex_unlock(&g_client_mutex);
  while (pending) {
    MediaInfoJob *next = pending->next;
    free_manifest_job(pending);
    pending = next;
  }

#ifndef _WIN32
  char socket_path[1024];
  get_socket_path(socket_path, sizeof(socket_path));
  unlink(socket_path);
#endif
  browser_clear(&refresh_wait, sizeof(refresh_wait));
  browser_clear(g_browser_offers, sizeof(g_browser_offers));
  browser_clear(&refresh_wait, sizeof(refresh_wait));
}

/* Client lifecycle */

IpcConnection ipc_client_connect(void) {
  IpcConnection fd = connect_daemon_socket(100);
  if (!ipc_connection_valid(fd))
    return IPC_INVALID_CONNECTION;
  LOG_DEBUG("IPC client connected");
  return fd;
}

void ipc_client_disconnect(IpcConnection fd) {
#ifdef _WIN32
  ipc_win_pipe_close(fd);
#else
  if (fd >= 0)
    close(fd);
#endif
}

int ipc_client_try_read(IpcConnection sock, void *buf, size_t len) {
  if (!ipc_connection_valid(sock))
    return -1;
  if (!len)
    return 0;
#ifdef _WIN32
  return ipc_win_pipe_try_read(sock, buf, len);
#else
  if (len > IPC_MAX_FRAME_SIZE)
    len = IPC_MAX_FRAME_SIZE;
  ssize_t received = recv(sock, buf, len, MSG_DONTWAIT);
  if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
    return 0;
  return received > 0 ? (int)received : -1;
#endif
}

/* High‑level request / response */

static cJSON *add_options_json(MsgType type, const IpcDownloadOptions *options,
                               bool auto_filename) {
  bool with_mirrors = type == MSG_ADD_DOWNLOAD_MIRRORS_V1;
  bool directory = with_mirrors || type == MSG_ADD_DOWNLOAD_V3 || type == MSG_ADD_MANIFEST_V1;
  bool structured = directory || type == MSG_ADD_DOWNLOAD_V2;
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;
  if (structured)
    cJSON_AddBoolToObject(root, "auto_filename", auto_filename);
  if (with_mirrors) {
    cJSON *array = cJSON_AddArrayToObject(root, "mirrors");
    for (unsigned i = 0; i < options->mirror_count; ++i)
      if (!cJSON_AddItemToArray(array, cJSON_CreateString(options->mirrors[i]))) {
        cJSON_Delete(root);
        return NULL;
      }
  }
  if (directory)
    cJSON_AddBoolToObject(root, "auto_directory",
                          options && options->auto_directory);
  if (options && options->cookie && options->cookie[0])
    cJSON_AddStringToObject(root, "cookie", options->cookie);
  if (options && options->referrer && options->referrer[0])
    cJSON_AddStringToObject(root, "referrer", options->referrer);
  if (options && options->extra_headers && options->extra_headers[0])
    cJSON_AddStringToObject(root, "extra_headers", options->extra_headers);
  if (options && options->expected_sha256 && options->expected_sha256[0])
    cJSON_AddStringToObject(root, "expected_sha256",
                            options->expected_sha256);
  if (options && options->speed_limit_bps > 0)
    cJSON_AddNumberToObject(root, "speed_limit_bps",
                            (double)options->speed_limit_bps);
  cJSON *credentials = root;
  if (options && options->negotiated_auth) {
    credentials = cJSON_AddObjectToObject(root, "negotiated_auth");
    if (!credentials) {
      cJSON_Delete(root);
      return NULL;
    }
  }
  if (options && options->auth_user && options->auth_user[0])
    cJSON_AddStringToObject(credentials, "auth_user", options->auth_user);
  if (options && options->auth_password && options->auth_password[0])
    cJSON_AddStringToObject(credentials, "auth_password", options->auth_password);
  if (structured && options && options->queue_id)
    cJSON_AddNumberToObject(root, "queue_id", options->queue_id);
  return root;
}

static int send_manifest_request(IpcConnection sock, const char *url, const char *dest_path,
                                 const IpcDownloadOptions *options,
                                 const IpcManifestSelection *selection) {
  MsgType type = dest_path ? MSG_ADD_MANIFEST_V1 : MSG_MANIFEST_PROBE_V1;
  if (!ipc_connection_valid(sock) || !url || (options && options->mirror_count)) return -1;
  cJSON *root = add_options_json(type, options, dest_path != NULL);
  if (!root) return -1;
  bool encoded = cJSON_AddStringToObject(root, "url", url) &&
      (!dest_path || cJSON_AddStringToObject(root, "dest_path", dest_path));
  if (encoded && selection) {
    cJSON *tracks = cJSON_AddObjectToObject(root, "selection");
    encoded = tracks &&
        (!selection->video || cJSON_AddStringToObject(tracks, "video", selection->video)) &&
        (!selection->audio || cJSON_AddStringToObject(tracks, "audio", selection->audio)) &&
        (!selection->subtitle || cJSON_AddStringToObject(tracks, "subtitle", selection->subtitle));
  }
  char *json = encoded ? cJSON_PrintUnformatted(root) : NULL;
  cJSON_Delete(root);
  if (!json) return -1;
  size_t length = strlen(json);
  MsgHeader header = {.length = (uint32_t)length, .type = type};
  bool sent = length <= IPC_MAX_FRAME_SIZE &&
      ipc_write_exact(sock, &header, sizeof(header)) == 0 &&
      ipc_write_exact(sock, json, length) == 0;
  browser_clear(json, length);
  cJSON_free(json);
  return sent ? 0 : -1;
}

int ipc_probe_manifest(IpcConnection sock, const char *url,
                       const IpcDownloadOptions *options, const IpcManifestSelection *selection,
                       char reply[IPC_MAX_FRAME_SIZE + 1]) {
  uint32_t size;
  if (send_manifest_request(sock, url, NULL, options, selection) != 0 ||
      ipc_read_exact(sock, &size, sizeof(size)) != 0 || size == 0 || size > IPC_MAX_FRAME_SIZE ||
      ipc_read_exact(sock, reply, size) != 0) return -1;
  reply[size] = 0;
  return 0;
}

int ipc_add_manifest(IpcConnection sock, const char *url, const char *dest_path,
                     const IpcDownloadOptions *options, const IpcManifestSelection *selection,
                     IpcAddResponse *out) {
  if (!dest_path || !out || send_manifest_request(sock, url, dest_path, options, selection) != 0)
    return -1;
  return ipc_read_exact(sock, out, sizeof(*out));
}

static int send_add_download(IpcConnection sock, MsgType type, const char *url,
                             const char *dest_path,
                             const IpcDownloadOptions *options,
                             bool auto_filename, IpcAddResponse *out) {
  if (sock < 0 || !url || !dest_path)
    return -1;

  bool with_mirrors = type == MSG_ADD_DOWNLOAD_MIRRORS_V1;
  if (with_mirrors && (!options || !options->mirror_count || options->mirror_count > IPC_MAX_MIRRORS))
    return -1;
  char *options_json = NULL;
  if (options || type == MSG_ADD_DOWNLOAD_V2 || type == MSG_ADD_DOWNLOAD_V3) {
    cJSON *root = add_options_json(type, options, auto_filename);
    if (!root) return -1;
    options_json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!options_json)
      return -1;
  }

  const char *json_str = options_json ? options_json : "";
  uint32_t payload = 4 + (uint32_t)strlen(url) + 4 +
                     (uint32_t)strlen(dest_path) + 4 +
                     (uint32_t)strlen(json_str);

  if (payload > IPC_MAX_FRAME_SIZE) {
    cJSON_free(options_json);
    return -1;
  }
  MsgHeader hdr = {.length = payload, .type = type};
  bool sent = ipc_write_exact(sock, &hdr, sizeof(hdr)) == 0;
  if (sent)
    sent = ipc_write_exact(sock, &(uint32_t){(uint32_t)strlen(url)},
                           sizeof(uint32_t)) == 0;
  if (sent && url[0] != '\0')
    sent = ipc_write_exact(sock, url, strlen(url)) == 0;
  if (sent)
    sent = ipc_write_exact(sock, &(uint32_t){(uint32_t)strlen(dest_path)},
                           sizeof(uint32_t)) == 0;
  if (sent && dest_path[0] != '\0')
    sent = ipc_write_exact(sock, dest_path, strlen(dest_path)) == 0;
  if (sent)
    sent = ipc_write_exact(sock, &(uint32_t){(uint32_t)strlen(json_str)},
                           sizeof(uint32_t)) == 0;
  if (sent && json_str[0] != '\0')
    sent = ipc_write_exact(sock, json_str, strlen(json_str)) == 0;

  IpcAddResponse response = {0};
  if (sent && (with_mirrors || type == MSG_ADD_DOWNLOAD_V2 || type == MSG_ADD_DOWNLOAD_V3))
    sent = ipc_read_exact(sock, &response, sizeof(response)) == 0;
  else if (sent) {
    sent = ipc_read_exact(sock, &response.id, sizeof(response.id)) == 0;
    response.result = response.id ? IPC_RESULT_OK : IPC_RESULT_ERROR;
  }

  if (options_json)
    cJSON_free(options_json);
  if (out)
    *out = response;
  return sent ? 0 : -1;
}

uint32_t ipc_send_add_download(IpcConnection sock, const char *url, const char *dest_path,
                               const IpcDownloadOptions *options) {
  IpcAddResponse response = {0};
  return send_add_download(sock, MSG_ADD_DOWNLOAD, url, dest_path, options,
                           false, &response) == 0 ? response.id : 0;
}

uint32_t ipc_send_add_download_auto(IpcConnection sock, const char *url,
                                    const char *dest_path,
                                    const IpcDownloadOptions *options) {
  IpcAddResponse response = {0};
  return send_add_download(sock, MSG_ADD_DOWNLOAD_AUTO, url, dest_path,
                           options, true, &response) == 0 ? response.id : 0;
}

int ipc_send_add_download_v2(IpcConnection sock, const char *url, const char *dest_path,
                             const IpcDownloadOptions *options,
                             bool auto_filename, IpcAddResponse *out) {
  if (!out)
    return -1;
  return send_add_download(sock, MSG_ADD_DOWNLOAD_V2, url, dest_path, options,
                           auto_filename, out);
}

int ipc_send_add_download_v3(IpcConnection sock, const char *url, const char *dest_path,
                             const IpcDownloadOptions *options,
                             bool auto_filename, IpcAddResponse *out) {
  if (!out)
    return -1;
  MsgType type = options && options->mirror_count ? MSG_ADD_DOWNLOAD_MIRRORS_V1 : MSG_ADD_DOWNLOAD_V3;
  return send_add_download(sock, type, url, dest_path, options, auto_filename, out);
}

IpcConnection ipc_client_connect_timeout(int timeout_ms) {
#ifdef _WIN32
  uint32_t timeout = timeout_ms > 0 ? (uint32_t)timeout_ms : 30000;
  IpcConnection fd = connect_daemon_socket(timeout);
  if (ipc_connection_valid(fd))
    ipc_win_pipe_set_timeout(fd, timeout);
#else
  IpcConnection fd = ipc_client_connect();
  if (!ipc_connection_valid(fd))
    return IPC_INVALID_CONNECTION;

  struct timeval tv;
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
  return fd;
}

int ipc_client_hello(IpcConnection sock, uint16_t *daemon_version) {
  if (!daemon_version)
    return -1;
  MsgHeader hello = {.length = 0, .type = MSG_HELLO};
  if (ipc_write_exact(sock, &hello, sizeof(hello)) != 0 ||
      ipc_read_exact(sock, daemon_version, sizeof(*daemon_version)) != 0)
    return -1;
  return 0;
}

IpcConnection ipc_client_connect_compatible(int timeout_ms, uint16_t *daemon_version) {
  int hello_timeout_ms = timeout_ms < 0 ? 1500 : timeout_ms;
  IpcConnection fd = ipc_client_connect_timeout(hello_timeout_ms);
  if (!ipc_connection_valid(fd))
    return IPC_INVALID_CONNECTION;
  uint16_t version = 1;
  if (ipc_client_hello(fd, &version) != 0) {
    ipc_client_disconnect(fd);
    fd = ipc_client_connect_timeout(hello_timeout_ms);
    if (!ipc_connection_valid(fd))
      return IPC_INVALID_CONNECTION;
    version = 1;
  }
  if (version < 2)
    LOG_WARN("IPC daemon version %u differs from client version %u; using v1 messages",
             (unsigned)version, (unsigned)IPC_PROTOCOL_VERSION);
  if (daemon_version)
    *daemon_version = version;
  if (timeout_ms < 0) {
#ifdef _WIN32
    ipc_win_pipe_set_timeout(fd, 30000);
#else
    struct timeval blocking = {0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &blocking,
                   sizeof(blocking)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &blocking,
                   sizeof(blocking)) != 0) {
      ipc_client_disconnect(fd);
      return IPC_INVALID_CONNECTION;
    }
#endif
  }
  return fd;
}

int ipc_send_pause(IpcConnection sock, uint32_t id) {
  MsgHeader hdr = {.length = sizeof(uint32_t), .type = MSG_PAUSE};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  if (ipc_write_exact(sock, &id, sizeof(id)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_send_refresh_url(IpcConnection sock, uint32_t id) {
  MsgHeader hdr = {.length = sizeof(id), .type = MSG_REFRESH_URL};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_write_exact(sock, &id, sizeof(id)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_send_resume(IpcConnection sock, uint32_t id) {
  MsgHeader hdr = {.length = sizeof(uint32_t), .type = MSG_RESUME};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  if (ipc_write_exact(sock, &id, sizeof(id)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_send_cancel(IpcConnection sock, uint32_t id) {
  MsgHeader hdr = {.length = sizeof(uint32_t), .type = MSG_CANCEL};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  if (ipc_write_exact(sock, &id, sizeof(id)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_send_remove_download(IpcConnection sock, uint32_t id, bool delete_file,
                             IpcResult *out) {
  if (sock < 0 || !id || !out)
    return -1;
  MsgHeader hdr = {.length = sizeof(id) + sizeof(uint8_t),
                   .type = MSG_REMOVE_DOWNLOAD};
  uint8_t flag = delete_file ? 1 : 0;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_write_exact(sock, &id, sizeof(id)) != 0 ||
      ipc_write_exact(sock, &flag, sizeof(flag)) != 0 ||
      ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  *out = (IpcResult)result;
  return 0;
}

int ipc_send_queue_list(IpcConnection sock, bool v2, Queue *out, int max) {
  if (sock < 0 || !out || max < 0)
    return -1;
  MsgHeader hdr = {.length = 0,
                   .type = v2 ? MSG_QUEUE_LIST_V2 : MSG_QUEUE_LIST};
  uint32_t count = 0;
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_read_exact(sock, &count, sizeof(count)) != 0 ||
      count == UINT32_MAX || count > INT32_MAX)
    return -1;
  for (uint32_t i = 0; i < count; i++) {
    Queue row = {0};
    if (ipc_read_exact(sock, &row, v2 ? sizeof(row) : offsetof(Queue, rules)) !=
        0)
      return -1;
    if (i < (uint32_t)max)
      out[i] = row;
  }
  return (int)count;
}

int ipc_send_queue_create(IpcConnection sock, bool v2, const Queue *queue,
                          uint32_t *out_id) {
  if (sock < 0 || !queue || !out_id)
    return -1;
  *out_id = 0;
  MsgHeader hdr = {.length = v2 ? sizeof(*queue) : offsetof(Queue, rules),
                   .type = v2 ? MSG_QUEUE_CREATE_V2 : MSG_QUEUE_CREATE};
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_write_exact(sock, queue, hdr.length) != 0 ||
      ipc_read_exact(sock, &result, sizeof(result)) != 0 ||
      ipc_read_exact(sock, out_id, sizeof(*out_id)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

static int queue_command(IpcConnection sock, MsgType type, const void *payload,
                         uint32_t length) {
  if (sock < 0 || !payload)
    return -1;
  MsgHeader hdr = {.length = length, .type = type};
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_write_exact(sock, payload, length) != 0 ||
      ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result;
}

int ipc_send_speed_limit(IpcConnection sock, uint32_t id, uint64_t cap) {
  uint8_t payload[sizeof(id) + sizeof(cap)];
  memcpy(payload, &id, sizeof(id));
  memcpy(payload + sizeof(id), &cap, sizeof(cap));
  return queue_command(sock, MSG_SET_SPEED_LIMIT_V1, payload, sizeof(payload));
}

int ipc_send_queue_update(IpcConnection sock, bool v2, const Queue *queue) {
  if (!queue)
    return -1;
  return queue_command(sock, v2 ? MSG_QUEUE_UPDATE_V2 : MSG_QUEUE_UPDATE, queue,
                       v2 ? sizeof(*queue) : offsetof(Queue, rules));
}

int ipc_send_queue_delete(IpcConnection sock, uint32_t id) {
  return queue_command(sock, MSG_QUEUE_DELETE, &id, sizeof(id));
}

int ipc_send_queue_reorder(IpcConnection sock, uint32_t id, int priority) {
  int32_t payload[2] = {(int32_t)id, priority};
  return queue_command(sock, MSG_QUEUE_REORDER, payload, sizeof(payload));
}

int ipc_send_category_list_v1(IpcConnection sock, IpcCategoryV1 *out, int max) {
  if (sock < 0 || !out || max < 0)
    return -1;
  MsgHeader hdr = {.length = 0, .type = MSG_CATEGORY_LIST_V1};
  uint32_t count = 0;
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_read_exact(sock, &count, sizeof(count)) != 0 ||
      count > IPC_CATEGORY_MAX)
    return -1;
  for (uint32_t i = 0; i < count; ++i) {
    IpcCategoryV1 row;
    if (ipc_read_exact(sock, &row, sizeof(row)) != 0)
      return -1;
    if (i < (uint32_t)max)
      out[i] = row;
  }
  return count > (uint32_t)max ? -1 : (int)count;
}

int ipc_send_category_create_v1(IpcConnection sock, const IpcCategoryV1 *category,
                                uint32_t *out_id) {
  if (!category || !out_id)
    return -1;
  *out_id = 0;
  int result = queue_command(sock, MSG_CATEGORY_CREATE_V1, category,
                             sizeof(*category));
  if (result < 0 || ipc_read_exact(sock, out_id, sizeof(*out_id)) != 0)
    return -1;
  return result;
}

int ipc_send_category_update_v1(IpcConnection sock, const IpcCategoryV1 *category) {
  return category ? queue_command(sock, MSG_CATEGORY_UPDATE_V1, category,
                                  sizeof(*category)) : -1;
}

int ipc_send_category_delete_v1(IpcConnection sock, uint32_t id) {
  return queue_command(sock, MSG_CATEGORY_DELETE_V1, &id, sizeof(id));
}

static int read_download_rows(IpcConnection sock, uint32_t count,
                              IpcDownloadRecord *out, int max,
                              bool with_size, bool with_category,
                              bool with_export, bool with_error) {
  int n = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t id;
    char url[IPC_MAX_URL_LEN];
    char dest_path[IPC_MAX_PATH_LEN];
    char status[16];
    char detail[sizeof(out->last_error)] = {0};
    float progress;
    uint64_t total_size = 0;
    uint32_t category_id = 0;
    uint32_t media_kind = 0, site_grab = 0, requires_browser_context = 0;

    if (ipc_read_exact(sock, &id, sizeof(id)) != 0 ||
        read_string(sock, url, sizeof(url)) != 0 ||
        read_string(sock, dest_path, sizeof(dest_path)) != 0 ||
        read_string(sock, status, sizeof(status)) != 0 ||
        ipc_read_exact(sock, &progress, sizeof(progress)) != 0 ||
        (with_size &&
         ipc_read_exact(sock, &total_size, sizeof(total_size)) != 0) ||
        (with_category &&
         ipc_read_exact(sock, &category_id, sizeof(category_id)) != 0) ||
        (with_error && read_string(sock, detail, sizeof(detail)) != 0) ||
        (with_export &&
         (ipc_read_exact(sock, &media_kind, sizeof(media_kind)) != 0 ||
          ipc_read_exact(sock, &site_grab, sizeof(site_grab)) != 0 ||
          ipc_read_exact(sock, &requires_browser_context,
                         sizeof(requires_browser_context)) != 0)))
      return -1;

    if (n < max) {
      memcpy(out[n].last_error, detail, sizeof(detail));
      out[n].id = id;
      strncpy(out[n].url, url, sizeof(out[n].url) - 1);
      out[n].url[sizeof(out[n].url) - 1] = '\0';
      strncpy(out[n].dest_path, dest_path, sizeof(out[n].dest_path) - 1);
      out[n].dest_path[sizeof(out[n].dest_path) - 1] = '\0';
      strncpy(out[n].status, status, sizeof(out[n].status) - 1);
      out[n].status[sizeof(out[n].status) - 1] = '\0';
      out[n].progress = progress;
      out[n].total_size = total_size;
      out[n].category_id = category_id;
      out[n].media_kind = media_kind;
      out[n].site_grab = site_grab;
      out[n].requires_browser_context = requires_browser_context;
      n++;
    }
  }
  return n;
}

int ipc_send_list_all(IpcConnection sock, IpcDownloadRecord *out, int max) {
  if (!out || max <= 0)
    return -1;
  MsgHeader hdr = {.length = 0, .type = MSG_LIST_ALL};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  uint32_t count = 0;
  if (ipc_read_exact(sock, &count, sizeof(count)) != 0)
    return -1;
  return read_download_rows(sock, count, out, max, false, false, false, false);
}

static int send_list_page_type(IpcConnection sock, MsgType type, uint32_t offset,
                               uint32_t limit, IpcDownloadRecord *out, int max,
                               uint32_t *total_out) {
  if (!out || max <= 0 || !total_out)
    return -1;
  MsgHeader hdr = {.length = sizeof(uint32_t) * 2, .type = type};
  uint32_t request[2] = {offset, limit};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0 ||
      ipc_write_exact(sock, request, sizeof(request)) != 0)
    return -1;
  uint32_t total = 0, returned = 0;
  if (ipc_read_exact(sock, &total, sizeof(total)) != 0 ||
      ipc_read_exact(sock, &returned, sizeof(returned)) != 0 ||
      returned > IPC_LIST_PAGE_MAX)
    return -1;
  int count = read_download_rows(sock, returned, out, max,
                                 type != MSG_LIST_PAGE,
                                 type == MSG_LIST_PAGE_WITH_CATEGORY_V1 ||
                                     type == MSG_LIST_PAGE_WITH_CATEGORY_V2 ||
                                     type == MSG_EXPORT_PAGE_V1,
                                 type == MSG_EXPORT_PAGE_V1, type == MSG_LIST_PAGE_WITH_CATEGORY_V2);
  if (count >= 0)
    *total_out = total;
  return count;
}

int ipc_send_list_page(IpcConnection sock, uint32_t offset, uint32_t limit,
                       IpcDownloadRecord *out, int max, uint32_t *total_out) {
  return send_list_page_type(sock, MSG_LIST_PAGE, offset, limit, out, max,
                             total_out);
}

int ipc_send_list_page_with_size(IpcConnection sock, uint32_t offset, uint32_t limit,
                                  IpcDownloadRecord *out, int max,
                                  uint32_t *total_out) {
  return send_list_page_type(sock, MSG_LIST_PAGE_WITH_SIZE, offset, limit,
                             out, max, total_out);
}

int ipc_send_list_page_with_category_v1(IpcConnection sock, uint32_t offset,
                                         uint32_t limit, IpcDownloadRecord *out,
                                         int max, uint32_t *total_out) {
  return send_list_page_type(sock, MSG_LIST_PAGE_WITH_CATEGORY_V1, offset,
                             limit, out, max, total_out);
}

int ipc_send_list_page_with_category_v2(IpcConnection sock, uint32_t offset,
                                         uint32_t limit, IpcDownloadRecord *out,
                                         int max, uint32_t *total_out) {
  return send_list_page_type(sock, MSG_LIST_PAGE_WITH_CATEGORY_V2, offset,
                             limit, out, max, total_out);
}

int ipc_send_export_page_v1(IpcConnection sock, uint32_t offset, uint32_t limit,
                            IpcDownloadRecord *out, int max,
                            uint32_t *total_out) {
  return send_list_page_type(sock, MSG_EXPORT_PAGE_V1, offset, limit, out, max,
                             total_out);
}

static int send_get_details_type(IpcConnection sock, MsgType type, uint32_t id,
                                 IpcDownloadDetails *out) {
  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  MsgHeader hdr = {.length = sizeof(id), .type = type};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  if (ipc_write_exact(sock, &id, sizeof(id)) != 0)
    return -1;

  uint8_t found = 0;
  if (ipc_read_exact(sock, &found, sizeof(found)) != 0)
    return -1;
  if (!found)
    return -1;

  if (read_string(sock, out->cookie, sizeof(out->cookie)) != 0 ||
      read_string(sock, out->referrer, sizeof(out->referrer)) != 0 ||
      read_string(sock, out->extra_headers, sizeof(out->extra_headers)) != 0 ||
      read_string(sock, out->expected_sha256, sizeof(out->expected_sha256)) !=
          0)
    return -1;
  if (ipc_read_exact(sock, &out->speed_limit_bps,
                     sizeof(out->speed_limit_bps)) != 0)
    return -1;
  if (type == MSG_GET_DETAILS_V2) {
    if (read_string(sock, out->auth_user, sizeof(out->auth_user)) != 0)
      return -1;
    uint8_t has_password = 0;
    if (ipc_read_exact(sock, &has_password, sizeof(has_password)) != 0)
      return -1;
    out->has_password = has_password != 0;
  }
  return 0;
}

int ipc_send_get_details(IpcConnection sock, uint32_t id, IpcDownloadDetails *out) {
  return send_get_details_type(sock, MSG_GET_DETAILS, id, out);
}

int ipc_send_get_details_v2(IpcConnection sock, uint32_t id, IpcDownloadDetails *out) {
  return send_get_details_type(sock, MSG_GET_DETAILS_V2, id, out);
}

void ipc_send_subscribe(IpcConnection sock) {
  MsgHeader hdr = {.length = 0, .type = MSG_SUBSCRIBE};
  ipc_write_exact(sock, &hdr, sizeof(hdr));
}

int ipc_send_subscribe_v2(IpcConnection sock) {
  MsgHeader hdr = {.length = 0, .type = MSG_SUBSCRIBE_V2};
  return ipc_write_exact(sock, &hdr, sizeof(hdr));
}

int ipc_send_reload_config(IpcConnection sock) {
  MsgHeader hdr = {.length = 0, .type = MSG_RELOAD_CONFIG};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_send_import_json_v1(IpcConnection sock, const char *path, bool replace,
                            IpcResult *result) {
  if (sock < 0 || !path || !result)
    return -1;
  size_t length = strlen(path);
  if (length == 0 || length >= IPC_MAX_PATH_LEN)
    return -1;
  MsgHeader header = {.length = (uint32_t)(length + 1),
                      .type = MSG_IMPORT_JSON_V1};
  uint8_t mode = replace ? 2 : 1, reply = IPC_RESULT_ERROR;
  if (ipc_write_exact(sock, &header, sizeof(header)) != 0 ||
      ipc_write_exact(sock, &mode, sizeof(mode)) != 0 ||
      ipc_write_exact(sock, path, length) != 0 ||
      ipc_read_exact(sock, &reply, sizeof(reply)) != 0)
    return -1;
  *result = (IpcResult)reply;
  return 0;
}

static int browser_write_request(IpcConnection sock, MsgType type, const void *payload,
                                 uint32_t size) {
  if (!ipc_connection_valid(sock) || size > IPC_MAX_FRAME_SIZE)
    return -1;
  MsgHeader header = {.length = size, .type = type};
  if (ipc_write_exact(sock, &header, sizeof(header)) != 0)
    return -1;
  return size ? ipc_write_exact(sock, payload, size) : 0;
}

int ipc_browser_offer(IpcConnection sock, const IpcBrowserOffer *offer,
                      IpcBrowserOffer *out) {
  if (!offer || !out || !offer->request_id[0] || !offer->url[0])
    return -1;
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return -1;
  cJSON_AddStringToObject(root, "request_id", offer->request_id);
  cJSON_AddStringToObject(root, "url", offer->url);
  cJSON_AddStringToObject(root, "filename", offer->filename);
  cJSON_AddStringToObject(root, "mime", offer->mime);
  cJSON_AddStringToObject(root, "referrer", offer->referrer);
  cJSON_AddNumberToObject(root, "total_bytes", (double)offer->total_bytes);
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return -1;
  size_t length = strlen(json);
  int result = -1;
  if (length <= IPC_MAX_FRAME_SIZE &&
      browser_write_request(sock, MSG_BROWSER_OFFER, json,
                            (uint32_t)length) == 0 &&
      ipc_read_exact(sock, out, sizeof(*out)) == 0 && out->offer_id)
    result = 0;
  cJSON_free(json);
  return result;
}

int ipc_browser_get_offer(IpcConnection sock, uint32_t offer_id, IpcBrowserOffer *out) {
  if (!out || !offer_id ||
      browser_write_request(sock, MSG_BROWSER_GET_OFFER, &offer_id,
                            sizeof(offer_id)) != 0 ||
      ipc_read_exact(sock, out, sizeof(*out)) != 0)
    return -1;
  return out->offer_id ? 0 : -1;
}

int ipc_browser_context_info_v1(IpcConnection sock, uint32_t offer_id, uint32_t *flags) {
  if (!flags || !offer_id ||
      browser_write_request(sock, MSG_BROWSER_CONTEXT_INFO_V1, &offer_id,
                             sizeof(offer_id)) != 0)
    return -1;
  return ipc_read_exact(sock, flags, sizeof(*flags));
}

int ipc_browser_kind_info_v1(IpcConnection sock, uint32_t offer_id, uint32_t *kind) {
  if (!kind || !offer_id ||
      browser_write_request(sock, MSG_BROWSER_KIND_INFO_V1, &offer_id,
                            sizeof(offer_id)) != 0)
    return -1;
  return ipc_read_exact(sock, kind, sizeof(*kind));
}
int ipc_browser_site_capability_v1(IpcConnection sock, uint32_t offer_id, bool *eligible) {
  uint32_t value = 0;
  if (!eligible || !offer_id ||
      browser_write_request(sock, MSG_BROWSER_SITE_CAPABILITY_V1, &offer_id,
                            sizeof(offer_id)) != 0 ||
      ipc_read_exact(sock, &value, sizeof(value)) != 0)
    return -1;
  *eligible = value != 0;
  return 0;
}
int ipc_browser_site_format_info_v1(IpcConnection sock, uint32_t offer_id,
                                    IpcBrowserSiteFormatV1 *out) {
  if (!out || !offer_id ||
      browser_write_request(sock, MSG_BROWSER_FORMAT_INFO_V1, &offer_id,
                            sizeof(offer_id)) != 0)
    return -1;
  return ipc_read_exact(sock, out, sizeof(*out));
}

static int browser_confirm_request(IpcConnection sock, MsgType type, uint32_t offer_id,
                                   const char *dest_path, IpcAddResponse *out) {
  if (!offer_id || !dest_path || !out)
    return -1;
  size_t len = strlen(dest_path);
  if (!len || len >= IPC_MAX_PATH_LEN)
    return -1;
  char payload[sizeof(uint32_t) * 2 + IPC_MAX_PATH_LEN];
  uint32_t wire_len = (uint32_t)len;
  memcpy(payload, &offer_id, sizeof(offer_id));
  memcpy(payload + sizeof(offer_id), &wire_len, sizeof(wire_len));
  memcpy(payload + sizeof(uint32_t) * 2, dest_path, len);
  if (browser_write_request(sock, type, payload,
                            (uint32_t)(sizeof(uint32_t) * 2 + len)) != 0)
    return -1;
  if (type == MSG_BROWSER_CONFIRM_V2 ||
      type == MSG_BROWSER_CONFIRM_SITE_V1) {
    if (ipc_read_exact(sock, out, sizeof(*out)) != 0)
      return -1;
  } else {
    if (ipc_read_exact(sock, &out->id, sizeof(out->id)) != 0)
      return -1;
    out->result = out->id ? IPC_RESULT_OK : IPC_RESULT_ERROR;
  }
  return out->id ? 0 : -1;
}

int ipc_browser_confirm(IpcConnection sock, uint32_t offer_id, const char *dest_path,
                        uint32_t *download_id) {
  if (!download_id)
    return -1;
  IpcAddResponse response = {0};
  int result = browser_confirm_request(sock, MSG_BROWSER_CONFIRM, offer_id,
                                       dest_path, &response);
  *download_id = response.id;
  return result;
}

int ipc_browser_confirm_v2(IpcConnection sock, uint32_t offer_id, const char *dest_path,
                           IpcAddResponse *out) {
  return browser_confirm_request(sock, MSG_BROWSER_CONFIRM_V2, offer_id,
                                 dest_path, out);
}
int ipc_browser_confirm_site_v1(IpcConnection sock, uint32_t offer_id,
                                const char *dest_path, IpcAddResponse *out) {
  return browser_confirm_request(sock, MSG_BROWSER_CONFIRM_SITE_V1, offer_id,
                                 dest_path, out);
}

int ipc_browser_dismiss(IpcConnection sock, uint32_t offer_id) {
  if (!offer_id || browser_write_request(sock, MSG_BROWSER_DISMISS, &offer_id,
                                         sizeof(offer_id)) != 0)
    return -1;
  uint8_t result = IPC_RESULT_ERROR;
  if (ipc_read_exact(sock, &result, sizeof(result)) != 0)
    return -1;
  return result == IPC_RESULT_OK ? 0 : -1;
}

int ipc_browser_subscribe_progress(IpcConnection sock, uint32_t download_id,
                                   IpcBrowserProgress *initial) {
  if (!download_id || !initial ||
      browser_write_request(sock, MSG_BROWSER_SUBSCRIBE_PROGRESS, &download_id,
                            sizeof(download_id)) != 0 ||
      ipc_read_exact(sock, initial, sizeof(*initial)) != 0)
    return -1;
  return strcmp(initial->status, "NOT_FOUND") == 0 ? -1 : 0;
}

/* Broadcast */
bool ipc_request_youtube_context(const IpcYoutubeContextChallenge *request) {
  unsigned char frame[sizeof(MsgHeader) + sizeof(*request)];
  MsgHeader header = {.length = sizeof(*request), .type = MSG_YOUTUBE_CONTEXT_NEEDED_V1};
  memcpy(frame, &header, sizeof(header));
  memcpy(frame + sizeof(header), request, sizeof(*request));
  bool sent = false;
  call_once(&g_client_mutex_once, initialize_client_mutex);
  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count; i++) {
    if (!g_client_youtube_subscribed[i]) continue;
    if (send_event(g_client_fds[i], frame, sizeof(frame))) sent = true;
    else remove_client(i--);
  }
  dm_mutex_unlock(&g_client_mutex);
  return sent;
}

static void browser_broadcast_offer(const IpcBrowserOffer *offer) {
  if (!offer || !offer->offer_id) return;
  unsigned char frame[sizeof(MsgHeader) + sizeof(*offer)];
  MsgHeader header = {.length = sizeof(*offer), .type = MSG_BROWSER_OFFER_EVENT_V1};
  memcpy(frame, &header, sizeof(header));
  memcpy(frame + sizeof(header), offer, sizeof(*offer));
  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count; i++) {
    if (!g_client_offers_subscribed[i]) continue;
    if (!send_event(g_client_fds[i], frame, sizeof(frame))) {
      remove_client(i);
      i--;
    }
  }
  dm_mutex_unlock(&g_client_mutex);
}

void ipc_broadcast_status(uint32_t download_id, const char *status,
                          float progress) {
  call_once(&g_client_mutex_once, initialize_client_mutex);
  const char *text = status ? status : "";
  size_t status_len = strlen(text);
  size_t payload_len =
      sizeof(download_id) + sizeof(progress) + sizeof(uint32_t) + status_len;
  if (payload_len > IPC_MAX_FRAME_SIZE)
    return;

  IpcBrowserProgress browser_event = browser_progress_snapshot(
      download_id, strcmp(text, "Error") == 0 ||
                           strcmp(text, "Verification failed") == 0
                       ? text
                       : NULL);
  if (strcmp(text, "Address expired") == 0)
    progress = browser_event.progress;

  unsigned char frame[sizeof(MsgHeader) + IPC_MAX_FRAME_SIZE];
  MsgHeader hdr = {.length = (uint32_t)payload_len, .type = MSG_STATUS_EVENT};
  size_t offset = 0;
  memcpy(frame + offset, &hdr, sizeof(hdr));
  offset += sizeof(hdr);
  memcpy(frame + offset, &download_id, sizeof(download_id));
  offset += sizeof(download_id);
  memcpy(frame + offset, &progress, sizeof(progress));
  offset += sizeof(progress);
  uint32_t wire_status_len = (uint32_t)status_len;
  memcpy(frame + offset, &wire_status_len, sizeof(wire_status_len));
  offset += sizeof(wire_status_len);
  memcpy(frame + offset, text, status_len);
  offset += status_len;

  unsigned char browser_frame[sizeof(MsgHeader) + sizeof(browser_event)];
  MsgHeader browser_hdr = {.length = sizeof(browser_event),
                           .type = MSG_BROWSER_PROGRESS_EVENT};
  memcpy(browser_frame, &browser_hdr, sizeof(browser_hdr));
  memcpy(browser_frame + sizeof(browser_hdr), &browser_event,
         sizeof(browser_event));

  IpcProgressV2 rich_event;
  memset(&rich_event, 0, sizeof(rich_event));
  DownloadRuntimeSnapshot transfer_snapshot = {0};
  rich_event.eta_seconds = UINT64_MAX;
  if (queue_manager_get_runtime_snapshot(download_id, &transfer_snapshot) &&
      transfer_snapshot.status == DOWNLOAD_ACTIVE && !transfer_snapshot.finishing) {
    rich_event.speed_bps = transfer_snapshot.transfer_metrics.speed_bps;
    rich_event.eta_seconds = transfer_snapshot.transfer_metrics.eta_seconds;
  } else if (transfer_snapshot.status == DOWNLOAD_DONE) {
    rich_event.eta_seconds = 0;
  }
  rich_event.download_id = download_id;
  rich_event.bytes_received = browser_event.bytes_received;
  rich_event.total_bytes = browser_event.total_bytes;
  rich_event.progress = browser_event.total_bytes ? progress : -1.0f;
  if (!browser_event.total_bytes && transfer_snapshot.status == DOWNLOAD_ACTIVE &&
      transfer_snapshot.estimated_total_size) {
    double fraction = (double)browser_event.bytes_received /
                      (double)transfer_snapshot.estimated_total_size;
    rich_event.progress = fraction > 0.99 ? 0.99f : (float)fraction;
  }
  snprintf(rich_event.status, sizeof(rich_event.status), "%s", text);
  snprintf(rich_event.error, sizeof(rich_event.error), "%s",
           browser_event.error);
  unsigned char rich_frame[sizeof(MsgHeader) + sizeof(rich_event)];
  MsgHeader rich_hdr = {.length = sizeof(rich_event),
                        .type = MSG_STATUS_EVENT_V2};
  memcpy(rich_frame, &rich_hdr, sizeof(rich_hdr));
  memcpy(rich_frame + sizeof(rich_hdr), &rich_event, sizeof(rich_event));

  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count; i++) {
    if (!g_client_subscribed[i] &&
        (g_client_browser_download[i] == 0 ||
         g_client_browser_download[i] != download_id))
      continue;

    const void *bytes = g_client_browser_download[i] != 0 &&
                                g_client_browser_download[i] == download_id
                            ? (const void *)browser_frame
                            : (const void *)frame;
    size_t bytes_len = g_client_browser_download[i] != 0 &&
                               g_client_browser_download[i] == download_id
                           ? sizeof(browser_frame)
                           : offset;
    if (g_client_v2_subscribed[i]) {
      if (!send_event(g_client_fds[i], rich_frame, sizeof(rich_frame))) {
        LOG_DEBUG("IPC: removing slow or disconnected v2 subscriber");
        remove_client(i);
        i--;
        continue;
      }
    }
    if (!send_event(g_client_fds[i], bytes, bytes_len)) {
      LOG_DEBUG("IPC: removing slow or disconnected subscriber");
      remove_client(i);
      i--;
    }
  }
  dm_mutex_unlock(&g_client_mutex);
}

void ipc_broadcast_config_changed(void) {
  char *json = config_describe_json();
  if (!json)
    return;
  size_t length = strlen(json);
  if (length > IPC_MAX_FRAME_SIZE) {
    free(json);
    return;
  }

  unsigned char frame[sizeof(MsgHeader) + IPC_MAX_FRAME_SIZE];
  MsgHeader hdr = {.length = (uint32_t)length,
                   .type = MSG_CONFIG_CHANGED_V1};
  memcpy(frame, &hdr, sizeof(hdr));
  memcpy(frame + sizeof(hdr), json, length);
  free(json);
  size_t total = sizeof(hdr) + length;


  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count; i++) {
    if (!g_client_subscribed[i])
      continue;
    if (!send_event(g_client_fds[i], frame, total)) {
      LOG_DEBUG("IPC: removing slow or disconnected subscriber");
      remove_client(i);
      i--;
    }
  }
  dm_mutex_unlock(&g_client_mutex);
}

void ipc_broadcast_update_available(const char *json) {
  if (!json)
    return;
  size_t length = strlen(json);
  if (length > IPC_MAX_FRAME_SIZE)
    return;

  unsigned char frame[sizeof(MsgHeader) + IPC_MAX_FRAME_SIZE];
  MsgHeader hdr = {.length = (uint32_t)length,
                   .type = MSG_UPDATE_AVAILABLE_V1};
  memcpy(frame, &hdr, sizeof(hdr));
  memcpy(frame + sizeof(hdr), json, length);
  size_t total = sizeof(hdr) + length;


  dm_mutex_lock(&g_client_mutex);
  for (int i = 0; i < g_client_count; i++) {
    if (!g_client_subscribed[i])
      continue;
    if (!send_event(g_client_fds[i], frame, total)) {
      LOG_DEBUG("IPC: removing slow or disconnected subscriber");
      remove_client(i);
      i--;
    }
  }
  dm_mutex_unlock(&g_client_mutex);
}
