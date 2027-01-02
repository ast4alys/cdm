// SPDX-License-Identifier: MIT
#include "youtube_download.h"
#include "youtube_sabr.h"
#include "youtube_transfer.h"
#include "../core/queue_manager.h"
#include "../persistence/db.h"
#include "engine_runner.h"
#include "media_remux.h"
#include "../platform/thread.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "../vendor/cJSON.h"
#include "media_assets.h"
#include <curl/curl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

bool youtube_selection_identity(const YoutubeSelection *s, char hex[65]) {
  if (!s || !hex || !s->video_id[0])
    return false;
  const SabrCapturedRequest *r = &s->browser_capture;
  if (r->video_format_length > sizeof(r->video_format) ||
      r->audio_format_length > sizeof(r->audio_format))
    return false;
  char layout[1400];
  int length = snprintf(layout, sizeof(layout), "%s/%u/%u/%llu/%llu/%zu:%s/%zu:%s/%zu/%zu",
      s->video_id, s->video_itag, s->audio_itag,
      (unsigned long long)s->video_last_modified, (unsigned long long)s->audio_last_modified,
      strlen(s->video_xtags), s->video_xtags, strlen(s->audio_xtags), s->audio_xtags,
      r->video_format_length, r->audio_format_length);
  unsigned char digest[32];
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = ctx && length > 0 && (size_t)length < sizeof(layout) &&
      EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
      EVP_DigestUpdate(ctx, layout, (size_t)length) == 1 &&
      EVP_DigestUpdate(ctx, r->video_format, r->video_format_length) == 1 &&
      EVP_DigestUpdate(ctx, r->audio_format, r->audio_format_length) == 1 &&
      EVP_DigestFinal_ex(ctx, digest, NULL) == 1;
  EVP_MD_CTX_free(ctx);
  if (ok)
    for (size_t i = 0; i < sizeof(digest); ++i)
      snprintf(hex + 2*i, 3, "%02x", digest[i]);
  return ok;
}

static const cJSON *item(const cJSON *parent, const char *key) {
  return cJSON_GetObjectItemCaseSensitive(parent, key);
}

static const char *string(const cJSON *parent, const char *key) {
  const cJSON *field = item(parent, key);
  return cJSON_IsString(field) ? field->valuestring : NULL;
}

static bool decimal(const char *s, uint64_t *value) {
  if (!s || !*s) return false;
  uint64_t parsed = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9' ||
        parsed > (UINT64_MAX - (unsigned)(*s - '0')) / 10) return false;
    parsed = parsed * 10 + (unsigned)(*s - '0');
  }
  *value = parsed;
  return true;
}

static int b64_digit(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-' || c == '+') return 62;
  if (c == '_' || c == '/') return 63;
  return -1;
}

static bool decode_config(const char *encoded, unsigned char *out,
                          size_t capacity, size_t *out_length) {
  if (!encoded) return false;
  size_t length = strlen(encoded), count = 0;
  if (!length || length > 44000) return false;
  unsigned bits = 0, carry = 0;
  bool padding = false;
  for (size_t i = 0; i < length; i++) {
    if (encoded[i] == '=') { padding = true; continue; }
    int digit = b64_digit(encoded[i]);
    if (padding || digit < 0) return false;
    carry = (carry << 6) | (unsigned)digit;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (count >= capacity) return false;
      out[count++] = (unsigned char)(carry >> bits);
      carry &= (1u << bits) - 1u;
    }
  }
  if (!count || bits >= 6 || carry) return false;
  *out_length = count;
  return true;
}

static bool parse_format(const cJSON *f, const char *prefix,
                         uint32_t *itag, uint64_t *last_modified,
                         char *xtags, size_t xtags_size,
                         uint64_t *size) {
  const cJSON *id = item(f, "itag");
  const char *mime = string(f, "mimeType");
  if (!cJSON_IsNumber(id) || id->valuedouble < 1 ||
      id->valuedouble > 100000 || (double)(uint32_t)id->valuedouble !=
      id->valuedouble || !mime || strncmp(mime, prefix, strlen(prefix)))
    return false;
  uint64_t lmt = 0, bytes = 0;
  if (!decimal(string(f, "lastModified"), &lmt)) return false;
  const char *length = string(f, "contentLength");
  if (length && !decimal(length, &bytes)) return false;
  const char *tags = string(f, "xtags");
  if (tags && strlen(tags) >= xtags_size) return false;
  if (tags) strcpy(xtags, tags);
  else xtags[0] = '\0';
  *itag = (uint32_t)id->valuedouble;
  *last_modified = lmt;
  *size = bytes;
  return true;
}

bool youtube_parse_player(const char *json, const char *video_id,
                          uint32_t selected_itag, YoutubeSelection *out) {
  if (!json || !video_id || !out || !selected_itag ||
      strlen(video_id) > 32) return false;
  cJSON *root = cJSON_ParseWithLength(json, strlen(json));
  if (!root) return false;
  YoutubeSelection selected = {0};
  const cJSON *details = item(root, "videoDetails");
  const cJSON *status = item(root, "playabilityStatus");
  const cJSON *stream = item(root, "streamingData");
  const cJSON *formats = item(stream, "adaptiveFormats");
  const char *id = string(details, "videoId");
  const char *url = string(stream, "serverAbrStreamingUrl");
  const cJSON *live = item(details, "isLive");
  const cJSON *live_content = item(details, "isLiveContent");
  const cJSON *media = item(item(root, "playerConfig"), "mediaCommonConfig");
  const cJSON *ustream = item(media, "mediaUstreamerRequestConfig");
  const char *config = string(ustream, "videoPlaybackUstreamerConfig");
  bool valid = id && strcmp(id, video_id) == 0 &&
      strcmp(string(status, "status") ? string(status, "status") : "", "OK") == 0 &&
      !cJSON_IsTrue(live) && !cJSON_IsTrue(live_content) &&
      url && strlen(url) < sizeof(selected.stream_url) &&
      strncmp(url, "https://", 8) == 0 && cJSON_IsArray(formats) &&
      decode_config(config, selected.config, sizeof(selected.config),
                    &selected.config_length);
  if (valid) {
    strcpy(selected.video_id, id);
    strcpy(selected.stream_url, url);
    bool have_video = false, have_audio = false;
    uint64_t video_size = 0, audio_size = 0;
    const cJSON *format;
    cJSON_ArrayForEach(format, formats) {
      uint32_t itag = 0;
      uint64_t lmt = 0, size = 0;
      char tags[513];
      if (!have_video && parse_format(format, "video/mp4", &itag, &lmt,
                                       tags, sizeof(tags), &size) &&
          itag == selected_itag) {
        const cJSON *height = item(format, "height");
        if (cJSON_IsNumber(height) && height->valuedouble >= 1 &&
            height->valuedouble <= 4320 &&
            (double)(uint32_t)height->valuedouble == height->valuedouble) {
          selected.video_itag = itag;
          selected.height = (uint32_t)height->valuedouble;
          selected.video_last_modified = lmt;
          strcpy(selected.video_xtags, tags);
          video_size = size;
          have_video = true;
        }
      }
      if (!have_audio && parse_format(format, "audio/mp4", &itag, &lmt,
                                       tags, sizeof(tags), &size) &&
          itag == 140) {
        selected.audio_itag = itag;
        selected.audio_last_modified = lmt;
        strcpy(selected.audio_xtags, tags);
        audio_size = size;
        have_audio = true;
      }
    }
    valid = have_video && have_audio &&
        video_size <= UINT64_MAX - audio_size;
    if (valid && video_size && audio_size)
      selected.expected_size = video_size + audio_size;
  }
  cJSON_Delete(root);
  if (valid) *out = selected;
  return valid;
}

typedef struct {
  char *bytes;
  size_t length, limit;
  YoutubeResponseFile spool;
  Download *download;
  int64_t last_receive_us;
} ResponseBuffer;

static void response_release(ResponseBuffer *response) {
  if (response->spool.file) youtube_response_close(&response->spool);
  else free(response->bytes);
  response->bytes = NULL;
  response->length = 0;
}

static int response_progress(void *userdata, curl_off_t total,
    curl_off_t now, curl_off_t upload_total, curl_off_t upload_now) {
  (void)total; (void)now; (void)upload_total; (void)upload_now;
  ResponseBuffer *buffer = userdata;
  Download *d = buffer->download;
  if (d && dm_monotonic_us() - buffer->last_receive_us > 30000000)
    return 1;
  return d && (atomic_load(&d->cancel_requested) ||
               atomic_load(&d->pause_requested));
}

static size_t response_write(char *data, size_t unit, size_t count,
                             void *userdata) {
  ResponseBuffer *buffer = userdata;
  if (unit && count > SIZE_MAX / unit) return 0;
  size_t amount = unit * count;
  if (buffer->spool.file) {
    Download *job = buffer->download;
    if (!bandwidth_acquire_for_job(&job->bandwidth, &job->speed_limit, NULL, amount,
                                   &job->cancel_requested, &job->pause_requested, NULL)) return 0;
    buffer->last_receive_us = dm_monotonic_us();
    if (!youtube_response_append(&buffer->spool, data, amount)) return 0;
    buffer->length = buffer->spool.length;
    return amount;
  }
  if (amount > buffer->limit - buffer->length) return 0;
  char *next = realloc(buffer->bytes, buffer->length + amount + 1);
  if (!next) return 0;
  buffer->bytes = next;
  memcpy(next + buffer->length, data, amount);
  buffer->length += amount;
  next[buffer->length] = '\0';
  return amount;
}

static bool https_get_or_post(const char *url, const void *body,
                              size_t body_length, const char *content_type,
                              const char *user_agent, const char *referrer,
                              size_t limit, Download *download,
                              ResponseBuffer *out) {
  CURL *curl = curl_easy_init();
  if (!curl) return false;
  struct curl_slist *headers = NULL;
  if (content_type) {
    headers = curl_slist_append(headers, content_type);
    if (!headers) { curl_easy_cleanup(curl); return false; }
    if (strstr(content_type, "application/x-protobuf")) {
      struct curl_slist *next = curl_slist_append(headers,
          "Accept: application/vnd.yt-ump");
      if (!next) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return false;
      }
      headers = next;
    }
  }
  ResponseBuffer received = {.limit = limit, .download = download};
  if (download && !youtube_response_open(&received.spool, download->dest_path)) {
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return false;
  }
  curl_easy_setopt(curl, CURLOPT_URL, url);
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, download ? 0L : 30L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, download ? 0L : 30L);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, response_progress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &received);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, response_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &received);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  if (user_agent && *user_agent)
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
  if (referrer && *referrer)
    curl_easy_setopt(curl, CURLOPT_REFERER, referrer);
  if (body) {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_length);
  }
  received.last_receive_us = dm_monotonic_us();
  CURLcode code = curl_easy_perform(curl);
  long http_status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (received.spool.file && code == CURLE_OK && http_status == 200 &&
      youtube_response_map(&received.spool))
    received.bytes = (char *)received.spool.data;
  if (code != CURLE_OK || http_status != 200 || !received.bytes) {
    LOG_WARN("YouTube request failed: curl=%d HTTP=%ld bytes=%zu",
             (int)code, http_status, received.length);
    response_release(&received);
    return false;
  }
  *out = received;
  return true;
}

static bool innertube_key(const char *html, char *out, size_t capacity) {
  static const char marker[] = "\"INNERTUBE_API_KEY\":\"";
  const char *start = strstr(html, marker);
  if (!start) return false;
  start += sizeof(marker) - 1;
  size_t length = 0;
  while ((start[length] >= 'A' && start[length] <= 'Z') ||
         (start[length] >= 'a' && start[length] <= 'z') ||
         (start[length] >= '0' && start[length] <= '9') ||
         start[length] == '_' || start[length] == '-') length++;
  if (length < 10 || length >= capacity || start[length] != '"') return false;
  memcpy(out, start, length);
  out[length] = '\0';
  return true;
}

static bool googlevideo_url(const char *url) {
  if (!url || strncmp(url, "https://", 8) != 0) return false;
  const char *host = url + 8;
  const char *path = strchr(host, '/');
  if (!path || path - host < 16 || path - host > 254) return false;
  if (strncmp(path, "/videoplayback", 14) != 0 ||
      (path[14] != '\0' && path[14] != '?')) return false;
  static const char suffix[] = ".googlevideo.com";
  size_t host_length = (size_t)(path - host);
  return host_length > sizeof(suffix) - 1 &&
      memcmp(host + host_length - (sizeof(suffix) - 1), suffix,
             sizeof(suffix) - 1) == 0 &&
      !memchr(host, '@', host_length) && !memchr(host, ':', host_length);
}

static bool video_id_from_watch(const char *url, char video_id[33]) {
  if (strncmp(url, "https://www.youtube.com/watch?", 30) != 0) return false;
  const char *query = strchr(url, '?');
  if (!query) return false;
  for (const char *field = query + 1; *field; ) {
    if (field[0] == 'v' && field[1] == '=') {
      field += 2;
      size_t length = 0;
      while (field[length] && field[length] != '&') {
        char c = field[length];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
        length++;
      }
      if (length != 11) return false;
      memcpy(video_id, field, length);
      video_id[length] = '\0';
      return true;
    }
    const char *next = strchr(field, '&');
    if (!next) break;
    field = next + 1;
  }
  return false;
}

bool youtube_sequence_url(const char *base, unsigned sequence,
                          char *out, size_t capacity) {
  if (!base || !out || !capacity) return false;
  const char *query = strchr(base, '?');
  if (query) for (const char *field = query + 1; *field; ) {
    if (strncmp(field, "rn=", 3) == 0) {
      const char *tail = strchr(field, '&');
      if (!tail) tail = base + strlen(base);
      size_t prefix = (size_t)(field + 3 - base);
      if (prefix > INT_MAX) return false;
      int n = snprintf(out, capacity, "%.*s%u%s", (int)prefix, base,
                       sequence, tail);
      return n >= 0 && (size_t)n < capacity;
    }
    const char *next = strchr(field, '&');
    if (!next) break;
    field = next + 1;
  }
  int n = snprintf(out, capacity, "%s%crn=%u", base,
                   query ? '&' : '?', sequence);
  return n >= 0 && (size_t)n < capacity;
}

static bool fetch_selection(const char *video_id, uint32_t itag,
                            YoutubeSelection *out) {
  char watch[128], api[256], request[512], key[129];
  int n = snprintf(watch, sizeof(watch),
                   "https://www.youtube.com/watch?v=%s", video_id);
  if (n < 0 || (size_t)n >= sizeof(watch)) return false;
  ResponseBuffer html = {0};
  if (!https_get_or_post(watch, NULL, 0, NULL, NULL, NULL,
                         4 * 1024 * 1024, NULL, &html))
    return false;
  bool found = innertube_key(html.bytes, key, sizeof(key));
  free(html.bytes);
  if (!found) return false;
  n = snprintf(api, sizeof(api),
      "https://www.youtube.com/youtubei/v1/player?key=%s", key);
  if (n < 0 || (size_t)n >= sizeof(api)) return false;
  n = snprintf(request, sizeof(request),
      "{\"videoId\":\"%s\",\"context\":{\"client\":{"
      "\"clientName\":\"ANDROID\",\"clientVersion\":\"21.26.364\","
      "\"androidSdkVersion\":33,\"osName\":\"Android\","
      "\"osVersion\":\"13\"}}}", video_id);
  if (n < 0 || (size_t)n >= sizeof(request)) return false;
  ResponseBuffer player = {0};
  if (!https_get_or_post(api, request, (size_t)n,
                         "Content-Type: application/json", NULL, NULL,
                         4 * 1024 * 1024, NULL,
                         &player)) return false;
  bool valid = youtube_parse_player(player.bytes, video_id, itag, out) &&
               googlevideo_url(out->stream_url);
  free(player.bytes);
  return valid;
}

static void clear_playback_data(void *data, size_t length) {
  volatile unsigned char *secret = data;
  for (size_t i = 0; i < length; ++i) secret[i] = 0;
}

static bool parse_capture(const char *url, const char *base64, uint32_t itag,
                          SabrCapturedRequest *capture) {
  if (!googlevideo_url(url)) return false;
  unsigned char raw[16000];
  size_t raw_length = 0;
  bool valid = decode_config(base64, raw, sizeof(raw), &raw_length) &&
               sabr_parse_captured_request(raw, raw_length, itag, capture);
  clear_playback_data(raw, sizeof(raw));
  return valid;
}

static bool parse_browser_capture(const RequestOptions *request, uint32_t itag,
                                  SabrCapturedRequest *capture) {
  return request && request->browser_context && request->youtube_height >= 1 &&
      request->youtube_height <= 4320 && parse_capture(request->youtube_sabr_url,
          request->youtube_request_b64, itag, capture);
}

#ifdef _WIN32
bool youtube_browser_offer_valid(const char *url, uint32_t itag,
                                 const RequestOptions *request) {
  char video_id[33];
  SabrCapturedRequest capture = {0};
  bool valid = video_id_from_watch(url, video_id) &&
               parse_browser_capture(request, itag, &capture);
  SecureZeroMemory(&capture, sizeof(capture));
  return valid;
}
#endif

static bool browser_selection(const RequestOptions *request,
                              const char *video_id, uint32_t itag,
                              YoutubeSelection *out) {
  if (!parse_browser_capture(request, itag, &out->browser_capture))
    return false;
  if (!out->browser_capture.video_format_length) {
    YoutubeSelection player = {0};
    if (!fetch_selection(video_id, itag, &player) ||
        player.height != request->youtube_height) return false;
    if (player.audio_itag == out->browser_capture.audio_itag)
      out->expected_size = player.expected_size;
    out->video_last_modified = player.video_last_modified;
    memcpy(out->video_xtags, player.video_xtags,
           sizeof(out->video_xtags));
  }
  strcpy(out->video_id, video_id);
  strcpy(out->stream_url, request->youtube_sabr_url);
  out->video_itag = itag;
  out->audio_itag = out->browser_capture.audio_itag;
  out->height = request->youtube_height;
  out->config_length = out->browser_capture.config_length;
  memcpy(out->config, out->browser_capture.config, out->config_length);
  out->from_browser = true;
  return true;
}

static bool stopped(const Download *d) {
  return atomic_load(&d->cancel_requested) || atomic_load(&d->pause_requested);
}

typedef struct YoutubeContextWait {
  IpcYoutubeContextChallenge request;
  struct YoutubeContextWait *next;
  bool received;
  char url[2048], base64[22000];
} YoutubeContextWait;

/* Stack-owned by each waiting worker. The queue mutex also guards replies. */
static YoutubeContextWait *context_waiters;
static uint32_t context_challenge;

void youtube_submit_context(uint32_t download_id, uint32_t challenge,
                            const char *url, const char *request) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  for (YoutubeContextWait *wait = context_waiters; wait; wait = wait->next) {
    if (wait->request.download_id == download_id &&
        wait->request.challenge == challenge && !wait->received) {
      if (strlen(url) < sizeof(wait->url) && strlen(request) < sizeof(wait->base64)) {
        strcpy(wait->url, url);
        strcpy(wait->base64, request);
        wait->received = true;
      }
      break;
    }
  }
  dm_mutex_unlock(mutex);
}

static bool refresh_browser_selection(Download *d, YoutubeSelection *selection) {
  if (!selection->from_browser || stopped(d)) return false;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  if (++context_challenge == 0) ++context_challenge;
  YoutubeContextWait wait = {.request = {d->id, context_challenge}, .next = context_waiters};
  context_waiters = &wait;
  dm_mutex_unlock(mutex);

  bool sent = ipc_request_youtube_context(&wait.request);
  int64_t deadline = dm_monotonic_ms() + 12000;
  dm_mutex_lock(mutex);
  while (sent && !wait.received && !stopped(d) && dm_monotonic_ms() < deadline) {
    dm_mutex_unlock(mutex);
    dm_thread_sleep_ms(50);
    dm_mutex_lock(mutex);
  }
  YoutubeContextWait **link = &context_waiters;
  while (*link != &wait) link = &(*link)->next;
  *link = wait.next;
  dm_mutex_unlock(mutex);

  YoutubeSelection next = *selection;
  char current_identity[65], next_identity[65];
  bool valid = wait.received && !stopped(d) &&
      parse_capture(wait.url, wait.base64, selection->video_itag, &next.browser_capture);
  if (valid) {
    next.audio_itag = next.browser_capture.audio_itag;
    valid = youtube_selection_identity(selection, current_identity) &&
            youtube_selection_identity(&next, next_identity) &&
            strcmp(current_identity, next_identity) == 0;
  }
  if (valid) {
    strcpy(next.stream_url, wait.url);
    next.config_length = next.browser_capture.config_length;
    memcpy(next.config, next.browser_capture.config, next.config_length);
    *selection = next;
  }
  clear_playback_data(&next, sizeof(next));
  clear_playback_data(&wait, sizeof(wait));
  return valid;
}

static bool stage_path(const char *base, const char *suffix, char *out,
                       size_t capacity) {
  int n = snprintf(out, capacity, "%s%s", base, suffix);
  return n >= 0 && (size_t)n < capacity;
}

#ifndef _WIN32
static bool owned_regular(int fd) {
  struct stat st;
  return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
         st.st_uid == getuid() && st.st_nlink == 1;
}

static bool durable_parent(const char *path) {
  char parent[1024];
  size_t length = strlen(path);
  if (length >= sizeof(parent)) return false;
  memcpy(parent, path, length + 1);
  char *slash = strrchr(parent, '/');
  if (!slash) strcpy(parent, ".");
  else if (slash == parent) slash[1] = '\0';
  else *slash = '\0';
  int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  bool okay = fd >= 0 && fsync(fd) == 0;
  if (fd >= 0) close(fd);
  return okay;
}

static bool publish_unique(const char *source, const char *destination,
                           char out[1024]) {
  for (int i = 0; i < 1000000; i++) {
    if (!path_make_unique(destination, out, 1024)) return false;
    if (link(source, out) == 0) return true;
    if (errno != EEXIST) return false;
  }
  return false;
}
#endif

static void update_transfer_progress(Download *d, uint64_t bytes,
                                     uint64_t total, uint64_t estimated_total) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  atomic_store(&d->bytes_downloaded, bytes);
  d->estimated_total_size = estimated_total;
  if (d->total_size != total) {
    if (db_update_total_size(d->id, total) == 0) d->total_size = total;
  }
  if (total) {
    double fraction = (double)bytes / (double)total;
    d->progress = fraction > 0.99 ? 0.99f : (float)fraction;
  }
  dm_mutex_unlock(mutex);
}

static int transfer_selected(Download *d, YoutubeSelection *selection,
                             YoutubeTrackState *video,
                             YoutubeTrackState *audio) {
  SabrFormatId video_id = {.itag = selection->video_itag,
      .last_modified = selection->video_last_modified,
      .xtags = selection->video_xtags};
  SabrFormatId audio_id = {.itag = selection->audio_itag,
      .last_modified = selection->audio_last_modified,
      .xtags = selection->audio_xtags};
  if (selection->from_browser) {
    if (selection->browser_capture.video_format_length) {
      video_id.raw = selection->browser_capture.video_format;
      video_id.raw_length = selection->browser_capture.video_format_length;
    }
    audio_id.raw = selection->browser_capture.audio_format;
    audio_id.raw_length = selection->browser_capture.audio_format_length;
  }
  unsigned char request[40000];
  unsigned stalled = 0, refreshes = 0, sequence = 0;
  bool authorized = false;
  for (unsigned attempt = 0; attempt < 4096 && !stopped(d); attempt++) {
    if (video->has_end && audio->has_end &&
        video->has_segment && audio->has_segment &&
        video->last_segment >= video->end_segment &&
        audio->last_segment >= audio->end_segment) return 0;
    SabrBufferedRange ranges[2];
    const SabrFormatId formats[] = {video_id, audio_id};
    size_t range_count = youtube_buffered_ranges(video, audio, formats, ranges);
    uint64_t playback_ms = video->end_ms < audio->end_ms
                               ? video->end_ms : audio->end_ms;
    size_t request_length = 0;
    if (!sabr_encode_request_with_context(&video_id, &audio_id,
            selection->height, playback_ms, selection->config,
            selection->config_length, ranges, range_count,
            selection->from_browser ? selection->browser_capture.context : NULL,
            selection->from_browser ? selection->browser_capture.context_length : 0,
            request, sizeof(request), &request_length)) return -9;
    char url[2100];
    if (!youtube_sequence_url(selection->stream_url, sequence++,
                              url, sizeof(url))) return -9;
    ResponseBuffer response = {0};
    bool fetched = https_get_or_post(url, request, request_length,
        "Content-Type: application/x-protobuf",
        d->request ? d->request->user_agent : NULL,
        d->request ? d->request->referrer : NULL,
        0, d,
        &response);
    uint64_t before_video = video->bytes;
    uint64_t before_audio = audio->bytes;
    int protection = fetched ? sabr_protection_status(
        (const unsigned char *)response.bytes, response.length) : -1;
    if (protection == 1) authorized = true;
    const unsigned char *ump = (const unsigned char *)response.bytes;
    const char *parse_error = protection < 0 ? "Invalid YouTube media response"
                                            : "YouTube rejected browser playback authorization";
    bool accepted = false;
    uint32_t context_part = 0;
    if (fetched && protection >= 0 && protection <= 1 && authorized) {
      parse_error = "Unsupported YouTube playback context";
      if (!selection->from_browser || sabr_update_playback_context(
              &selection->browser_capture, ump, response.length))
        accepted = youtube_process_ump_ex(ump, response.length,
            selection->video_id, video, audio, &parse_error, &context_part);
    } else if (fetched && protection >= 0) {
      /* A reload can arrive before authorization. Never append its media. */
      SabrPart part;
      for (size_t offset = 0; !context_part &&
           sabr_read_part(ump, response.length, &offset, &part) == 1;)
        if (sabr_part_requests_context(part.type)) context_part = part.type;
      if (context_part) parse_error = YOUTUBE_CONTEXT_ERROR;
    }
    if (context_part)
      LOG_DEBUG("YouTube download %u received context control part %u", d->id, context_part);
    else if (fetched && !accepted)
      LOG_WARN("YouTube UMP response rejected for download %u (%zu bytes): %s",
               d->id, response.length, parse_error);
    response_release(&response);
    bool advanced = video->bytes != before_video || audio->bytes != before_audio;
    if (advanced) {
      stalled = refreshes = 0;
      uint64_t estimated = selection->expected_size ? 0
          : youtube_estimate_total_size(video, audio);
      update_transfer_progress(d, video->bytes + audio->bytes,
                               selection->expected_size, estimated);
    }
    if (context_part && ++refreshes <= 2 && refresh_browser_selection(d, selection)) {
      sequence = 0;
      authorized = false;
      continue;
    }
    if (stopped(d)) return -1;
    if (fetched && !accepted) {
      queue_manager_set_site_error(d->id, parse_error);
      return context_part ? ENGINE_YOUTUBE_CONTEXT_REQUIRED : -9;
    }
    if (!accepted || !advanced) {
      if (accepted)
        LOG_WARN("YouTube stream stalled for download %u at request %u",
                 d->id, sequence - 1);
      if (++stalled >= 3) {
        if (!fetched) return -1;
        queue_manager_set_site_error(d->id,
            "YouTube stopped sending media; play the video and offer it again");
        return -9;
      }
      dm_thread_sleep_ms(500u << (stalled - 1));
      continue;
    }
  }
  return stopped(d) ? -1 : -9;
}

typedef struct {
  char identity[65];
  YoutubeTrackState video, audio;
#ifdef _WIN32
  FileIdentity video_id, audio_id;
  bool staged;
#else
  char video_path[1100], audio_path[1100];
#endif
} YoutubeCheckpoint;

static void discard_youtube_checkpoint(void *opaque) {
  YoutubeCheckpoint *checkpoint = opaque;
#ifndef _WIN32
  file_close(checkpoint->video.file);
  file_close(checkpoint->audio.file);
  if (checkpoint->video_path[0])
    unlink(checkpoint->video_path);
  if (checkpoint->audio_path[0])
    unlink(checkpoint->audio_path);
#endif
  free(checkpoint);
}

static YoutubeCheckpoint *youtube_checkpoint(Download *d, const YoutubeSelection *selection) {
  char identity[65];
  if (!youtube_selection_identity(selection, identity))
    return NULL;
  YoutubeCheckpoint *checkpoint = d->media_checkpoint;
  if (checkpoint) {
    if (strcmp(checkpoint->identity, identity))
      return NULL;
    return checkpoint;
  }
  checkpoint = calloc(1, sizeof(*checkpoint));
  if (!checkpoint)
    return NULL;
  strcpy(checkpoint->identity, identity);
  checkpoint->video = (YoutubeTrackState){.file = INVALID_FILE_HANDLE, .itag = selection->video_itag};
  checkpoint->audio = (YoutubeTrackState){.file = INVALID_FILE_HANDLE, .itag = selection->audio_itag};
  d->media_checkpoint = checkpoint;
  d->free_media_checkpoint = discard_youtube_checkpoint;
  return checkpoint;
}

#ifdef _WIN32
static int download_selected_windows(Download *d, YoutubeSelection *selection,
                                     YoutubeCheckpoint *checkpoint) {
  uint64_t reservation_size;
  if (!d->reserved_file || !d->has_file_identity ||
      !media_job_path_allowed(d->dest_path, DOWNLOAD_MEDIA_VIDEO) ||
      !file_download_size_owned(d->dest_path, &d->file_identity, &reservation_size) ||
      reservation_size != 0)
    return -3;
  MediaStage *stage = media_stage_open(d->id, d->dest_path, &d->file_identity);
  if (!stage)
    return -4;
  const char *video_name = "yt-video.mp4";
  bool copy_audio = selection->audio_itag == 140;
  const char *audio_name = copy_audio ? "yt-audio.m4a" : "yt-audio.webm";
  const char *merged_name = "yt-merged.mp4";
  FileHandle vf = INVALID_FILE_HANDLE, af = INVALID_FILE_HANDLE;
  int result = -4;
  if (!checkpoint->staged)
    checkpoint->staged = media_asset_reset(stage, video_name, 0, &checkpoint->video_id) &&
                         media_asset_reset(stage, audio_name, 0, &checkpoint->audio_id);
  if (checkpoint->staged) {
    vf = media_stage_open_owned(stage, video_name, &checkpoint->video_id);
    af = media_stage_open_owned(stage, audio_name, &checkpoint->audio_id);
  }
  uint64_t vsize, asize;
  if (vf != INVALID_FILE_HANDLE && af != INVALID_FILE_HANDLE &&
      file_download_handle_size(vf, &vsize) && vsize == checkpoint->video.bytes &&
      file_download_handle_size(af, &asize) && asize == checkpoint->audio.bytes) {
    checkpoint->video.file = vf;
    checkpoint->audio.file = af;
    update_transfer_progress(d, vsize + asize, selection->expected_size, 0);
    result = transfer_selected(d, selection, &checkpoint->video, &checkpoint->audio);
    if (result == 0) {
      atomic_store(&d->finishing, true);
      if (!file_download_flush(vf) || !file_download_flush(af))
        result = -4;
    }
  }
  file_close(vf);
  file_close(af);
  if (result == 0 && stopped(d))
    result = -1;
  if (result == 0) {
    int merge = media_asset_remux(d, stage, video_name, audio_name, NULL, NULL,
                                  merged_name, MUXER_MP4, NULL);
    if (stopped(d)) {
      result = -1;
    } else if (merge == 0) {
      result = media_publish_assets(d, stage, merged_name, d->dest_path, NULL, NULL);
    } else {
      char companion[IPC_MAX_PATH_LEN];
      LOG_WARN("YouTube download %u: remux failed (%d); retaining tracks", d->id, merge);
      result = stage_path(d->dest_path, copy_audio ? ".audio.m4a" : ".audio.webm",
                          companion, sizeof(companion))
          ? media_publish_assets(d, stage, video_name, d->dest_path, audio_name, companion)
          : -4;
    }
  }
  DbMediaPublication publication;
  if (result == 0 || (atomic_load(&d->cancel_requested) &&
                      db_load_media_publication(d->id, &publication) == 0))
    media_discard_assets(stage);
  media_stage_close(stage);
  return result;
}
#endif

int youtube_run_download(Download *d) {
  if (!d || !d->site_format_id[0]) return -9;
  uint64_t requested = 0;
  char video_id[33];
  if (!decimal(d->site_format_id, &requested) || !requested ||
      requested > UINT32_MAX || !video_id_from_watch(d->url, video_id)) {
    queue_manager_set_site_error(d->id, "Invalid YouTube selection");
    return -9;
  }
  YoutubeSelection *selection = calloc(1, sizeof(*selection));
  if (!selection) return -1;
  int result = -1;
  bool selected = browser_selection(d->request, video_id,
      (uint32_t)requested, selection);
  if (!selected && d->request && !d->request->browser_context)
    selected = fetch_selection(video_id, (uint32_t)requested, selection);
  if (!selected) {
    queue_manager_set_site_error(d->id,
        "Fresh browser playback is required for this YouTube format");
    result = -9;
    goto done;
  }
  if (stopped(d)) goto done;
  YoutubeCheckpoint *checkpoint = youtube_checkpoint(d, selection);
  if (!checkpoint) {
    queue_manager_set_site_error(d->id, "Could not verify the selected YouTube tracks against the checkpoint");
    result = -9;
    goto done;
  }
#ifdef _WIN32
  result = download_selected_windows(d, selection, checkpoint);
#else
  char original[1024], merged_path[1100] = "", published[1024] = "", companion[1024] = "";
  memcpy(original, d->dest_path, sizeof(original));
  int reserved = open(original, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  struct stat claim;
  if (!d->reserved_file || !owned_regular(reserved) ||
      fstat(reserved, &claim) != 0 || claim.st_size != 0) {
    if (reserved >= 0) close(reserved);
    result = -3;
    goto done;
  }
  char *video_path = checkpoint->video_path, *audio_path = checkpoint->audio_path;
  if (!stage_path(original, ".cdm-yt-merged-XXXXXX", merged_path, sizeof(merged_path)))
    goto clean_stage;
  if (checkpoint->video.file == INVALID_FILE_HANDLE) {
    if (!stage_path(original, ".cdm-yt-video-XXXXXX", video_path, sizeof(checkpoint->video_path)) ||
        !stage_path(original, ".cdm-yt-audio-XXXXXX", audio_path, sizeof(checkpoint->audio_path)))
      goto failed_stage;
    checkpoint->video.file = mkstemp(video_path);
    checkpoint->audio.file = mkstemp(audio_path);
    if (checkpoint->video.file == INVALID_FILE_HANDLE)
      video_path[0] = 0;
    if (checkpoint->audio.file == INVALID_FILE_HANDLE)
      audio_path[0] = 0;
    if (!video_path[0] || !audio_path[0] ||
        fcntl(checkpoint->video.file, F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(checkpoint->audio.file, F_SETFD, FD_CLOEXEC) == -1)
      goto failed_stage;
  }
  uint64_t vsize, asize;
  if (!file_handle_size(checkpoint->video.file, &vsize) || vsize != checkpoint->video.bytes ||
      !file_handle_size(checkpoint->audio.file, &asize) || asize != checkpoint->audio.bytes)
    goto failed_stage;
  update_transfer_progress(d, vsize + asize, selection->expected_size, 0);
  result = transfer_selected(d, selection, &checkpoint->video, &checkpoint->audio);
  if (result == 0) atomic_store(&d->finishing, true);
  if (result == 0 && (!file_handle_flush(checkpoint->video.file) ||
                      !file_handle_flush(checkpoint->audio.file)))
    result = -1;
  if (result != 0 || stopped(d)) goto clean_stage;
  const char *primary = video_path;
  bool merged = false;
  int output_fd = mkstemp(merged_path);
  if (output_fd >= 0) {
    close(output_fd);
    DownloadManagerConfig config;
    config_get(&config);
    int rc = media_remux_native(video_path, audio_path, NULL, NULL, merged_path, MUXER_MP4,
                                d, config.transfer_timeout_sec, NULL);
    int fd = open(merged_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    merged = rc == 0 && owned_regular(fd) && fstat(fd, &st) == 0 &&
             st.st_size > 0 && fsync(fd) == 0;
    if (fd >= 0) close(fd);
  }
  if (output_fd < 0) merged_path[0] = 0;
  if (merged) primary = merged_path;
  if (stopped(d)) { result = -1; goto clean_stage; }
  if (!merged)
    LOG_WARN("YouTube download %u: remux failed; retaining tracks",
             d->id);
  if (!publish_unique(primary, original, published)) {
    result = -1;
    goto clean_stage;
  }
  if (!merged) {
    char desired[1024];
    const char *suffix = selection->audio_itag == 140
        ? ".audio.m4a" : ".audio.webm";
    if (!stage_path(published, suffix, desired, sizeof(desired)) ||
        !publish_unique(audio_path, desired, companion)) {
      unlink(published);
      result = -1;
      goto clean_stage;
    }
  }
  if (!durable_parent(published)) {
    unlink(published);
    if (companion[0]) unlink(companion);
    result = -1;
    goto clean_stage;
  }
  struct stat current, output;
  result = -1;
  bool unchanged = lstat(original, &current) == 0 &&
      current.st_dev == claim.st_dev && current.st_ino == claim.st_ino &&
      current.st_size == 0;
  if (stat(published, &output) != 0 || output.st_size <= 0) unchanged = false;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  if (unchanged && !stopped(d) &&
      db_complete_media_outputs(d->id, published, companion,
                                (uint64_t)output.st_size) == 0) {
    strcpy(d->dest_path, published);
    d->total_size = (uint64_t)output.st_size;
    d->progress = 1.0f;
    atomic_store(&d->auto_filename, false);
    atomic_store(&d->bytes_downloaded, d->total_size);
    result = 0;
  }
  dm_mutex_unlock(mutex);
  if (result == 0) unlink(original);
  else {
    unlink(published);
    if (companion[0]) unlink(companion);
  }
  goto clean_stage;
failed_stage:
  queue_manager_discard_media_checkpoint(d);
  result = -1;
clean_stage:
  if (merged_path[0])
    unlink(merged_path);
  close(reserved);
#endif
done:
  if (result == 0 || atomic_load(&d->cancel_requested))
    queue_manager_discard_media_checkpoint(d);
  clear_playback_data(selection, sizeof(*selection));
  free(selection);
  return result;
}
