// SPDX-License-Identifier: MIT
#include "hls.h"
#include "dash.h"

#include <curl/curl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RFC 8216 sections 4 and 5. Parser state belongs to the caller's invocation.
 */
#define HLS_MAX_LINE 8192
#define HLS_MAX_ATTRIBUTES 32

typedef struct {
  char *name, *value;
  bool quoted;
} Attribute;
typedef struct {
  Attribute items[HLS_MAX_ATTRIBUTES];
  size_t count;
} Attributes;

static void message(char *out, size_t size, const char *value) {
  if (!out || !size)
    return;
  size_t length = strlen(value);
  if (length >= size)
    length = size - 1;
  memcpy(out, value, length);
  out[length] = '\0';
}

void hls_playlist_free(HlsPlaylist *p) {
  if (!p)
    return;
  free(p->segments);
  free(p->maps);
  memset(p, 0, sizeof(*p));
}

static bool utf8_text(const unsigned char *s, size_t length) {
  for (size_t i = 0; i < length;) {
    unsigned char c = s[i++];
    if (c < 0x80) {
      if ((c < 0x20 && c != '\n' && c != '\r') || c == 0x7f)
        return false;
      continue;
    }
    unsigned int value, remaining, minimum;
    if (c >= 0xc2 && c <= 0xdf) {
      value = c & 31u;
      remaining = 1;
      minimum = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
      value = c & 15u;
      remaining = 2;
      minimum = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
      value = c & 7u;
      remaining = 3;
      minimum = 0x10000;
    } else
      return false;
    if (remaining > length - i)
      return false;
    while (remaining--) {
      c = s[i++];
      if ((c & 0xc0) != 0x80)
        return false;
      value = (value << 6) | (c & 63u);
    }
    if (value < minimum || value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff))
      return false;
  }
  return true;
}

static bool integer(const char *s, uint64_t *out) {
  if (!*s)
    return false;
  uint64_t value = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9')
      return false;
    unsigned int digit = (unsigned int)(*s - '0');
    if (value > (UINT64_MAX - digit) / 10)
      return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

typedef struct {
  bool has_video, has_audio, has_subtitles;
  uint64_t video_ordinal, video_bandwidth, audio_ordinal, subtitle_ordinal;
} HlsSelection;

static bool selection_number(const char *text, size_t *position, size_t end,
                             uint64_t *out) {
  size_t start = *position;
  if (start == end || (text[start] == '0' && start + 1 < end))
    return false;
  uint64_t value = 0;
  while (*position < end) {
    char c = text[*position];
    if (c < '0' || c > '9')
      return false;
    unsigned int digit = (unsigned int)(c - '0');
    if (value > (UINT64_MAX - digit) / 10)
      return false;
    value = value * 10 + digit;
    (*position)++;
  }
  *out = value;
  return true;
}

/* Parse only numeric contract IDs; no URL or other client-controlled resource
 * locator is accepted in a selection descriptor. */
static HlsResult parse_selection(const char *text, HlsSelection *selection,
                                 char *error, size_t error_size) {
  memset(selection, 0, sizeof(*selection));
  if (!text || !*text)
    return HLS_OK;
  size_t length = 0;
  while (length < HLS_SELECTION_MAX && text[length])
    length++;
  if (length == HLS_SELECTION_MAX) {
    message(error, error_size, "HLS selection descriptor is too long");
    return HLS_LIMIT;
  }
  size_t position = 0;
  unsigned int previous_kind = 0;
  while (position < length) {
    size_t end = position;
    while (end < length && text[end] != '|')
      end++;
    char kind = text[position++];
    unsigned int rank = kind == 'v' ? 1 : kind == 'a' ? 2 : kind == 's' ? 3 : 0;
    if (!rank || rank <= previous_kind) {
      message(error, error_size,
              "HLS selection must use canonical v|a|s order without repeats");
      return HLS_INVALID;
    }
    previous_kind = rank;
    size_t number_end = end;
    if (kind == 'v') {
      size_t dot = position;
      while (dot < end && text[dot] != '.')
        dot++;
      if (dot == end) {
        message(error, error_size, "Malformed HLS video selection ID");
        return HLS_INVALID;
      }
      number_end = dot;
    }
    uint64_t ordinal = 0;
    if (!selection_number(text, &position, number_end, &ordinal)) {
      message(error, error_size, "Malformed HLS selection ordinal");
      return HLS_INVALID;
    }
    if (kind == 'v') {
      position++; /* Skip the dot; bandwidth is required and must be nonzero. */
      if (!selection_number(text, &position, end, &selection->video_bandwidth) ||
          !selection->video_bandwidth) {
        message(error, error_size, "Malformed HLS video selection bandwidth");
        return HLS_INVALID;
      }
      selection->has_video = true;
      selection->video_ordinal = ordinal;
    } else if (kind == 'a') {
      selection->has_audio = true;
      selection->audio_ordinal = ordinal;
    } else {
      selection->has_subtitles = true;
      selection->subtitle_ordinal = ordinal;
    }
    if (position != end) {
      message(error, error_size, "Malformed HLS selection descriptor");
      return HLS_INVALID;
    }
    if (end < length)
      position = end + 1;
    else
      position = end;
    if (end + 1 == length && text[end] == '|') {
      message(error, error_size, "Malformed HLS selection descriptor");
      return HLS_INVALID;
    }
  }
  return HLS_OK;
}

HlsResult hls_select_variant(HlsPlaylist *playlist, const char *video_id,
                             char *error, size_t error_size) {
  message(error, error_size, "");
  if (!playlist || !playlist->is_master || !playlist->variant_count ||
      playlist->variant_count > HLS_MAX_VARIANTS) {
    message(error, error_size, "HLS selection requires a master catalog");
    return HLS_INVALID;
  }
  HlsSelection selection;
  HlsResult result =
      parse_selection(video_id, &selection, error, error_size);
  if (result != HLS_OK)
    return result;
  size_t chosen = playlist->selected_variant;
  if (!selection.has_video) {
    chosen = 0;
    for (size_t i = 1; i < playlist->variant_count; i++)
      if (playlist->variants[i].bandwidth >
          playlist->variants[chosen].bandwidth)
        chosen = i;
  } else {
    if (selection.video_ordinal >= playlist->variant_count) {
      message(error, error_size, "Unknown HLS video selection ID");
      return HLS_INVALID;
    }
    chosen = (size_t)selection.video_ordinal;
    if (playlist->variants[chosen].bandwidth != selection.video_bandwidth) {
      message(error, error_size,
              "HLS video selection bandwidth is stale or incorrect");
      return HLS_INVALID;
    }
  }
  const HlsVariant *variant = &playlist->variants[chosen];
  if ((selection.has_audio &&
       (selection.audio_ordinal >= playlist->audio_rendition_count ||
        strcmp(playlist->audio_renditions[selection.audio_ordinal].group_id,
               variant->audio_group) != 0)) ||
      (selection.has_subtitles &&
       (selection.subtitle_ordinal >= playlist->subtitle_rendition_count ||
        strcmp(playlist->subtitle_renditions[selection.subtitle_ordinal].group_id,
               variant->subtitle_group) != 0))) {
    message(error, error_size, "Selected HLS rendition is unavailable for this variant");
    return HLS_INVALID;
  }
  playlist->selected_audio = selection.has_audio ? (size_t)selection.audio_ordinal : SIZE_MAX;
  playlist->selected_subtitle = selection.has_subtitles ? (size_t)selection.subtitle_ordinal : SIZE_MAX;
  playlist->selected_variant = chosen;
  playlist->selected_bandwidth = playlist->variants[chosen].bandwidth;
  strcpy(playlist->selected_url, playlist->variants[chosen].url);
  return HLS_OK;
}

const char *hls_selection_extension(const char *text) {
  HlsSelection selection;
  if (parse_selection(text, &selection, NULL, 0) == HLS_OK) {
    if (selection.has_subtitles)
      return ".mkv";
    if (selection.has_audio)
      return ".mp4";
  }
  return NULL;
}

typedef struct {
  char *output;
  size_t capacity, length;
  bool overflow, invalid;
} HlsJson;

static void json_raw(HlsJson *json, const char *text, size_t count) {
  if (count > SIZE_MAX - json->length) {
    json->overflow = true;
    return;
  }
  size_t start = json->length;
  json->length += count;
  if (json->output && json->capacity && start < json->capacity - 1) {
    size_t available = json->capacity - 1 - start;
    if (count > available)
      count = available;
    memcpy(json->output + start, text, count);
  }
}

static void json_literal(HlsJson *json, const char *text) {
  json_raw(json, text, strlen(text));
}

static void json_number(HlsJson *json, uint64_t value) {
  char digits[32];
  int count = snprintf(digits, sizeof(digits), "%llu",
                       (unsigned long long)value);
  if (count < 0 || (size_t)count >= sizeof(digits))
    json->overflow = true;
  else
    json_raw(json, digits, (size_t)count);
}

static void json_string(HlsJson *json, const char *text, size_t capacity) {
  size_t length = 0;
  while (length < capacity && text[length])
    length++;
  if (length == capacity) {
    json->invalid = true;
    return;
  }
  json_literal(json, "\"");
  for (size_t i = 0; i < length; i++) {
    unsigned char c = (unsigned char)text[i];
    if (c == '\"' || c == '\\') {
      char escaped[] = {'\\', (char)c};
      json_raw(json, escaped, sizeof(escaped));
    } else if (c < 0x20) {
      char escaped[7];
      int count = snprintf(escaped, sizeof(escaped), "\\u%04x", c);
      if (count != 6)
        json->invalid = true;
      else
        json_raw(json, escaped, 6);
    } else
      json_raw(json, text + i, 1);
  }
  json_literal(json, "\"");
}

static void json_key(HlsJson *json, const char *key) {
  json_literal(json, key);
}

HlsResult hls_catalog_json(const HlsPlaylist *playlist, char *output,
                           size_t capacity, size_t *required) {
  if (required)
    *required = 0;
  if (output && capacity)
    output[0] = '\0';
  if (!playlist || !playlist->is_master || !playlist->variant_count ||
      playlist->variant_count > HLS_MAX_VARIANTS ||
      playlist->audio_rendition_count > HLS_MAX_AUDIO_RENDITIONS ||
      playlist->subtitle_rendition_count > HLS_MAX_SUBTITLE_RENDITIONS ||
      (!output && capacity)) {
    if (required)
      *required = 0;
    return HLS_INVALID;
  }
  HlsJson json = {.output = output, .capacity = capacity};
  json_literal(&json, "{\"video\":[");
  for (size_t i = 0; i < playlist->variant_count; i++) {
    const HlsVariant *variant = &playlist->variants[i];
    if (i)
      json_literal(&json, ",");
    json_literal(&json, "{\"id\":\"v");
    json_number(&json, i);
    json_literal(&json, ".");
    json_number(&json, variant->bandwidth);
    json_key(&json, "\",\"url\":");
    json_string(&json, variant->url, sizeof(variant->url));
    json_key(&json, ",\"bandwidth\":");
    json_number(&json, variant->bandwidth);
    json_key(&json, ",\"width\":");
    json_number(&json, variant->width);
    json_key(&json, ",\"height\":");
    json_number(&json, variant->height);
    json_key(&json, ",\"codecs\":");
    json_string(&json, variant->codecs, sizeof(variant->codecs));
    json_key(&json, ",\"audio_group\":");
    json_string(&json, variant->audio_group, sizeof(variant->audio_group));
    json_key(&json, ",\"subtitle_group\":");
    json_string(&json, variant->subtitle_group,
                sizeof(variant->subtitle_group));
    json_key(&json, ",\"selected\":");
    json_literal(&json, i == playlist->selected_variant ? "true" : "false");
    json_literal(&json, "}");
  }
  const HlsRendition *renditions[] = {playlist->audio_renditions,
                                      playlist->subtitle_renditions};
  size_t counts[] = {playlist->audio_rendition_count,
                     playlist->subtitle_rendition_count};
  for (size_t kind = 0; kind < 2; kind++) {
    json_literal(&json, kind ? "],\"subtitles\":[" : "],\"audio\":[");
    for (size_t i = 0; i < counts[kind]; i++) {
      const HlsRendition *rendition = &renditions[kind][i];
      if (i)
        json_literal(&json, ",");
      json_literal(&json, "{\"id\":\"");
      json_literal(&json, kind ? "s" : "a");
      json_number(&json, i);
      json_key(&json, "\",\"uri\":");
      json_string(&json, rendition->uri, sizeof(rendition->uri));
      json_key(&json, ",\"group_id\":");
      json_string(&json, rendition->group_id, sizeof(rendition->group_id));
      json_key(&json, ",\"name\":");
      json_string(&json, rendition->name, sizeof(rendition->name));
      json_key(&json, ",\"language\":");
      json_string(&json, rendition->language, sizeof(rendition->language));
      json_key(&json, ",\"default\":");
      json_literal(&json, rendition->is_default ? "true" : "false");
      json_key(&json, ",\"autoselect\":");
      json_literal(&json, rendition->autoselect ? "true" : "false");
      json_key(&json, ",\"forced\":");
      json_literal(&json, rendition->forced ? "true" : "false");
      json_key(&json, ",\"kind\":");
      json_literal(&json, kind ? "\"subtitles\"" : "\"audio\"");
      json_literal(&json, "}");
    }
  }
  json_literal(&json, "]}");
  if (required)
    *required = json.length;
  if (output && capacity) {
    size_t end = json.length < capacity - 1 ? json.length : capacity - 1;
    output[end] = '\0';
  }
  if (json.invalid)
    return HLS_INVALID;
  if (json.overflow)
    return HLS_LIMIT;
  if (capacity && json.length >= capacity)
    return HLS_LIMIT;
  return HLS_OK;
}

static bool duration(char *s, double *out) {
  char *comma = strchr(s, ',');
  if (!comma)
    return false;
  *comma = '\0';
  if (*s < '0' || *s > '9')
    return false;
  double value = 0, scale = 0.1;
  bool fraction = false, fraction_digit = false;
  for (; *s; s++) {
    if (*s == '.' && !fraction) {
      fraction = true;
      continue;
    }
    if (*s < '0' || *s > '9')
      return false;
    if (fraction) {
      value += (*s - '0') * scale;
      scale *= 0.1;
      fraction_digit = true;
    } else
      value = value * 10 + (*s - '0');
  }
  if (!isfinite(value) || value <= 0 || (fraction && !fraction_digit))
    return false;
  *out = value;
  return true;
}

/* Attribute parsing preserves commas inside quoted strings and rejects
 * duplicate names, empty values, malformed quotes and trailing commas. */
static bool attributes(char *s, Attributes *out) {
  memset(out, 0, sizeof(*out));
  while (*s) {
    if (out->count == HLS_MAX_ATTRIBUTES)
      return false;
    Attribute *a = &out->items[out->count];
    a->name = s;
    while ((*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '-')
      s++;
    if (s == a->name || *s != '=')
      return false;
    *s++ = '\0';
    for (size_t i = 0; i < out->count; i++)
      if (strcmp(a->name, out->items[i].name) == 0)
        return false;
    a->quoted = *s == '"';
    if (a->quoted) {
      a->value = ++s;
      while (*s && *s != '"')
        s++;
      if (*s != '"')
        return false;
      *s++ = '\0';
      if (*s && *s != ',')
        return false;
    } else {
      a->value = s;
      while (*s && *s != ',') {
        if (*s == '"' || *s == ' ' || *s == '\t')
          return false;
        s++;
      }
    }
    if (a->value == s || !*a->value)
      return false;
    if (*s == ',') {
      *s++ = '\0';
      if (!*s)
        return false;
    }
    out->count++;
  }
  return out->count > 0;
}

static const Attribute *attribute(const Attributes *a, const char *name) {
  for (size_t i = 0; i < a->count; i++)
    if (strcmp(a->items[i].name, name) == 0)
      return &a->items[i];
  return NULL;
}

/* curl's URL API resolves relative references against an existing URL, with
 * no transfer: https://curl.se/libcurl/c/curl_url_set.html */
static bool resolve(const char *base, const char *reference, char *out) {
  CURLU *url = curl_url();
  if (!url)
    return false;
  bool ok = curl_url_set(url, CURLUPART_URL, base, 0) == CURLUE_OK &&
            curl_url_set(url, CURLUPART_URL, reference, 0) == CURLUE_OK;
  char *scheme = NULL, *resolved = NULL;
  if (ok)
    ok = curl_url_get(url, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
         (strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0);
  if (ok)
    ok = curl_url_set(url, CURLUPART_FRAGMENT, NULL, 0) == CURLUE_OK &&
         curl_url_get(url, CURLUPART_URL, &resolved, 0) == CURLUE_OK &&
         strlen(resolved) < HLS_URL_MAX;
  if (ok)
    strcpy(out, resolved);
  curl_free(scheme);
  curl_free(resolved);
  curl_url_cleanup(url);
  return ok;
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

static bool parse_iv(const char *s, unsigned char *iv) {
  if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X'))
    return false;
  s += 2;
  size_t digits = strlen(s);
  if (!digits || digits > 32)
    return false;
  memset(iv, 0, 16);
  for (size_t i = 0; i < digits; i++) {
    int digit = hex_digit(s[i]);
    if (digit < 0)
      return false;
    size_t nibble = 32 - digits + i;
    iv[nibble / 2] |=
        (unsigned char)((unsigned int)digit << (nibble % 2 ? 0 : 4));
  }
  return true;
}

static HlsResult parse_key(char *value, const char *base, HlsKey *key,
                           bool *explicit_iv) {
  Attributes attrs;
  if (!attributes(value, &attrs))
    return HLS_INVALID;
  const Attribute *method = attribute(&attrs, "METHOD");
  if (!method || method->quoted)
    return HLS_INVALID;
  if (strcmp(method->value, "NONE") == 0) {
    if (attrs.count != 1)
      return HLS_INVALID;
    memset(key, 0, sizeof(*key));
    *explicit_iv = false;
    return HLS_OK;
  }
  if (strcmp(method->value, "AES-128") != 0)
    return HLS_UNSUPPORTED;
  const Attribute *uri = attribute(&attrs, "URI"),
                  *iv = attribute(&attrs, "IV");
  const Attribute *format = attribute(&attrs, "KEYFORMAT");
  const Attribute *versions = attribute(&attrs, "KEYFORMATVERSIONS");
  if (format && (!format->quoted || strcmp(format->value, "identity") != 0))
    return HLS_UNSUPPORTED;
  if (versions && (!versions->quoted || strcmp(versions->value, "1") != 0))
    return HLS_UNSUPPORTED;
  if (!uri || !uri->quoted || !resolve(base, uri->value, key->url))
    return HLS_INVALID;
  *explicit_iv = iv != NULL;
  if (iv && (iv->quoted || !parse_iv(iv->value, key->iv)))
    return HLS_INVALID;
  if (!iv)
    memset(key->iv, 0, sizeof(key->iv));
  key->encrypted = true;
  return HLS_OK;
}

static bool rendition_flag(const Attribute *value, bool *flag) {
  *flag = value && strcmp(value->value, "YES") == 0;
  return !value || (!value->quoted && (*flag || strcmp(value->value, "NO") == 0));
}

static bool metadata_copy(const char *source, char *destination,
                          size_t capacity) {
  size_t length = strlen(source);
  if (length >= capacity)
    return false;
  memcpy(destination, source, length + 1);
  return true;
}

static bool resolution(const Attribute *attribute, uint32_t *width,
                       uint32_t *height) {
  if (attribute->quoted)
    return false;
  const char *separator = strchr(attribute->value, 'x');
  if (!separator || separator == attribute->value || !separator[1] ||
      strchr(separator + 1, 'x'))
    return false;
  char first[32];
  size_t length = (size_t)(separator - attribute->value);
  if (length >= sizeof(first))
    return false;
  memcpy(first, attribute->value, length);
  first[length] = '\0';
  uint64_t w = 0, h = 0;
  if (!integer(first, &w) || !integer(separator + 1, &h) || !w || !h ||
      w > UINT32_MAX || h > UINT32_MAX)
    return false;
  *width = (uint32_t)w;
  *height = (uint32_t)h;
  return true;
}

static bool parse_byte_range(const char *value, HlsByteRange *range, bool *implicit) {
  char length[21];
  const char *at = strchr(value, '@');
  size_t digits = at ? (size_t)(at - value) : strlen(value);
  if (!digits || digits >= sizeof(length))
    return false;
  memcpy(length, value, digits);
  length[digits] = 0;
  *implicit = at == NULL;
  *range = (HlsByteRange){0};
  return integer(length, &range->length) && range->length > 0 &&
         (!at || integer(at + 1, &range->start)) &&
         range->start <= INT64_MAX &&
         range->length <= (uint64_t)INT64_MAX - range->start;
}

static bool resolve_byte_range(HlsByteRange *range, bool implicit, const char *url,
                               const HlsPlaylist *playlist) {
  if (!implicit)
    return true;
  if (!playlist->segment_count)
    return false;
  const HlsSegment *previous = &playlist->segments[playlist->segment_count - 1];
  if (!previous->range.length || strcmp(previous->url, url) != 0)
    return false;
  range->start = previous->range.start + previous->range.length;
  return range->length <= (uint64_t)INT64_MAX - range->start;
}

HlsResult hls_parse(const char *text, size_t length, const char *base_url,
                    HlsPlaylist *out, char *error, size_t error_size) {
  if (out)
    memset(out, 0, sizeof(*out));
  message(error, error_size, "");
  if (!text || !base_url || !out || !length) {
    message(error, error_size, "Invalid parser argument");
    return HLS_INVALID;
  }
  if (length > HLS_MAX_PLAYLIST_BYTES) {
    message(error, error_size, "Playlist byte limit exceeded");
    return HLS_LIMIT;
  }
  char base[HLS_URL_MAX];
  if (!utf8_text((const unsigned char *)text, length) ||
      !resolve(base_url, base_url, base)) {
    message(error, error_size, "Invalid UTF-8 or base URL");
    return HLS_INVALID;
  }
  char *copy = malloc(length + 1);
  if (!copy) {
    message(error, error_size, "Out of memory");
    return HLS_NO_MEMORY;
  }
  memcpy(copy, text, length);
  copy[length] = '\0';
  HlsPlaylist p = {.version = 1, .selected_audio = SIZE_MAX, .selected_subtitle = SIZE_MAX};
  HlsKey key = {0};
  bool explicit_iv = false, header = false, media_tags = false;
  bool version_seen = false, target_seen = false, sequence_seen = false;
  bool pending_segment = false, pending_variant = false;
  uint64_t discontinuity = 0;
  HlsVariant variant = {0};
  HlsByteRange segment_range = {0};
  bool implicit_range = false;
  double segment_duration = 0;
  size_t map_index = HLS_NO_MAP, segment_capacity = 0;
  HlsResult result = HLS_OK;
  const char *reason = "Malformed HLS playlist";
  char *cursor = copy;
  while (*cursor) {
    char *line = cursor, *newline = strchr(cursor, '\n');
    if (newline) {
      *newline = '\0';
      cursor = newline + 1;
    } else
      cursor += strlen(cursor);
    size_t line_length = strlen(line);
    if (line_length && line[line_length - 1] == '\r')
      line[--line_length] = '\0';
    if (line_length > HLS_MAX_LINE) {
      result = HLS_LIMIT;
      reason = "Playlist line limit exceeded";
      break;
    }
    if (strchr(line, '\r')) {
      result = HLS_INVALID;
      break;
    }
    if (!header) {
      if (strcmp(line, "#EXTM3U") != 0) {
        result = HLS_INVALID;
        break;
      }
      header = true;
      continue;
    }
    if (!*line)
      continue;
    if (*line != '#') {
      if (pending_variant) {
        char resolved[HLS_URL_MAX];
        if (!resolve(base, line, resolved)) {
          result = HLS_INVALID;
          break;
        }
        size_t ordinal = p.variant_count;
        p.variants[ordinal] = variant;
        strcpy(p.variants[ordinal].url, resolved);
        if (!ordinal || variant.bandwidth > p.selected_bandwidth) {
          strcpy(p.selected_url, resolved);
          p.selected_bandwidth = variant.bandwidth;
          p.selected_variant = ordinal;
        }
        p.variant_count++;
        pending_variant = false;
      } else if (pending_segment) {
        if (p.segment_count == HLS_MAX_SEGMENTS) {
          result = HLS_LIMIT;
          reason = "Segment count limit exceeded";
          break;
        }
        if (p.segment_count > UINT64_MAX - p.media_sequence) {
          result = HLS_INVALID;
          break;
        }
        if (p.segment_count == segment_capacity) {
          size_t capacity = segment_capacity ? segment_capacity * 2 : 16;
          HlsSegment *segments =
              realloc(p.segments, capacity * sizeof(*segments));
          if (!segments) {
            result = HLS_NO_MEMORY;
            break;
          }
          p.segments = segments;
          segment_capacity = capacity;
        }
        HlsSegment *segment = &p.segments[p.segment_count];
        memset(segment, 0, sizeof(*segment));
        if (!resolve(base, line, segment->url) ||
            !resolve_byte_range(&segment_range, implicit_range, segment->url, &p)) {
          result = HLS_INVALID;
          break;
        }
        segment->range = segment_range;
        segment_range = (HlsByteRange){0};
        implicit_range = false;
        segment->duration = segment_duration;
        segment->discontinuity_sequence = discontinuity;
        segment->sequence = p.media_sequence + p.segment_count;
        segment->map_index = map_index;
        segment->key = key;
        if (key.encrypted && !explicit_iv) {
          uint64_t sequence = segment->sequence;
          for (size_t i = 0; i < 8; i++) {
            segment->key.iv[15 - i] = (unsigned char)(sequence & 255u);
            sequence >>= 8;
          }
        }
        p.segment_count++;
        pending_segment = false;
      } else {
        result = HLS_INVALID;
        break;
      }
      continue;
    }
    char *value = strchr(line, ':');
    if (value)
      *value++ = '\0';
    if (strcmp(line, "#EXTM3U") == 0) {
      result = HLS_INVALID;
      break;
    }
    if (strcmp(line, "#EXT-X-VERSION") == 0) {
      if (version_seen || !value || !integer(value, &p.version) || !p.version) {
        result = HLS_INVALID;
        break;
      }
      version_seen = true;
    } else if (strcmp(line, "#EXT-X-STREAM-INF") == 0) {
      Attributes attrs;
      if (media_tags || pending_variant || !value ||
          !attributes(value, &attrs)) {
        result = HLS_INVALID;
        break;
      }
      if (p.variant_count == HLS_MAX_VARIANTS) {
        result = HLS_LIMIT;
        reason = "HLS variant catalog limit exceeded";
        break;
      }
      memset(&variant, 0, sizeof(variant));
      const Attribute *bw = attribute(&attrs, "BANDWIDTH");
      if (!bw || bw->quoted ||
          !integer(bw->value, &variant.bandwidth) || !variant.bandwidth) {
        result = HLS_INVALID;
        break;
      }
      const Attribute *size = attribute(&attrs, "RESOLUTION");
      const Attribute *codecs = attribute(&attrs, "CODECS");
      const Attribute *audio = attribute(&attrs, "AUDIO");
      const Attribute *subtitles = attribute(&attrs, "SUBTITLES");
      if ((size && !resolution(size, &variant.width, &variant.height)) ||
          (codecs &&
           (!codecs->quoted ||
            !metadata_copy(codecs->value, variant.codecs,
                           sizeof(variant.codecs)))) ||
          (audio &&
           (!audio->quoted ||
            !metadata_copy(audio->value, variant.audio_group,
                           sizeof(variant.audio_group)))) ||
          (subtitles &&
           (!subtitles->quoted ||
            !metadata_copy(subtitles->value, variant.subtitle_group,
                           sizeof(variant.subtitle_group))))) {
        result = HLS_INVALID;
        break;
      }
      pending_variant = true;
      p.is_master = true;
    } else if (strcmp(line, "#EXT-X-MEDIA") == 0) {
      Attributes attrs;
      if (media_tags || pending_variant || !value ||
          !attributes(value, &attrs)) {
        result = HLS_INVALID;
        break;
      }
      const Attribute *type = attribute(&attrs, "TYPE");
      if (!type || type->quoted) {
        result = HLS_INVALID;
        break;
      }
      bool audio = strcmp(type->value, "AUDIO") == 0;
      bool subtitles = strcmp(type->value, "SUBTITLES") == 0;
      if (!audio && !subtitles)
        continue; /* Other master rendition kinds remain advisory metadata. */
      p.is_master = true;
      size_t count = audio ? p.audio_rendition_count
                           : p.subtitle_rendition_count;
      size_t limit = audio ? HLS_MAX_AUDIO_RENDITIONS
                           : HLS_MAX_SUBTITLE_RENDITIONS;
      if (count == limit) {
        result = HLS_LIMIT;
        reason = audio ? "HLS audio catalog limit exceeded"
                       : "HLS subtitle catalog limit exceeded";
        break;
      }
      HlsRendition rendition = {
          .kind = audio ? HLS_RENDITION_AUDIO : HLS_RENDITION_SUBTITLES};
      const Attribute *group = attribute(&attrs, "GROUP-ID");
      const Attribute *name = attribute(&attrs, "NAME");
      const Attribute *language = attribute(&attrs, "LANGUAGE");
      const Attribute *uri = attribute(&attrs, "URI");
      const Attribute *is_default = attribute(&attrs, "DEFAULT");
      const Attribute *autoselect = attribute(&attrs, "AUTOSELECT");
      const Attribute *forced = attribute(&attrs, "FORCED");
      if (!group || !group->quoted || !name || !name->quoted ||
          !metadata_copy(group->value, rendition.group_id,
                         sizeof(rendition.group_id)) ||
          !metadata_copy(name->value, rendition.name,
                         sizeof(rendition.name)) ||
          (language &&
           (!language->quoted ||
            !metadata_copy(language->value, rendition.language,
                           sizeof(rendition.language)))) ||
          (uri && !uri->quoted) || (subtitles && !uri) ||
          !rendition_flag(is_default, &rendition.is_default) ||
          !rendition_flag(autoselect, &rendition.autoselect) ||
          !rendition_flag(forced, &rendition.forced) || (forced && !subtitles)) {
        result = HLS_INVALID;
        break;
      }
      if (uri && !resolve(base, uri->value, rendition.uri)) {
        result = HLS_INVALID;
        break;
      }
      if (audio)
        p.audio_renditions[p.audio_rendition_count++] = rendition;
      else
        p.subtitle_renditions[p.subtitle_rendition_count++] = rendition;
    } else if (strcmp(line, "#EXTINF") == 0) {
      if (p.is_master || pending_segment || !value ||
          !duration(value, &segment_duration)) {
        result = HLS_INVALID;
        break;
      }
      pending_segment = true;
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-TARGETDURATION") == 0) {
      if (p.is_master || target_seen || !value ||
          !integer(value, &p.target_duration) || !p.target_duration) {
        result = HLS_INVALID;
        break;
      }
      target_seen = true;
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-MEDIA-SEQUENCE") == 0) {
      if (p.is_master || sequence_seen || p.segment_count || !value ||
          !integer(value, &p.media_sequence)) {
        result = HLS_INVALID;
        break;
      }
      sequence_seen = true;
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-KEY") == 0 ||
               strcmp(line, "#EXT-X-SESSION-KEY") == 0) {
      p.has_key_declaration = true;
      bool session = strcmp(line, "#EXT-X-SESSION-KEY") == 0;
      if ((!session && p.is_master) || !value) {
        result = HLS_INVALID;
        break;
      }
      HlsKey session_key = {0};
      bool session_iv = false;
      result = parse_key(value, base, session ? &session_key : &key,
                         session ? &session_iv : &explicit_iv);
      if (result != HLS_OK) {
        if (result == HLS_UNSUPPORTED)
          reason = "Unsupported HLS encryption or DRM";
        break;
      }
      if (session && !session_key.encrypted) {
        result = HLS_INVALID;
        break;
      }
      if (!session)
        media_tags = true;
    } else if (strcmp(line, "#EXT-X-MAP") == 0) {
      Attributes attrs;
      if (p.is_master || !value || !attributes(value, &attrs)) {
        result = HLS_INVALID;
        break;
      }
      const Attribute *uri = attribute(&attrs, "URI");
      const Attribute *byte_range = attribute(&attrs, "BYTERANGE");
      HlsMap map = {.key = key};
      bool implicit_map = false;
      if (!uri || !uri->quoted || !resolve(base, uri->value, map.url) ||
          (key.encrypted && !explicit_iv) ||
          (byte_range && (!byte_range->quoted ||
            !parse_byte_range(byte_range->value, &map.range, &implicit_map) ||
            !resolve_byte_range(&map.range, implicit_map, map.url, &p)))) {
        result = HLS_INVALID;
        break;
      }
      if (p.map_count == HLS_MAX_MAPS) {
        result = HLS_LIMIT;
        reason = "Initialization map limit exceeded";
        break;
      }
      HlsMap *maps = realloc(p.maps, (p.map_count + 1) * sizeof(*maps));
      if (!maps) {
        result = HLS_NO_MEMORY;
        break;
      }
      p.maps = maps;
      map_index = p.map_count;
      p.maps[p.map_count++] = map;
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-ENDLIST") == 0) {
      if (p.is_master || value) {
        result = HLS_INVALID;
        break;
      }
      p.end_list = true;
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-BYTERANGE") == 0) {
      if (p.is_master || !value || segment_range.length ||
          !parse_byte_range(value, &segment_range, &implicit_range)) {
        result = HLS_INVALID;
        break;
      }
      media_tags = true;
    } else if (strcmp(line, "#EXT-X-DISCONTINUITY-SEQUENCE") == 0) {
      if (p.is_master || p.has_discontinuity_sequence || p.segment_count ||
          !value || !integer(value, &discontinuity)) {
        result = HLS_INVALID;
        break;
      }
      p.has_discontinuity_sequence = media_tags = true;
    } else if (strcmp(line, "#EXT-X-DISCONTINUITY") == 0) {
      if (p.is_master || value || discontinuity == UINT64_MAX) {
        result = HLS_INVALID;
        break;
      }
      discontinuity++;
      p.has_discontinuity_sequence = media_tags = true;
    } else if (strcmp(line, "#EXT-X-I-FRAMES-ONLY") == 0 ||
               strcmp(line, "#EXT-X-GAP") == 0 ||
               strcmp(line, "#EXT-X-SKIP") == 0) {
      result = HLS_UNSUPPORTED;
      reason = "Unsupported segment layout";
      break;
    }
    /* Ignore comments and unknown advisory tags, as specified by RFC 8216. */
  }
  if (result == HLS_OK) {
    if (!header || pending_segment || pending_variant || segment_range.length ||
        (p.is_master ? !p.selected_url[0] : (!target_seen || !p.segment_count)))
      result = HLS_INVALID;
    for (size_t i = 0; result == HLS_OK && i < p.segment_count; i++)
      if ((long double)p.segments[i].duration >=
          (long double)p.target_duration + 0.5L)
        result = HLS_INVALID;
  }
  free(copy);
  if (result != HLS_OK) {
    hls_playlist_free(&p);
    if (result == HLS_NO_MEMORY)
      reason = "Out of memory";
    message(error, error_size, reason);
  } else
    *out = p;
  return result;
}

/* VOD transfer implementation. Each segment job owns one file and invokes
 * the existing byte worker pool with a single whole-file slot. */
#include "../core/queue_manager.h"
#include "../persistence/db.h"
#include "../platform/bandwidth.h"
#include "../platform/curl_client.h"
#include "../platform/curl_stream.h"
#include "../platform/file_io.h"
#include "media_remux.h"
#include "../platform/thread.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "worker_pool.h"
#include "engine_runner.h"
#include "finalize.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <stdio.h>

#include "../vendor/cJSON.h"
#ifdef _WIN32
#include "media_assets.h"
#define strcasecmp _stricmp
#else
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define HLS_PATH_MAX 1200
#define HLS_STATE_MAX (4 * 1024 * 1024)

typedef struct {
  unsigned char *data;
  size_t size, limit;
  Download *download;
} HlsBody;
typedef struct {
  uint64_t sequence, epoch;
  bool valid, init;
  char layout[65];
  char sha256[65], key_sha256[65], etag[256], modified[128];
} HlsSaved;
typedef struct {
  uint64_t prior_bytes;
  long double total_duration;
  long double sampled_duration;
  long double sampled_bytes;
  long double map_bytes;
} HlsEstimate;

typedef struct {
  Download *download;
  const HlsPlaylist *playlist;
  const RequestContext *context;
  const DownloadManagerConfig *config;
  const char *directory, *state_path, *fingerprint;
#ifdef _WIN32
  MediaStage *stage;
  FileIdentity state_identity;
  bool has_state_identity;
#endif
  HlsSaved *saved;
  HlsEstimate *estimate;
  size_t count, parallel;
  bool live;
  const char *live_identity;
  char resume_layout[65];

  dm_mutex_t mutex;
  size_t next, pending;
  bool failed;
} HlsSegmentQueue;

typedef struct {
  Download *download;
  HlsSegmentQueue *queue;
  const char *url;
  const HlsKey *key;
  HlsByteRange range;
  const RequestContext *context;
  DownloadManagerConfig config;
  char path[HLS_PATH_MAX];
#ifdef _WIN32
  FileIdentity identity;
#endif
  HlsSaved saved;
  HlsEstimate *estimate;
  double duration;
  uint64_t observed_bytes;
} HlsJob;

static bool stopped(const Download *d) {
  return atomic_load(&d->cancel_requested) || atomic_load(&d->pause_requested);
}

static size_t body_write(char *data, size_t size, size_t count, void *arg) {
  HlsBody *body = arg;
  if (size && count > SIZE_MAX / size)
    return 0;
  size_t bytes = size * count;
  if (stopped(body->download) || bytes > body->limit - body->size)
    return 0;
  memcpy(body->data + body->size, data, bytes);
  body->size += bytes;
  return bytes;
}

static int body_progress(void *arg, curl_off_t total, curl_off_t now,
                         curl_off_t upload_total, curl_off_t uploaded) {
  (void)total;
  (void)now;
  (void)upload_total;
  (void)uploaded;
  return stopped(arg) ? 1 : 0;
}

static bool same_origin(const char *a, const char *b) {
  CURLU *left = curl_url(), *right = curl_url();
  bool equal = left && right &&
               curl_url_set(left, CURLUPART_URL, a, 0) == CURLUE_OK &&
               curl_url_set(right, CURLUPART_URL, b, 0) == CURLUE_OK;
  CURLUPart parts[] = {CURLUPART_SCHEME, CURLUPART_HOST, CURLUPART_PORT};
  for (size_t i = 0; equal && i < 3; i++) {
    char *x = NULL, *y = NULL;
    unsigned int flags = parts[i] == CURLUPART_PORT ? CURLU_DEFAULT_PORT : 0;
    equal = curl_url_get(left, parts[i], &x, flags) == CURLUE_OK &&
            curl_url_get(right, parts[i], &y, flags) == CURLUE_OK &&
            strcasecmp(x, y) == 0;
    curl_free(x);
    curl_free(y);
  }
  curl_url_cleanup(left);
  curl_url_cleanup(right);
  return equal;
}

static bool context_allows(const Download *d, const RequestContext *ctx,
                           const char *url) {
  return !ctx->sensitive || same_origin(queue_manager_media_url(d), url);
}

/* Nested playlists, keys, and segments may start on another origin. */
static RequestContext asset_context(const Download *d, const RequestContext *ctx,
                                    const char *url) {
  RequestContext scoped = *ctx;
  if ((ctx->auth_user || ctx->auth_password || ctx->negotiated_auth) &&
      !same_origin(queue_manager_media_url(d), url)) {
    scoped.auth_user = scoped.auth_password = NULL;
    scoped.negotiated_auth = false;
  }
  return scoped;
}

/* GET bodies are bounded even when Content-Length is absent or gzip expands. */
static bool fetch_body(Download *d, const RequestContext *ctx, const char *url,
                       HlsBody *body, char *effective, long *http_status) {
  if (http_status)
    *http_status = 0;
  if (!context_allows(d, ctx, url) || stopped(d))
    return false;
  if (ctx->stream_origin) {
    CurlStreamBudget budget = curl_stream_budget(ctx->stream_origin, &d->cancel_requested);
    if (!curl_stream_get(&budget, url, 0, 0, body->data, body->limit, &body->size) || stopped(d))
      return false;
    if (!bandwidth_acquire_for_job(&d->bandwidth, &d->speed_limit, NULL, body->size,
                                   &d->cancel_requested, &d->pause_requested, NULL))
      return false;
    if (effective)
      strcpy(effective, url);
    return true;
  }
  CURL *curl = curl_easy_init();
  if (!curl)
    return false;
  DownloadManagerConfig config;
  config_get(&config);
  struct curl_slist *headers = curl_client_build_headers(ctx->extra_headers);
  RequestContext scoped = asset_context(d, ctx, url);
  bool ok = (!ctx->extra_headers || !*ctx->extra_headers || headers) &&
            curl_apply_proxy(curl, &config) == CURLE_OK &&
            curl_apply_origin_auth(curl, &scoped) == CURLE_OK;
#define HLS_SET(option, value)                                                 \
  do {                                                                         \
    if (curl_easy_setopt(curl, option, value) != CURLE_OK)                     \
      ok = false;                                                              \
  } while (0)
  HLS_SET(CURLOPT_URL, url);
  HLS_SET(CURLOPT_PROTOCOLS_STR, "http,https");
  HLS_SET(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
  HLS_SET(CURLOPT_FOLLOWLOCATION, ctx->sensitive ? 0L : 1L);
  HLS_SET(CURLOPT_MAXREDIRS, 10L);
  HLS_SET(CURLOPT_NOSIGNAL, 1L);
  HLS_SET(CURLOPT_FAILONERROR, 1L);
  HLS_SET(CURLOPT_TIMEOUT, (long)config.transfer_timeout_sec);
  HLS_SET(CURLOPT_CONNECTTIMEOUT, (long)config.connect_timeout_sec);
  HLS_SET(CURLOPT_USERAGENT,
          ctx->user_agent ? ctx->user_agent : config.user_agent);
  HLS_SET(CURLOPT_WRITEFUNCTION, body_write);
  HLS_SET(CURLOPT_WRITEDATA, body);
  HLS_SET(CURLOPT_XFERINFOFUNCTION, body_progress);
  HLS_SET(CURLOPT_XFERINFODATA, d);
  HLS_SET(CURLOPT_NOPROGRESS, 0L);
  HLS_SET(CURLOPT_ACCEPT_ENCODING, "");
  if (ctx->cookie)
    HLS_SET(CURLOPT_COOKIE, ctx->cookie);
  if (ctx->referrer)
    HLS_SET(CURLOPT_REFERER, ctx->referrer);
  if (headers)
    HLS_SET(CURLOPT_HTTPHEADER, headers);
#undef HLS_SET
  long status = 0;
  char *final = NULL;
  CURLcode transfer = CURLE_OK;
  if (ok)
    transfer = curl_easy_perform(curl);
  bool has_status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) ==
                    CURLE_OK;
  if (http_status && has_status)
    *http_status = status;
  ok = ok && transfer == CURLE_OK && has_status && status == 200;
  if (ok && effective) {
    ok = curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &final) == CURLE_OK &&
         final && strlen(final) < HLS_URL_MAX;
    if (ok)
      strcpy(effective, final);
  }
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return ok && bandwidth_acquire_for_job(&d->bandwidth, &d->speed_limit, NULL, body->size,
                                         &d->cancel_requested, &d->pause_requested, NULL);
}

static const char *manifest_http_error(long status) {
  switch (status) {
  case 401: return "Manifest request failed: HTTP 401";
  case 403: return "Manifest request failed: HTTP 403";
  case 404: return "Manifest request failed: HTTP 404";
  case 410: return "Manifest request failed: HTTP 410";
  default: return NULL;
  }
}

static bool digest_bytes(const void *data, size_t length, char *hex) {
  unsigned char digest[32];
  unsigned int size = 0;
  if (EVP_Digest(data, length, digest, &size, EVP_sha256(), NULL) != 1 ||
      size != 32)
    return false;
  const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    hex[i * 2] = digits[digest[i] >> 4];
    hex[i * 2 + 1] = digits[digest[i] & 15];
  }
  hex[64] = '\0';
  return true;
}

void stream_layout_init(char layout[STREAM_LAYOUT_SIZE]) {
  memset(layout, '0', STREAM_LAYOUT_SIZE - 1);
  layout[STREAM_LAYOUT_SIZE - 1] = '\0';
}

bool stream_layout_set(char layout[STREAM_LAYOUT_SIZE], unsigned part,
                       const void *data, size_t bytes) {
  char hex[65];
  if (part >= 4 || !digest_bytes(data, bytes, hex))
    return false;
  memcpy(layout + part * 64, hex, 64);
  return true;
}

bool stream_layout_matches(const char *layout, unsigned part, const void *data, size_t bytes) {
  char hex[65];
  return part < 4 && strlen(layout) == STREAM_LAYOUT_SIZE - 1 &&
         digest_bytes(data, bytes, hex) && memcmp(layout + part * 64, hex, 64) == 0;
}

#ifndef _WIN32
static bool safe_file(int fd) {
  struct stat st;
  return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
         st.st_uid == getuid() && st.st_nlink == 1;
}

static int create_file(const char *path) {
  int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (!safe_file(fd) || ftruncate(fd, 0) != 0) {
    if (fd >= 0)
      close(fd);
    return -1;
  }
  return fd;
}

static FILE *read_owned_file(const char *path, uint64_t *size) {
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  struct stat st;
  if (!safe_file(fd) || fstat(fd, &st) != 0 || st.st_size < 0) {
    if (fd >= 0)
      close(fd);
    return NULL;
  }
  FILE *file = fdopen(fd, "rb");
  if (!file)
    close(fd);
  else
    *size = (uint64_t)st.st_size;
  return file;
}
#endif

static bool digest_stream(FILE *file, char *hex, uint64_t *bytes) {
  if (!file)
    return false;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
  unsigned char buffer[16384], digest[32];
  unsigned int size = 0;
  uint64_t count = 0;
  while (ok) {
    size_t got = fread(buffer, 1, sizeof(buffer), file);
    if (!got)
      break;
    count += got;
    ok = EVP_DigestUpdate(ctx, buffer, got) == 1;
  }
  ok = ok && !ferror(file) &&
       EVP_DigestFinal_ex(ctx, digest, &size) == 1 && size == 32;
  if (ok) {
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
      hex[i * 2] = digits[digest[i] >> 4];
      hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    hex[64] = 0;
    *bytes = count;
  }
  EVP_MD_CTX_free(ctx);
  fclose(file);
  return ok;
}

#ifdef _WIN32
static FILE *read_asset(MediaStage *stage, const char *name, uint64_t *size) {
  FileIdentity identity;
  return media_asset_identity(stage, name, &identity)
             ? media_stage_read_owned(stage, name, &identity, size) : NULL;
}

static bool digest_asset(MediaStage *stage, const char *name, char *hex,
                         uint64_t *bytes) {
  uint64_t size;
  return digest_stream(read_asset(stage, name, &size), hex, bytes);
}
#else
static bool digest_file(const char *path, char *hex, uint64_t *bytes) {
  uint64_t size;
  return digest_stream(read_owned_file(path, &size), hex, bytes);
}

static bool write_all(int fd, const void *data, size_t size) {
  const unsigned char *p = data;
  while (size) {
    ssize_t sent = write(fd, p, size);
    if (sent < 0 && errno == EINTR)
      continue;
    if (sent <= 0)
      return false;
    p += sent;
    size -= (size_t)sent;
  }
  return true;
}

#endif

static bool append_stream(FileHandle output, FILE *input, Download *d,
                          uint64_t *offset) {
  if (!input)
    return false;
  unsigned char buffer[16384];
  bool ok = true;
  while (ok && !stopped(d)) {
    size_t got = fread(buffer, 1, sizeof(buffer), input);
    if (!got)
      break;
    ok = *offset <= (uint64_t)INT64_MAX - got &&
         file_pwrite(output, buffer, got, *offset) == 0;
    *offset += got;
  }
  ok = ok && !ferror(input);
  fclose(input);
  return ok && !stopped(d);
}

static bool webvtt_offset(const char *line, int64_t *offset) {
  const char *local = strstr(line, "LOCAL:"), *transport = strstr(line, "MPEGTS:");
  unsigned hours = 0, minutes, seconds, millis;
  unsigned long long ticks;
  int consumed = 0;
  if (!local || !transport ||
      sscanf(transport + 7, "%10llu%n", &ticks, &consumed) != 1 ||
      ticks >= (1ULL << 33) || !strchr(",\r\n", transport[7 + consumed]))
    return false;
  local += 6;
  if (sscanf(local, "%8u:%2u:%2u.%3u%n", &hours, &minutes, &seconds, &millis,
             &consumed) != 4) {
    hours = 0;
    if (sscanf(local, "%2u:%2u.%3u%n", &minutes, &seconds, &millis, &consumed) != 3)
      return false;
  }
  if (minutes >= 60 || seconds >= 60 || !strchr(",\r\n", local[consumed]))
    return false;
  *offset = (int64_t)(ticks * 100 / 9) -
            (((int64_t)hours * 3600 + minutes * 60 + seconds) * 1000 + millis) * 1000;
  return true;
}

/* Standalone WebVTT segments share a clock when their timestamp maps
 * give the same translation. Keep one header and copy the cues verbatim. */
bool media_webvtt_header(FILE *input, int64_t *offset) {
  if (!input)
    return false;
  char line[1024];
  bool valid = fgets(line, sizeof(line), input) && strchr(line, '\n');
  if (valid) {
    const char *signature = strncmp(line, "\xef\xbb\xbf", 3) == 0 ? line + 3 : line;
    valid = strncmp(signature, "WEBVTT", 6) == 0 &&
            strchr(" \t\r\n", signature[6]) != NULL;
  }
  int64_t mapped = 0;
  bool has_map = false, ended = false;
  for (unsigned i = 0; valid && i < 64 && fgets(line, sizeof(line), input); ++i) {
    if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) {
      ended = true;
      break;
    }
    if (!strchr(line, '\n')) {
      valid = false;
    } else if (strncmp(line, "X-TIMESTAMP-MAP=", 16) == 0) {
      valid = !has_map && webvtt_offset(line + 16, &mapped);
      has_map = true;
    }
  }
  *offset = mapped;
  return valid && ended;
}

static bool append_webvtt(FileHandle output, FILE *input, Download *d,
                          uint64_t *bytes, bool first, int64_t *offset) {
  int64_t mapped;
  bool valid = media_webvtt_header(input, &mapped) && (first || *offset == mapped);
  if (valid && first) {
    *offset = mapped;
    valid = fseek(input, 0, SEEK_SET) == 0;
  }
  if (valid && !first) {
    valid = *bytes <= (uint64_t)INT64_MAX - 2 &&
            file_pwrite(output, "\n\n", 2, *bytes) == 0;
    if (valid)
      *bytes += 2;
  }
  if (valid)
    return append_stream(output, input, d, bytes);
  if (input)
    fclose(input);
  return false;
}

/* EVP's default padding is PKCS#7, as required for HLS AES-128 CBC. */
static bool decrypt_file(HlsJob *job, const unsigned char *key) {
  char temporary[HLS_PATH_MAX];
  int n = snprintf(temporary, sizeof(temporary), "%s.dec", job->path);
  if (n < 0 || (size_t)n >= sizeof(temporary))
    return false;
  uint64_t size, offset = 0;
#ifdef _WIN32
  MediaStage *stage = job->queue->stage;
  FileIdentity temporary_identity;
  FILE *input = media_stage_read_owned(stage, job->path, &job->identity, &size);
  FileHandle output = media_asset_reset(stage, temporary, 0, &temporary_identity)
      ? media_stage_open_owned(stage, temporary, &temporary_identity) : INVALID_FILE_HANDLE;
#else
  FILE *input = read_owned_file(job->path, &size);
  FileHandle output = create_file(temporary);
#endif
  EVP_CIPHER_CTX *cipher = EVP_CIPHER_CTX_new();
  bool ok = input && output != INVALID_FILE_HANDLE && cipher &&
            EVP_DecryptInit_ex(cipher, EVP_aes_128_cbc(), NULL, key,
                               job->key->iv) == 1;
  unsigned char data[16384], clear[16384 + EVP_MAX_BLOCK_LENGTH];
  while (ok && !stopped(job->download)) {
    size_t got = fread(data, 1, sizeof(data), input);
    if (!got)
      break;
    int length = 0;
    ok = EVP_DecryptUpdate(cipher, clear, &length, data, (int)got) == 1 &&
         offset <= (uint64_t)INT64_MAX - (unsigned)length &&
         file_pwrite(output, clear, (size_t)length, offset) == 0;
    offset += (unsigned)length;
  }
  int length = 0;
  ok = ok && !stopped(job->download) && !ferror(input) &&
       EVP_DecryptFinal_ex(cipher, clear, &length) == 1 &&
       offset <= (uint64_t)INT64_MAX - (unsigned)length &&
       file_pwrite(output, clear, (size_t)length, offset) == 0;
  OPENSSL_cleanse(clear, sizeof(clear));
  EVP_CIPHER_CTX_free(cipher);
  if (input)
    fclose(input);
#ifdef _WIN32
  file_close(output);
  if (ok) {
    /* Keep the segment identity stable. An interrupted copy fails the
     * journal's digest check on the next run. */
    output = media_stage_open_owned(stage, job->path, &job->identity);
    offset = 0;
    ok = output != INVALID_FILE_HANDLE && media_stage_resize(output, 0) &&
         append_stream(output, media_stage_read_owned(stage, temporary,
                           &temporary_identity, &size), job->download, &offset) &&
         file_download_flush(output);
    file_close(output);
  }
#else
  if (output >= 0) {
    ok = ok && fsync(output) == 0;
    close(output);
  }
  if (ok)
    ok = rename(temporary, job->path) == 0;
  if (!ok)
    unlink(temporary);
#endif
  return ok;
}

static bool retry_delay(HlsJob *job, uint64_t attempt) {
  uint64_t delay = (uint64_t)job->config.retry_base_delay_sec;
  uint64_t cap = (uint64_t)job->config.retry_max_delay_sec;
  for (uint64_t i = 0; i < attempt && delay < cap; i++)
    delay = delay > cap / 2 ? cap : delay * 2;
  if (delay > cap)
    delay = cap;
  for (uint64_t tick = 0; tick < delay * 10; tick++) {
    if (stopped(job->download))
      return false;
    dm_thread_sleep_ms(100);
  }
  return !stopped(job->download);
}

// Update the estimate as each asset completes.
static void observe_segment_size(HlsJob *job, uint64_t size) {
  HlsEstimate *estimate = job->estimate;
  if (!estimate || !size || size == job->observed_bytes)
    return;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  long double change = (long double)size - job->observed_bytes;
  if (job->duration > 0) {
    if (!job->observed_bytes)
      estimate->sampled_duration += job->duration;
    estimate->sampled_bytes += change;
  } else {
    estimate->map_bytes += change;
  }
  job->observed_bytes = size;
  if (estimate->sampled_duration > 0) {
    long double total = estimate->prior_bytes + estimate->map_bytes +
        estimate->sampled_bytes * estimate->total_duration /
            estimate->sampled_duration;
    job->download->estimated_total_size =
        total >= (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)total;
  }
  dm_mutex_unlock(mutex);
}

static bool reset_segment(HlsJob *job, uint64_t size) {
#ifdef _WIN32
  return media_asset_reset(job->queue->stage, job->path, size, &job->identity);
#else
  (void)size;
  int fd = create_file(job->path);
  if (fd < 0)
    return false;
  close(fd);
  return true;
#endif
}

static bool digest_segment(HlsJob *job, char *hash, uint64_t *size) {
#ifdef _WIN32
  return digest_asset(job->queue->stage, job->path, hash, size);
#else
  return digest_file(job->path, hash, size);
#endif
}

static bool transfer_segment(HlsJob *job, WorkerAsset *asset,
                             _Atomic uint64_t *progress) {
  Range range = {.whole_file = true, .unknown_size = true};
  if (job->range.length) {
    if (job->range.length - 1 > UINT64_MAX - job->range.start)
      return false;
    range = (Range){.start = job->range.start,
                    .end = job->range.start + (job->range.length - 1)};
  }

  const char *path = job->path;
#ifdef _WIN32
  char resolved[IPC_MAX_PATH_LEN];
  path = resolved;
  if (!media_stage_file_path(job->queue->stage, job->path, &job->identity,
                             resolved, sizeof(resolved)))
    return false;
#endif
  RequestContext scoped = asset_context(job->download, job->context, job->url);
  return worker_pool_fetch_asset(
      job->url, range, path,
#ifdef _WIN32
      &job->identity,
#endif
      &job->download->bytes_downloaded, &job->download->cancel_requested,
      &job->download->pause_requested, progress, &scoped,
      asset, job->download->id);
}

static bool valid_saved_validator(const char *value) {
  if (!*value)
    return false;
  for (const unsigned char *p = (const unsigned char *)value; *p; p++)
    if (*p < 32 || *p == 127)
      return false;
  return true;
}

static int download_segment(HlsJob *job) {
  HlsSaved old = job->saved;
  job->saved.valid = false;
  if (!context_allows(job->download, job->context, job->url) ||
      (job->key->encrypted &&
       !context_allows(job->download, job->context, job->key->url)))
    return -1;
  bool http1 = false;
  unsigned timeouts = 0;
  for (uint64_t attempt = 0;
       attempt <= (uint64_t)job->config.retry_max_attempts; attempt++) {
    if (stopped(job->download) || (attempt && !retry_delay(job, attempt - 1)))
      break;
    unsigned char key[16] = {0};
    char key_digest[65] = "";
    bool ready = true;
    if (job->key->encrypted) {
      HlsBody body = {.data = key, .limit = 16, .download = job->download};
      ready =
          fetch_body(job->download, job->context, job->key->url, &body, NULL,
                     NULL) &&
          body.size == 16 && digest_bytes(key, sizeof(key), key_digest);
    }
    WorkerAsset asset = {.http1 = http1, .limiter = &job->download->bandwidth,
                         .cap = &job->download->speed_limit};
    size_t tag_length = strlen(old.etag);
    bool strong_tag = tag_length >= 2 && old.etag[0] == '"' &&
                      strchr(old.etag + 1, '"') == old.etag + tag_length - 1;
    const char *etag = strong_tag && valid_saved_validator(old.etag) ? old.etag : NULL;
    const char *modified = !etag && valid_saved_validator(old.modified)
                               ? old.modified : NULL;
    char hash[65];
    uint64_t size = 0;
    bool revalidate = ready && old.valid && (etag || modified) &&
                      strcmp(old.key_sha256, key_digest) == 0 &&
                      digest_segment(job, hash, &size) && strcmp(hash, old.sha256) == 0;
#ifdef _WIN32
    if (revalidate)
      revalidate = media_asset_identity(job->queue->stage, job->path, &job->identity);
#endif
    if (revalidate) {
      asset.if_none_match = etag;
      asset.if_modified_since = modified;
    } else if (ready) {
      ready = reset_segment(job, job->range.length);
      old.valid = false;
    }

    _Atomic uint64_t progress = 0;
    ready = ready && transfer_segment(job, &asset, &progress);
    if (ready && asset.not_modified) {
      job->saved = old;
      observe_segment_size(job, size);
      atomic_fetch_add(&job->download->bytes_downloaded, size);
      OPENSSL_cleanse(key, sizeof(key));
      return 0;
    }

    uint64_t received = atomic_load(&progress);
    if (received || ready)
      old.valid = false;
    timeouts = asset.error == CURLE_OPERATION_TIMEDOUT ? timeouts + 1 : 0;
    if (asset.error == CURLE_HTTP2 || asset.error == CURLE_HTTP2_STREAM || timeouts >= 2)
      http1 = true;
    if (ready && job->key->encrypted)
      ready = decrypt_file(job, key);
    OPENSSL_cleanse(key, sizeof(key));
    ready = ready && digest_segment(job, hash, &size);
    if (ready) {
      strcpy(job->saved.sha256, hash);
      strcpy(job->saved.key_sha256, key_digest);
      strcpy(job->saved.etag, asset.response.etag);
      strcpy(job->saved.modified, asset.response.last_modified);
      job->saved.valid = true;
      observe_segment_size(job, size);
      if (size < received)
        atomic_fetch_sub(&job->download->bytes_downloaded, received - size);
      else if (size > received)
        atomic_fetch_add(&job->download->bytes_downloaded, size - received);
      return 0;
    }
    atomic_fetch_sub(&job->download->bytes_downloaded, received);
  }
  return -1;
}

static bool saved_string(cJSON *root, const char *name, char *out,
                         size_t size) {
  cJSON *field = cJSON_GetObjectItemCaseSensitive(root, name);
  if (!cJSON_IsString(field) || strlen(field->valuestring) >= size)
    return false;
  strcpy(out, field->valuestring);
  return true;
}

static cJSON *read_state(HlsSegmentQueue *queue) {
  uint64_t length;
#ifdef _WIN32
  FILE *file = media_stage_read_journal(queue->stage, queue->state_path,
                                        &queue->state_identity, &length);
  queue->has_state_identity = file != NULL;
#else
  FILE *file = read_owned_file(queue->state_path, &length);
#endif
  if (!file)
    return NULL;
  if (length == 0 || length > HLS_STATE_MAX) {
    fclose(file);
    return NULL;
  }
  size_t size = (size_t)length;
  char *text = malloc(size + 1);
  if (!text) {
    fclose(file);
    return NULL;
  }
  size_t received = fread(text, 1, size, file);
  bool complete = received == size && !ferror(file);
  fclose(file);
  text[received] = '\0';
  cJSON *root =
      complete && !memchr(text, '\0', size) ? cJSON_Parse(text) : NULL;
  free(text);
  return root;
}

static void load_state(HlsSegmentQueue *queue, cJSON *root) {
  const char *fingerprint = queue->fingerprint;
  HlsSaved *saved = queue->saved;
  size_t count = queue->count;
  cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "version");
  cJSON *hash = cJSON_GetObjectItemCaseSensitive(root, "manifest");
  cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
  const cJSON *layout = cJSON_GetObjectItemCaseSensitive(root, "layout");
  bool exact = cJSON_IsString(hash) && strcmp(hash->valuestring, fingerprint) == 0;
  const RequestOptions *request = queue->download->request;
  bool refreshed = request && request->media_refresh_url[0] && queue->resume_layout[0] &&
      cJSON_IsString(layout) && strcmp(layout->valuestring, queue->resume_layout) == 0;
  if (cJSON_IsNumber(version) && version->valuedouble == 1 &&
      (exact || refreshed) &&
      cJSON_IsArray(items) && (size_t)cJSON_GetArraySize(items) == count) {
    for (size_t i = 0; i < count; i++) {
      cJSON *item = cJSON_GetArrayItem(items, (int)i);
      saved[i].valid =
          saved_string(item, "sha256", saved[i].sha256,
                       sizeof(saved[i].sha256)) &&
          saved_string(item, "key", saved[i].key_sha256,
                       sizeof(saved[i].key_sha256)) &&
          saved_string(item, "etag", saved[i].etag, sizeof(saved[i].etag)) &&
          saved_string(item, "modified", saved[i].modified,
                       sizeof(saved[i].modified));
      if (!exact)
        saved[i].modified[0] = 0; /* only a strong entity tag can revalidate a replacement */
    }
  }
}

static bool save_state(HlsSegmentQueue *queue) {
  const char *path = queue->state_path, *fingerprint = queue->fingerprint;
  const HlsSaved *saved = queue->saved;
  size_t count = queue->count;
  cJSON *root = cJSON_CreateObject(), *items = NULL;
  bool ok = root && cJSON_AddNumberToObject(root, "version", queue->live ? 2 : 1) &&
            cJSON_AddStringToObject(root, "manifest", queue->live ? queue->live_identity : fingerprint) &&
            (items = cJSON_AddArrayToObject(root, "items"));
  if (ok && !queue->live && queue->resume_layout[0])
    ok = cJSON_AddStringToObject(root, "layout", queue->resume_layout) != NULL;
  for (size_t i = 0; ok && i < count; i++) {
    cJSON *item = saved[i].valid ? cJSON_CreateObject() : cJSON_CreateNull();
    if (!item) {
      ok = false;
      break;
    }
    if (saved[i].valid)
      ok = cJSON_AddStringToObject(item, "sha256", saved[i].sha256) &&
           cJSON_AddStringToObject(item, "key", saved[i].key_sha256) &&
           cJSON_AddStringToObject(item, "etag", saved[i].etag) &&
           cJSON_AddStringToObject(item, "modified", saved[i].modified);
    if (ok && queue->live) {
      char sequence[24], epoch[24];
      snprintf(sequence, sizeof(sequence), "%" PRIu64, saved[i].sequence);
      snprintf(epoch, sizeof(epoch), "%" PRIu64, saved[i].epoch);
      ok = cJSON_AddStringToObject(item, "sequence", sequence) &&
           cJSON_AddStringToObject(item, "epoch", epoch) &&
           cJSON_AddBoolToObject(item, "init", saved[i].init) &&
           cJSON_AddStringToObject(item, "layout", saved[i].layout);
    }
    if (!ok || !cJSON_AddItemToArray(items, item)) {
      cJSON_Delete(item);
      ok = false;
    }
  }
  char *text = ok ? cJSON_PrintUnformatted(root) : NULL;
#ifdef _WIN32
  ok = text && media_stage_write_journal(queue->stage, path,
      queue->has_state_identity ? &queue->state_identity : NULL,
      text, strlen(text), &queue->state_identity) == 0;
  if (ok)
    queue->has_state_identity = true;
#else
  char temporary[HLS_PATH_MAX];
  int n = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
  int fd = text && n >= 0 && (size_t)n < sizeof(temporary)
               ? create_file(temporary)
               : -1;
  ok = fd >= 0 && write_all(fd, text, strlen(text)) && fsync(fd) == 0;
  if (fd >= 0)
    close(fd);
  if (ok)
    ok = rename(temporary, path) == 0;
  if (n >= 0 && (size_t)n < sizeof(temporary) && !ok)
    unlink(temporary);
#endif
  cJSON_free(text);
  cJSON_Delete(root);
  return ok;
}

static bool item_path(const char *directory, size_t index, char *out,
                      size_t size) {
#ifdef _WIN32
  int n = snprintf(out, size, "%s-item-%zu", directory, index);
#else
  int n = snprintf(out, size, "%s/item-%zu", directory, index);
#endif
  return n >= 0 && (size_t)n < size;
}

/* Only hashes and timeline coordinates enter the journal. Request URLs,
 * cookies and keys remain in the worker's ephemeral window. */
static bool hash_layout(const char *url, HlsByteRange range, const HlsKey *key,
                        char hash[65]) {
  char data[2 * HLS_URL_MAX + 128];
  int n = snprintf(data, sizeof(data), "%.*s\n%" PRIu64 ":%" PRIu64 "\n%d:%.*s",
                   (int)strcspn(url, "?#"), url, range.start, range.length,
                   key->encrypted, (int)strcspn(key->url, "?#"), key->url);
  if (n < 0 || (size_t)n + sizeof(key->iv) > sizeof(data))
    return false;
  memcpy(data + n, key->iv, sizeof(key->iv));
  return digest_bytes(data, (size_t)n + sizeof(key->iv), hash);
}

/* Stable layout identity for query-token rotation. A matching layout only
 * enables conditional requests. Every reused segment still needs a 304 and
 * its local digest and key checks to succeed. */
static void resume_layout(HlsSegmentQueue *queue, const char *source) {
  const HlsPlaylist *p = queue->playlist;
  char source_hash[65], item[65];
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = ctx && digest_bytes(source, strcspn(source, "?#"), source_hash) &&
      EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
      EVP_DigestUpdate(ctx, source_hash, sizeof(source_hash)) == 1;
  for (size_t i = 0; ok && i < p->map_count; ++i) {
    const HlsMap *map = &p->maps[i];
    ok = hash_layout(map->url, map->range, &map->key, item) &&
         EVP_DigestUpdate(ctx, item, sizeof(item)) == 1;
  }
  for (size_t i = 0; ok && i < p->segment_count; ++i) {
    const HlsSegment *segment = &p->segments[i];
    char coordinates[128];
    int n = snprintf(coordinates, sizeof(coordinates), "%" PRIu64 "/%" PRIu64 "/%zu/%.17g",
                     segment->sequence, segment->discontinuity_sequence, segment->map_index,
                     segment->duration);
    ok = n > 0 && (size_t)n < sizeof(coordinates) &&
         hash_layout(segment->url, segment->range, &segment->key, item) &&
         EVP_DigestUpdate(ctx, item, sizeof(item)) == 1 &&
         EVP_DigestUpdate(ctx, coordinates, (size_t)n + 1) == 1;
  }
  unsigned char digest[32];
  unsigned int size = 0;
  if (ok && EVP_DigestFinal_ex(ctx, digest, &size) == 1 && size == sizeof(digest))
    for (size_t i = 0; i < sizeof(digest); ++i)
      snprintf(queue->resume_layout + i * 2, 3, "%02x", digest[i]);
  EVP_MD_CTX_free(ctx);
}

static bool load_live_items(HlsSegmentQueue *queue, cJSON *root) {
  cJSON *identity = cJSON_GetObjectItemCaseSensitive(root, "manifest");
  cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
  int count = cJSON_GetArraySize(items);
  if (!cJSON_IsString(identity) || strcmp(identity->valuestring, queue->live_identity) ||
      !cJSON_IsArray(items) || count > HLS_MAX_SEGMENTS + HLS_MAX_MAPS)
    return false;
  HlsSaved *saved = calloc((size_t)count + 1, sizeof(*saved));
  if (!saved)
    return false;
  free(queue->saved);
  queue->saved = saved;
  queue->count = 0;
  uint64_t total = 0;
  cJSON *item;
  cJSON_ArrayForEach(item, items) {
    HlsSaved *record = &saved[queue->count];
    HlsJob job = {.queue = queue};
    char seq[24], epoch[24], digest[65];
    uint64_t bytes;
    cJSON *init = cJSON_GetObjectItemCaseSensitive(item, "init");
    if (!cJSON_IsBool(init) ||
        !saved_string(item, "sequence", seq, sizeof(seq)) || !integer(seq, &record->sequence) ||
        !saved_string(item, "epoch", epoch, sizeof(epoch)) || !integer(epoch, &record->epoch) ||
        !saved_string(item, "layout", record->layout, sizeof(record->layout)) ||
        !saved_string(item, "sha256", record->sha256, sizeof(record->sha256)) ||
        !item_path(queue->directory, queue->count, job.path, sizeof(job.path)) ||
        !digest_segment(&job, digest, &bytes) || strcmp(digest, record->sha256))
      return false;
    record->valid = true;
    record->init = cJSON_IsTrue(init);
    total += bytes;
    queue->count++;
  }
  atomic_store(&queue->download->bytes_downloaded, total);
  return true;
}

static bool capture_item(HlsSegmentQueue *queue, const HlsSegment *segment,
                         const HlsMap *map, const char *layout) {
  HlsJob job = {.download = queue->download, .queue = queue, .config = *queue->config,
                .context = queue->context, .key = map ? &map->key : &segment->key,
                .range = map ? map->range : segment->range,
                .url = map ? map->url : segment->url};
  if (!item_path(queue->directory, queue->count, job.path, sizeof(job.path)) ||
      download_segment(&job) != 0)
    return false;
  job.saved.sequence = segment->sequence;
  job.saved.epoch = segment->discontinuity_sequence;
  job.saved.init = map != NULL;
  strcpy(job.saved.layout, layout);
  queue->saved[queue->count++] = job.saved;
  return true;
}

/* Record each segment and its initialization section as one checkpoint.
 * Restore the local prefix even if the origin has already evicted it. */
static int capture_windows(HlsSegmentQueue *queue, HlsPlaylist *window,
                           const char *url, cJSON *state, bool *partial) {
  bool restored = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(state, "version")) &&
                  cJSON_GetObjectItemCaseSensitive(state, "version")->valueint == 2;
  if (restored && !load_live_items(queue, state)) {
    queue_manager_set_site_error(queue->download->id, "Live capture checkpoint could not be verified");
    return -9;
  }
  if (!restored)
    queue->count = 0;
  char last_map[65] = "";
  for (size_t i = queue->count; i > 0; --i)
    if (queue->saved[i - 1].init) {
      strcpy(last_map, queue->saved[i - 1].layout);
      break;
    }
  unsigned char *data = malloc(HLS_MAX_PLAYLIST_BYTES + 1);
  if (!data)
    return -1;
  int result = -1;
  for (;;) {
    for (size_t i = 0; i < window->segment_count; i++) {
      const HlsSegment *segment = &window->segments[i];
      HlsSaved *last = queue->count ? &queue->saved[queue->count - 1] : NULL;
      char layout[65], map_layout[65] = "";
      if (!hash_layout(segment->url, segment->range, &segment->key, layout))
        goto done;
      if (last && segment->sequence <= last->sequence) {
        if (segment->sequence == last->sequence &&
            (last->epoch != segment->discontinuity_sequence || strcmp(last->layout, layout))) {
          *partial = true;
          goto complete;
        }
        continue;
      }
      if (last && (segment->sequence - last->sequence != 1 ||
                   segment->discontinuity_sequence < last->epoch)) {
        *partial = true;
        goto complete;
      }
      const HlsMap *map = segment->map_index == HLS_NO_MAP ? NULL :
                          &window->maps[segment->map_index];
      if (map && !hash_layout(map->url, map->range, &map->key, map_layout))
        goto done;
      bool new_map = map && (strcmp(last_map, map_layout) || !last ||
                              segment->discontinuity_sequence != last->epoch);
      size_t expanded = queue->count + 1 + new_map;
      if (expanded > HLS_MAX_SEGMENTS + HLS_MAX_MAPS) {
        *partial = true;
        goto complete;
      }
      HlsSaved *saved = realloc(queue->saved, expanded * sizeof(*saved));
      if (!saved)
        goto done;
      queue->saved = saved;
      if ((new_map && !capture_item(queue, segment, map, map_layout)) ||
          !capture_item(queue, segment, NULL, layout) || !save_state(queue))
        goto done;
      strcpy(last_map, map_layout);
    }
    if (window->end_list)
      break;
    uint64_t seconds = window->target_duration;
    while (seconds-- && !stopped(queue->download))
      for (int tick = 0; tick < 10 && !stopped(queue->download); tick++)
        dm_thread_sleep_ms(100);
    if (stopped(queue->download))
      goto done;
    HlsBody body = {.data = data, .limit = HLS_MAX_PLAYLIST_BYTES, .download = queue->download};
    char base[HLS_URL_MAX], error[128];
    long status = 0;
    if (!fetch_body(queue->download, queue->context, url, &body, base, &status)) {
      const char *message = manifest_http_error(status);
      if (message) {
        queue_manager_set_site_error(queue->download->id, message);
        result = -10;
      }
      goto done;
    }
    hls_playlist_free(window);
    if (hls_parse((char *)data, body.size, base, window, error, sizeof(error)) != HLS_OK ||
        window->is_master) {
      queue_manager_set_site_error(queue->download->id, "Invalid updated live HLS playlist");
      result = -9;
      goto done;
    }
  }
complete:
  hls_playlist_free(window);
  window->segments = calloc(queue->count, sizeof(*window->segments));
  if (window->segments) {
    window->segment_count = queue->count;
    for (size_t i = 0; i < queue->count; i++) {
      window->segments[i].map_index = HLS_NO_MAP;
      window->segments[i].discontinuity_sequence = queue->saved[i].epoch;
    }
    result = 0;
  }
done:
  free(data);
  return result;
}

static FILE *read_join_item(HlsSegmentQueue *queue, size_t index) {
  char path[HLS_PATH_MAX];
  uint64_t size;
  if (!item_path(queue->directory, index, path, sizeof(path)))
    return NULL;
#ifdef _WIN32
  return read_asset(queue->stage, path, &size);
#else
  return read_owned_file(path, &size);
#endif
}

static bool stage_join_item(HlsSegmentQueue *queue, size_t index, FILE *epoch) {
  FILE *input = read_join_item(queue, index);
  if (!input)
    return false;
  unsigned char buffer[16384];
  bool ok = true;
  while (ok && !stopped(queue->download)) {
    size_t bytes = fread(buffer, 1, sizeof(buffer), input);
    if (!bytes)
      break;
    ok = fwrite(buffer, 1, bytes, epoch) == bytes;
  }
  ok = ok && feof(input) && !ferror(input) && !stopped(queue->download);
  fclose(input);
  return ok;
}

static bool join_discontinuities(HlsSegmentQueue *queue, const HlsPlaylist *playlist,
                                 FileHandle output, bool mp4, uint64_t *bytes) {
  FILE *epochs[64] = {0};
  size_t count = 0, last_map = HLS_NO_MAP;
  uint64_t previous = 0;
  bool ok = true;
  for (size_t i = 0; ok && i < playlist->segment_count; ++i) {
    const HlsSegment *segment = &playlist->segments[i];
    uint64_t epoch = segment->discontinuity_sequence;
    if (!count || epoch != previous) {
      if (count == sizeof(epochs) / sizeof(epochs[0])) {
        ok = false;
        break;
      }
      epochs[count++] = file_open_scratch(queue->download->dest_path);
      ok = epochs[count - 1] != NULL;
      last_map = HLS_NO_MAP;
      previous = epoch;
    }
    if (ok && segment->map_index != HLS_NO_MAP && segment->map_index != last_map) {
      last_map = segment->map_index;
      ok = stage_join_item(queue, last_map, epochs[count - 1]);
    }
    if (ok)
      ok = stage_join_item(queue, playlist->map_count + i, epochs[count - 1]);
  }
  FILE *joined = ok ? file_open_scratch(queue->download->dest_path) : NULL;
  if (joined) {
    for (size_t i = 0; ok && i < count; ++i)
      ok = fseek(epochs[i], 0, SEEK_SET) == 0;
    MuxerOptions options = {.format = mp4 ? MUXER_MP4 : MUXER_MPEGTS,
        .cancel = &queue->download->cancel_requested,
        .pause = &queue->download->pause_requested,
        .timeout_sec = queue->config->transfer_timeout_sec};
    ok = ok && muxer_join_epochs(epochs, count, joined, &options) == MUXER_OK &&
         fseek(joined, 0, SEEK_SET) == 0 && media_write_stream(joined, output, bytes, queue->download);
    fclose(joined);
  } else {
    ok = false;
  }
  for (size_t i = 0; i < count; ++i)
    if (epochs[i])
      fclose(epochs[i]);
  return ok;
}

static int segment_queue_worker(void *arg) {
  HlsSegmentQueue *queue = arg;
  char download_context[16];
  snprintf(download_context, sizeof(download_context), "%u",
           queue->download->id);
  log_context_set("download", download_context);

  for (;;) {
    dm_mutex_lock(&queue->mutex);
    if (queue->failed || queue->next == queue->count ||
        stopped(queue->download)) {
      dm_mutex_unlock(&queue->mutex);
      break;
    }
    size_t index = queue->next++;
    HlsJob job = {.download = queue->download,
                  .queue = queue,
                  .context = queue->context,
                  .config = *queue->config,
                  .saved = queue->saved[index],
                  .estimate = queue->estimate};
    dm_mutex_unlock(&queue->mutex);

    const HlsPlaylist *playlist = queue->playlist;
    if (index < playlist->map_count) {
      job.url = playlist->maps[index].url;
      job.key = &playlist->maps[index].key;
      job.range = playlist->maps[index].range;
    } else {
      const HlsSegment *segment = &playlist->segments[index - playlist->map_count];
      job.url = segment->url;
      job.key = &segment->key;
      job.range = segment->range;
      job.duration = segment->duration;
    }
    bool ok = item_path(queue->directory, index, job.path, sizeof(job.path)) &&
              download_segment(&job) == 0;

    dm_mutex_lock(&queue->mutex);
    queue->saved[index] = job.saved;
    if (!ok)
      queue->failed = true;
    // Checkpoint completed segments even if an earlier segment is still running.
    if (++queue->pending >= queue->parallel) {
      if (save_state(queue))
        queue->pending = 0;
      else
        queue->failed = true;
    }
    dm_mutex_unlock(&queue->mutex);
  }

  log_context_clear();
  return 0;
}

static bool download_segments(HlsSegmentQueue *queue) {
  if (!save_state(queue) ||
      dm_mutex_init(&queue->mutex) != 0)
    return false;

  dm_thread_t threads[MAX_WORKERS];
  size_t started = 0;
  while (started < queue->parallel && started < queue->count) {
    if (dm_thread_create(&threads[started], segment_queue_worker, queue) != 0) {
      dm_mutex_lock(&queue->mutex);
      queue->failed = true;
      dm_mutex_unlock(&queue->mutex);
      break;
    }
    started++;
  }
  for (size_t i = 0; i < started; i++)
    dm_thread_join(&threads[i], NULL);
  dm_mutex_destroy(&queue->mutex);

  bool saved = !queue->pending ||
               save_state(queue);
  return saved && !queue->failed && queue->next == queue->count;
}

#ifndef _WIN32
static void discard_state(const char *destination, bool with_companion) {
  char directory[HLS_PATH_MAX], state[HLS_PATH_MAX], path[HLS_PATH_MAX];
  int n = snprintf(directory, sizeof(directory), "%s.hlsparts", destination);
  if (n < 0 || (size_t)n >= sizeof(directory))
    return;
  struct stat st;
  if (lstat(directory, &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != getuid() || (st.st_mode & 077))
    return;
  n = snprintf(path, sizeof(path), "%s/lock", directory);
  if (n < 0 || (size_t)n >= sizeof(path))
    return;
  int lock = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
  if (!safe_file(lock) || flock(lock, LOCK_EX | LOCK_NB) != 0) {
    if (lock >= 0)
      close(lock);
    return;
  }
  if (with_companion) {
    const char *names[] = {"audio.m4a", "captions"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
      n = snprintf(path, sizeof(path), "%s/%s", directory, names[i]);
      if (n >= 0 && (size_t)n < sizeof(path)) {
        discard_state(path, false);
        unlink(path);
      }
    }
  }
  for (size_t i = 0; i < HLS_MAX_SEGMENTS + HLS_MAX_MAPS; i++) {
    if (item_path(directory, i, path, sizeof(path)))
      unlink(path);
    n = snprintf(path, sizeof(path), "%s/item-%zu.dec", directory, i);
    if (n >= 0 && (size_t)n < sizeof(path))
      unlink(path);
  }
  n = snprintf(path, sizeof(path), "%s/remux.mp4", directory);
  if (n >= 0 && (size_t)n < sizeof(path))
    unlink(path);
  n = snprintf(path, sizeof(path), "%s/concat", directory);
  if (n >= 0 && (size_t)n < sizeof(path))
    unlink(path);
  n = snprintf(state, sizeof(state), "%s.hlsstate", destination);
  if (n >= 0 && (size_t)n < sizeof(state))
    unlink(state);
  n = snprintf(state, sizeof(state), "%s.hlsstate.tmp", destination);
  if (n >= 0 && (size_t)n < sizeof(state))
    unlink(state);
  n = snprintf(path, sizeof(path), "%s/lock", directory);
  if (n >= 0 && (size_t)n < sizeof(path))
    unlink(path);
  rmdir(directory);
  close(lock);
}

void hls_discard_state(const char *destination) {
  discard_state(destination, true);
}

static int remux_file(Download *d, const char *input, const char *audio,
                      const char *subtitle, MuxerFormat format,
                      const MuxerTrackMetadata *renditions,
                      const char *output, uint64_t *bytes) {
  atomic_store(&d->finishing, true);
  int fd = create_file(output);
  if (fd < 0)
    return -1;
  close(fd);
  DownloadManagerConfig config;
  config_get(&config);
  int result = media_remux_native(input, audio, subtitle, NULL, output, format, d,
                                         config.transfer_timeout_sec, renditions);
  if (result == 0) {
    fd = open(output, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    if (!safe_file(fd) || fstat(fd, &info) != 0 || info.st_size <= 0 ||
        fsync(fd) != 0)
      result = -1;
    else
      *bytes = (uint64_t)info.st_size;
    if (fd >= 0)
      close(fd);
  }
  if (result != 0)
    unlink(output);
  return result;
}

static int remux_output(Download *d, const char *directory) {
  atomic_store(&d->finishing, true);
  if (d->request && d->request->expected_sha256[0]) {
    LOG_INFO("HLS download %u: retain checksum-verified native output", d->id);
    return 0;
  }
  char temporary[HLS_PATH_MAX];
  int n = snprintf(temporary, sizeof(temporary), "%s/remux.mp4", directory);
  if (n < 0 || (size_t)n >= sizeof(temporary))
    return 0;
  uint64_t bytes = 0;
  int rc = remux_file(d, d->dest_path, NULL, NULL, MUXER_MP4, NULL, temporary, &bytes);
  if (rc != 0 || stopped(d)) {
    unlink(temporary);
    if (stopped(d))
      return -1;
    LOG_WARN("HLS download %u: remux failed (%d); retained native output",
             d->id, rc);
    return 0;
  }
  char requested[sizeof(d->dest_path)], published[sizeof(d->dest_path)];
  size_t length = strlen(d->dest_path);
  const char *slash = strrchr(d->dest_path, '/'),
             *extension = strrchr(d->dest_path, '.');
  if (extension && (!slash || extension > slash))
    length = (size_t)(extension - d->dest_path);
  if (length + sizeof(".mp4") > sizeof(requested)) {
    unlink(temporary);
    return 0;
  }
  memcpy(requested, d->dest_path, length);
  memcpy(requested + length, ".mp4", sizeof(".mp4"));
  bool linked = false;
  for (int attempt = 0; attempt < 1000000; attempt++) {
    if (!path_make_unique(requested, published, sizeof(published)))
      break;
    if (link(temporary, published) == 0) {
      linked = true;
      break;
    }
    if (errno != EEXIST)
      break;
  }
  if (!linked) {
    unlink(temporary);
    LOG_WARN("HLS download %u: cannot publish MP4; retained native output",
             d->id);
    return 0;
  }
  char original[sizeof(d->dest_path)];
  strcpy(original, d->dest_path);
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  int saved = stopped(d) ? -1 : db_update_media_output(d->id, published, bytes);
  if (saved == 0) {
    strcpy(d->dest_path, published);
    d->total_size = bytes;
    atomic_store(&d->bytes_downloaded, bytes);
    atomic_store(&d->auto_filename, false);
  }
  dm_mutex_unlock(mutex);
  unlink(temporary);
  if (saved != 0) {
    unlink(published);
    LOG_WARN("HLS download %u: cannot persist MP4 destination; retained native "
             "output",
             d->id);
    return stopped(d) ? -1 : 0;
  }
  if (unlink(original) != 0)
    LOG_WARN("HLS download %u: could not remove native output after remux",
             d->id);
  return 0;
}

#endif

static int run_asset_playlist(Download *d, const char *destination,
                              const HlsPlaylist *provided, const char *identity,
                              uint64_t *output_bytes, bool last_track, int64_t *caption_offset
#ifdef _WIN32
                              , MediaStage *stage
#endif
                              );

static int fetch_companion(Download *d, const RequestContext *context,
                                 const char *url, const char *path, int64_t *caption_offset
#ifdef _WIN32
                                 , MediaStage *stage
#endif
                                 ) {
  unsigned char *data = malloc(HLS_MAX_PLAYLIST_BYTES + HLS_URL_MAX);
  if (!data)
    return -1;
  HlsBody body = {.data = data, .limit = HLS_MAX_PLAYLIST_BYTES, .download = d};
  char base[HLS_URL_MAX], fingerprint[65], error[128];
  HlsPlaylist playlist = {0};
  int result = -1;
  if (fetch_body(d, context, url, &body, base, NULL) &&
      (!d->strict_stream || stream_layout_matches(d->stream_layout, caption_offset ? 3 : 2,
                                                   data, body.size)) &&
      hls_parse((char *)data, body.size, base, &playlist, error, sizeof(error)) == HLS_OK &&
      playlist.end_list && (!caption_offset || playlist.map_count == 0)) {
    memcpy(data + body.size, base, strlen(base));
#ifdef _WIN32
    if (digest_bytes(data, body.size + strlen(base), fingerprint))
      result = run_asset_playlist(d, path, &playlist, fingerprint,
                                  NULL, true, caption_offset, stage);
#else
    int fd = digest_bytes(data, body.size + strlen(base), fingerprint) ? create_file(path) : -1;
    if (fd >= 0) {
      close(fd);
      result = run_asset_playlist(d, path, &playlist, fingerprint, NULL,
                                  true, caption_offset);
    }
#endif
  }
  hls_playlist_free(&playlist);
  free(data);
  return result;
}

static int run_asset_playlist(Download *d, const char *destination,
                              const HlsPlaylist *provided, const char *identity,
                              uint64_t *output_bytes, bool last_track, int64_t *caption_offset
#ifdef _WIN32
                              , MediaStage *stage
#endif
                              ) {
#ifndef _WIN32
  char original_destination[HLS_PATH_MAX];
  if (!destination || strlen(destination) >= sizeof(original_destination))
    return -1;
  strcpy(original_destination, destination);
#endif
  size_t destination_length = strlen(destination);
  bool mp4 = !provided && destination_length >= 4 &&
             strcasecmp(destination + destination_length - 4, ".mp4") == 0;
  const RequestOptions *r = d->request;
  const char *selection_id = d->site_format_id;
  const char *rendition_extension = provided ? NULL : hls_selection_extension(selection_id);
  MuxerFormat format = rendition_extension && strcmp(rendition_extension, ".mkv") == 0
                           ? MUXER_MATROSKA : MUXER_MP4;
  bool required_remux = mp4 || rendition_extension;
#ifndef _WIN32
  if (rendition_extension &&
      (destination_length < 4 || strcasecmp(destination + destination_length - 4,
                                            rendition_extension) != 0)) {
    queue_manager_set_site_error(d->id, "Choose a filename matching the selected HLS container");
    return -9;
  }
#endif
  HlsRendition chosen_renditions[2] = {0};
  bool selection_pending = !provided && selection_id[0];
  if (selection_pending) {
    char selection_error[128];
    HlsSelection selection;
    HlsResult selection_result = parse_selection(
        selection_id, &selection, selection_error, sizeof(selection_error));
    if (selection_result != HLS_OK) {
      queue_manager_set_site_error(d->id, selection_error);
      return selection_result == HLS_NO_MEMORY ? -1 : -9;
    }
  }
  RequestContext context = {
      .cookie = r && r->cookie[0] ? r->cookie : NULL,
      .referrer = r && r->referrer[0] ? r->referrer : NULL,
      .user_agent = r && r->user_agent[0] ? r->user_agent : NULL,
      .extra_headers = r && r->extra_headers[0] ? r->extra_headers : NULL,
      .auth_user = r && r->auth_user[0] ? r->auth_user : NULL,
      .negotiated_auth = r && r->negotiated_auth,
      .auth_password = r && r->auth_password[0] ? r->auth_password : NULL,
      .sensitive = r && r->browser_context && !r->public_audio_context};
  if (d->strict_stream)
    context = (RequestContext){.sensitive = true, .stream_origin = queue_manager_media_url(d)};
  if (d->requires_browser_context && (!r || !r->browser_context))
    return -5;
  int result = -1;
  bool partial = false;
#ifdef _WIN32
  const char *directory = provided ? destination : "hls";
  char state_path[MEDIA_STAGE_NAME_MAX];
  int n = snprintf(state_path, sizeof(state_path), "%s.hlsstate", directory);
  if (n < 0 || (size_t)n >= sizeof(state_path))
    return -1;
#else
  int output = -1, lock = -1;
  char state_path[HLS_PATH_MAX], directory[HLS_PATH_MAX],
      lock_path[HLS_PATH_MAX];
  int n = snprintf(state_path, sizeof(state_path), "%s.hlsstate", destination);
  if (n < 0 || (size_t)n >= sizeof(state_path))
    return -1;
  n = snprintf(directory, sizeof(directory), "%s.hlsparts", destination);
  if (n < 0 || (size_t)n >= sizeof(directory))
    return -1;
  n = snprintf(lock_path, sizeof(lock_path), "%s/lock", directory);
  if (n < 0 || (size_t)n >= sizeof(lock_path))
    return -1;
  struct stat st;
  if (lstat(state_path, &st) == 0 &&
      (!S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1))
    return -1;
  if (mkdir(directory, 0700) != 0 && errno != EEXIST)
    return -1;
  if (lstat(directory, &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != getuid() || (st.st_mode & 077))
    return -1;
  lock = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (!safe_file(lock) || flock(lock, LOCK_EX | LOCK_NB) != 0) {
    if (lock >= 0)
      close(lock);
    return -1;
  }
  output = open(destination, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (!d->reserved_file || !safe_file(output) || fstat(output, &st) != 0) {
    result = -3;
    goto finish;
  }
  if (st.st_size != 0) {
    struct stat state;
    if (lstat(state_path, &state) != 0 || !S_ISREG(state.st_mode) ||
        state.st_uid != getuid() || state.st_nlink != 1) {
      result = -3;
      goto finish;
    }
  }
#endif
  HlsPlaylist playlist = {0};
  char fingerprint[65] = "", live_url[HLS_URL_MAX] = "", live_identity[65] = "";
  bool parsed = false;
  if (provided) {
    if (!identity || strlen(identity) != 64)
      goto finish;
    playlist = *provided;
    playlist.segments =
        calloc(provided->segment_count, sizeof(*playlist.segments));
    playlist.maps = provided->map_count
                        ? calloc(provided->map_count, sizeof(*playlist.maps))
                        : NULL;
    if (!playlist.segments || (provided->map_count && !playlist.maps)) {
      hls_playlist_free(&playlist);
      goto finish;
    }
    memcpy(playlist.segments, provided->segments,
           provided->segment_count * sizeof(*playlist.segments));
    if (provided->map_count)
      memcpy(playlist.maps, provided->maps,
             provided->map_count * sizeof(*playlist.maps));
    strcpy(fingerprint, identity);
    parsed = true;
  } else {
    unsigned char *data = malloc(HLS_MAX_PLAYLIST_BYTES + 1);
    if (!data)
      goto finish;
    char url[HLS_URL_MAX];
    strcpy(url, queue_manager_media_url(d));
    for (int depth = 0; depth < 5; depth++) {
      HlsBody body = {
          .data = data, .limit = HLS_MAX_PLAYLIST_BYTES, .download = d};
      char effective[HLS_URL_MAX], error[128];
      long http_status = 0;
      if (!fetch_body(d, &context, url, &body, effective, &http_status)) {
        const char *error = manifest_http_error(http_status);
        if (error) {
          queue_manager_set_site_error(d->id, error);
          result = -10;
        }
        break;
      }
      if (d->strict_stream && !stream_layout_matches(d->stream_layout, (unsigned)depth,
                                                       data, body.size)) {
        queue_manager_set_site_error(d->id, "Verified HLS layout changed");
        result = -9;
        break;
      }
      HlsResult parse_result = hls_parse((char *)data, body.size, effective,
                                         &playlist, error, sizeof(error));
      if (parse_result != HLS_OK) {
        if (parse_result != HLS_NO_MEMORY) {
          queue_manager_set_site_error(d->id, error);
          result = -9;
        }
        break;
      }
      if (playlist.is_master) {
        if (selection_pending) {
          HlsResult selected =
              hls_select_variant(&playlist, selection_id, error,
                                 sizeof(error));
          if (selected != HLS_OK) {
            queue_manager_set_site_error(d->id, error);
            result = selected == HLS_NO_MEMORY ? -1 : -9;
            hls_playlist_free(&playlist);
            break;
          }
          if (playlist.selected_audio != SIZE_MAX)
            chosen_renditions[0] = playlist.audio_renditions[playlist.selected_audio];
          if (playlist.selected_subtitle != SIZE_MAX)
            chosen_renditions[1] = playlist.subtitle_renditions[playlist.selected_subtitle];
          selection_pending = false;
        }
        if (depth == 4) {
          queue_manager_set_site_error(d->id,
                                       "HLS playlist nesting limit exceeded");
          result = -9;
        }
        strcpy(url, playlist.selected_url);
        hls_playlist_free(&playlist);
        continue;
      }
      if (selection_pending) {
        queue_manager_set_site_error(
            d->id, "HLS video selection requires a master playlist");
        result = -9;
        break;
      }
      strcpy(live_url, url);
      /* The leaf path binds live checkpoints to the selected media. */
      if (!hash_layout(effective, (HlsByteRange){0}, &(HlsKey){0}, live_identity))
        break;
      /* Manifest body and final base URL identify both the selected layout and
       * relative-resource resolution. Key identity is checked per item on
       * resume.
       */
      EVP_MD_CTX *digest = EVP_MD_CTX_new();
      unsigned char hash[32];
      unsigned int length = 0;
      bool ok =
          digest && EVP_DigestInit_ex(digest, EVP_sha256(), NULL) == 1 &&
          EVP_DigestUpdate(digest, data, body.size) == 1 &&
          EVP_DigestUpdate(digest, effective, strlen(effective) + 1) == 1 &&
          EVP_DigestFinal_ex(digest, hash, &length) == 1 && length == 32;
      EVP_MD_CTX_free(digest);
      if (ok) {
        const char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < 32; i++) {
          fingerprint[i * 2] = digits[hash[i] >> 4];
          fingerprint[i * 2 + 1] = digits[hash[i] & 15];
        }
        fingerprint[64] = '\0';
        parsed = true;
      }
      break;
    }
    free(data);
  }
  if (!parsed) {
    hls_playlist_free(&playlist);
    goto finish;
  }
  size_t count = playlist.map_count + playlist.segment_count;
  HlsSaved *saved = calloc(count, sizeof(*saved));
  if (!saved) {
    hls_playlist_free(&playlist);
    goto finish;
  }
  if (!provided)
    atomic_store(&d->bytes_downloaded, 0);
  // DASH sets one estimate for both tracks before using this segment runner.
  bool estimate_hls = !provided || !output_bytes;
  HlsEstimate estimate = {.prior_bytes = atomic_load(&d->bytes_downloaded)};
  if (estimate_hls) {
    for (size_t i = 0; i < playlist.segment_count; i++)
      estimate.total_duration += playlist.segments[i].duration;
  }
  DownloadManagerConfig config;
  config_get(&config);
  size_t parallel = (size_t)config.max_connections_per_download;
  if (parallel < 1)
    parallel = 1;
  if (parallel > MAX_WORKERS)
    parallel = MAX_WORKERS;
  if (parallel > count)
    parallel = count;
  HlsSegmentQueue queue = {.download = d,
                           .playlist = &playlist,
                           .context = &context,
                           .config = &config,
                           .directory = directory,
#ifdef _WIN32
                           .stage = stage,
#endif
                           .state_path = state_path,
                           .fingerprint = fingerprint,
                           .saved = saved,
                           .estimate = estimate_hls ? &estimate : NULL,
                           .count = count,
                           .parallel = parallel};
  cJSON *state = read_state(&queue);
  cJSON *journal_version = cJSON_GetObjectItemCaseSensitive(state, "version");
  queue.live = !provided && (!playlist.end_list ||
               (cJSON_IsNumber(journal_version) && journal_version->valueint == 2));
  bool all_ok;
  if (queue.live) {
    queue.live_identity = live_identity;
    result = capture_windows(&queue, &playlist, live_url, state, &partial);
    all_ok = result == 0;
    if (all_ok)
      result = -1; /* publication must succeed before returning success */
    saved = queue.saved;
    count = queue.count;
  } else {
    resume_layout(&queue, provided ? queue_manager_media_url(d) : live_url);
    load_state(&queue, state);
    all_ok = download_segments(&queue);
  }
  cJSON_Delete(state);
  char concat[HLS_PATH_MAX];
#ifdef _WIN32
  n = snprintf(concat, sizeof(concat), "%s", provided ? destination : "concat");
#else
  n = snprintf(concat, sizeof(concat), "%s/concat", directory);
#endif
  if (all_ok && !stopped(d) && n >= 0 && (size_t)n < sizeof(concat)) {
    if (last_track && (provided || !r || !r->hls_audio_url[0]))
      atomic_store(&d->finishing, true);
#ifdef _WIN32
    FileIdentity assembled_identity;
    FileHandle assembled = media_asset_reset(stage, concat, 0, &assembled_identity)
        ? media_stage_open_owned(stage, concat, &assembled_identity) : INVALID_FILE_HANDLE;
#else
    FileHandle assembled = create_file(concat);
#endif
    all_ok = assembled != INVALID_FILE_HANDLE;
    uint64_t bytes = 0;
    bool discontinuity = playlist.segment_count > 1 &&
        playlist.segments[0].discontinuity_sequence !=
        playlist.segments[playlist.segment_count - 1].discontinuity_sequence;
    if (all_ok && discontinuity) {
      all_ok = !caption_offset && join_discontinuities(&queue, &playlist, assembled, required_remux, &bytes);
      if (!all_ok && !stopped(d)) {
        queue_manager_set_site_error(d->id, "Could not join HLS discontinuity epochs");
        result = -9;
      }
    }
    size_t previous_map = HLS_NO_MAP;
    for (size_t i = 0; all_ok && !discontinuity && i < playlist.segment_count; i++) {
      HlsSegment *segment = &playlist.segments[i];
      char path[HLS_PATH_MAX];
      if (segment->map_index != HLS_NO_MAP &&
          segment->map_index != previous_map) {
        all_ok = item_path(directory, segment->map_index, path, sizeof(path)) &&
                 append_stream(assembled,
#ifdef _WIN32
                     read_asset(stage, path, &(uint64_t){0}),
#else
                     read_owned_file(path, &(uint64_t){0}),
#endif
                     d, &bytes);
        previous_map = segment->map_index;
      }
      if (all_ok && item_path(directory, playlist.map_count + i, path, sizeof(path))) {
        FILE *input =
#ifdef _WIN32
            read_asset(stage, path, &(uint64_t){0});
#else
            read_owned_file(path, &(uint64_t){0});
#endif
        all_ok = caption_offset ? append_webvtt(assembled, input, d, &bytes, i == 0, caption_offset)
                                : append_stream(assembled, input, d, &bytes);
      } else {
        all_ok = false;
      }

    }
    if (assembled != INVALID_FILE_HANDLE) {
#ifdef _WIN32
      all_ok = all_ok && file_download_flush(assembled);
#else
      all_ok = all_ok && fsync(assembled) == 0;
#endif
      file_close(assembled);
    }
    const char *audio_url = chosen_renditions[0].uri[0] ? chosen_renditions[0].uri :
                           (!provided && r && r->hls_audio_url[0] ? r->hls_audio_url : NULL);
    const char *caption_url = chosen_renditions[1].uri[0] ? chosen_renditions[1].uri : NULL;
    MuxerTrackMetadata metadata[] = {
        {.language = chosen_renditions[0].language, .title = chosen_renditions[0].name,
         .is_default = chosen_renditions[0].is_default},
        {.language = chosen_renditions[1].language, .title = chosen_renditions[1].name,
         .is_default = chosen_renditions[1].is_default, .forced = chosen_renditions[1].forced},
    };
    const MuxerTrackMetadata *renditions = rendition_extension ? metadata : NULL;
#ifdef _WIN32
    bool checksum = !provided && r && r->expected_sha256[0];
    const char *finished = concat;
    const char *audio = NULL;
    char desired[IPC_MAX_PATH_LEN];
    const char *subtitle = NULL;
    if (all_ok && audio_url) {
      audio = "audio.m4a";
      all_ok = required_remux && fetch_companion(d, &context, audio_url, audio, NULL, stage) == 0;
      if (!all_ok && !stopped(d)) {
        queue_manager_set_site_error(d->id, "Could not assemble the audio for the selected MP4");
        result = -9;
      }
    }
    if (all_ok && caption_url) {
      subtitle = "captions";
      all_ok = fetch_companion(d, &context, caption_url, subtitle, &metadata[1].offset_us, stage) == 0;
      if (!all_ok && !stopped(d)) {
        queue_manager_set_site_error(d->id, "Could not assemble the selected HLS subtitles");
        result = -9;
      }
    }
    if (all_ok && !provided) {
      strcpy(desired, destination);
      atomic_store(&d->finishing, true);
      if (rendition_extension &&
          !media_output_path(destination, rendition_extension, desired, sizeof(desired)))
        all_ok = false;
      if (all_ok && (required_remux || (!checksum &&
                  media_output_path(destination, ".mp4", desired, sizeof(desired))))) {
        int remux = media_asset_remux(d, stage, concat, audio, subtitle, NULL,
                                      "remux.mp4", format, renditions);
        if (remux == 0) {
          finished = "remux.mp4";
        } else if (required_remux) {
          all_ok = false;
          if (!stopped(d)) {
            queue_manager_set_site_error(d->id, "Could not remux the selected media as MP4");
            result = -9;
          }
        } else {
          strcpy(desired, destination);
          LOG_WARN("HLS download %u: remux failed (%d); retained native output", d->id, remux);
        }
      }
    }
    if (all_ok && checksum) {
      FILE *input = read_asset(stage, finished, &bytes);
      all_ok = engine_checksum_stream(input, r->expected_sha256, &bytes);
      if (input) fclose(input);
      if (!all_ok) {
        all_ok = false;
        result = -2;
      }
    }
    if (all_ok && !stopped(d)) {
      if (output_bytes)
        *output_bytes = bytes;
      result = provided ? 0 : media_publish_assets(d, stage, finished, desired, NULL, NULL);
      if (result != 0 && !required_remux && finished != concat && !stopped(d)) {
        DbMediaPublication publication;
        if (db_load_media_publication(d->id, &publication) == 0)
          result = media_publish_assets(d, stage, concat, destination, NULL, NULL);
      }
    }
#else
    // MP4 requests publish a completed remux directly into the reserved
    // filename. A failed remux must never leave TS bytes in an MP4 file.
    char remuxed[HLS_PATH_MAX];
    const char *finished = concat;
    char audio_path[HLS_PATH_MAX] = "";
    const char *audio = NULL;
    char subtitle_path[HLS_PATH_MAX] = "";
    const char *subtitle = NULL;
    if (all_ok && audio_url) {
      int length = snprintf(audio_path, sizeof(audio_path), "%s/audio.m4a", directory);
      if (!required_remux || length < 0 || (size_t)length >= sizeof(audio_path)) {
        audio_path[0] = 0;
        all_ok = false;
      } else {
        audio = audio_path;
        all_ok = fetch_companion(d, &context, audio_url, audio_path, NULL) == 0;
      }
      if (!all_ok && !stopped(d)) {
        queue_manager_set_site_error(d->id, "Could not assemble the audio for the selected MP4");
        result = -9;
      }
    }
    if (all_ok && caption_url) {
      int length = snprintf(subtitle_path, sizeof(subtitle_path), "%s/captions", directory);
      if (length < 0 || (size_t)length >= sizeof(subtitle_path)) {
        subtitle_path[0] = 0;
        all_ok = false;
      } else {
        subtitle = subtitle_path;
        all_ok = fetch_companion(d, &context, caption_url, subtitle_path, &metadata[1].offset_us) == 0;
      }
      if (!all_ok && !stopped(d)) {
        queue_manager_set_site_error(d->id, "Could not assemble the selected HLS subtitles");
        result = -9;
      }
    }
    if (all_ok && required_remux) {
      int length = snprintf(remuxed, sizeof(remuxed), "%s/remux.mp4", directory);
      if (length < 0 || (size_t)length >= sizeof(remuxed) ||
          remux_file(d, concat, audio, subtitle, format, renditions, remuxed, &bytes) != 0) {
        all_ok = false;
        if (!stopped(d)) {
          queue_manager_set_site_error(d->id, "Could not remux the selected media as MP4");
          result = -9;
        }
      } else {
        finished = remuxed;
      }
    }
    struct stat current, reserved;
    bool checksum = !provided && r && r->expected_sha256[0];
    char hash[65];
    if (all_ok && checksum) {
      FILE *input = read_owned_file(finished, &bytes);
      all_ok = engine_checksum_stream(input, r->expected_sha256, &bytes);
      if (input) fclose(input);
      if (!all_ok) {
        all_ok = false;
        result = -2;
      }
    }
    all_ok = all_ok && lstat(destination, &current) == 0 &&
             fstat(output, &reserved) == 0 &&
             current.st_dev == reserved.st_dev &&
             current.st_ino == reserved.st_ino;
    if (all_ok && current.st_size != 0) {
      char published_hash[65];
      uint64_t published_size = 0;
      all_ok = digest_file(finished, hash, &bytes) &&
               digest_file(destination, published_hash, &published_size) &&
               published_size == bytes && strcmp(published_hash, hash) == 0;
      if (!all_ok)
        result = -3;
    } else if (all_ok) {
      /* All segments and the assembled output are durable before publication.
       * Renaming within the destination filesystem publishes complete bytes.
       * A restart can verify an already-published file against this assembly.
       */
      all_ok = !stopped(d) && rename(finished, destination) == 0;
    }
    if (all_ok) {
      if (output_bytes)
        *output_bytes = bytes;
      if (provided)
        result = 0;
      else {
        dm_mutex_t *mutex = queue_manager_get_mutex();
        dm_mutex_lock(mutex);
        d->total_size = bytes;
        d->progress = 1.0f;
        db_update_total_size(d->id, bytes);
        dm_mutex_unlock(mutex);
        atomic_store(&d->bytes_downloaded, bytes);
        result = required_remux ? 0 : remux_output(d, directory);
      }
    }
    if (audio_path[0]) {
      unlink(audio_path);
      discard_state(audio_path, false);
    }
    if (subtitle_path[0]) {
      unlink(subtitle_path);
      discard_state(subtitle_path, false);
    }
    if (finished != concat)
      unlink(finished);
    unlink(concat);
#endif
  }
#ifndef _WIN32
  if (result == 0 && !provided) {
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    if (db_update_media_output(d->id, destination, d->total_size) != 0)
      result = -1;
    dm_mutex_unlock(mutex);
  }
  if ((!provided && result == 0) || result == -2 ||
      atomic_load(&d->cancel_requested)) {
    for (size_t i = 0; i < count; i++) {
      char path[HLS_PATH_MAX];
      if (item_path(directory, i, path, sizeof(path)))
        unlink(path);
    }
    unlink(state_path);
  }
#endif
  free(saved);
  hls_playlist_free(&playlist);
finish:
#ifndef _WIN32
  if (output >= 0)
    close(output);
  close(lock);
  if ((!provided && result == 0) || result == -2 ||
      atomic_load(&d->cancel_requested)) {
    hls_discard_state(original_destination);
  }
  if (result == -2)
    unlink(destination);
#endif
  if (result == 0 && partial) {
    queue_manager_set_site_error(d->id, "Partial HLS capture: live window advanced beyond verified segments");
    return ENGINE_PARTIAL_CAPTURE;
  }
  return result;
}

int hls_run_download(Download *d) {
  if (d->strict_stream) {
    CurlStreamBudget budget = curl_stream_budget(queue_manager_media_url(d), &d->cancel_requested);
    const char *extension = hls_selection_extension(d->site_format_id);
    const char *suffix = strrchr(d->dest_path, '.');
    if (!suffix || strcmp(suffix, extension ? extension : ".mp4") != 0 ||
        !hls_stream_layout_matches(&budget, d->site_format_id, d->stream_layout)) {
      queue_manager_set_site_error(d->id, "Verified HLS layout is no longer available");
      return -9;
    }
  }
#ifdef _WIN32
  if (d->requires_browser_context && (!d->request || !d->request->browser_context))
    return -5;
  MediaStage *stage = media_stage_open(d->id, d->dest_path, &d->file_identity);
  if (!stage)
    return -1;
  int result = run_asset_playlist(d, d->dest_path, NULL, NULL, NULL, true, NULL, stage);
  media_close_assets(d, stage, result == ENGINE_PARTIAL_CAPTURE ? 0 : result);
  return result;
#else
  return run_asset_playlist(d, d->dest_path, NULL, NULL, NULL, true, NULL);
#endif
}

#ifdef _WIN32
int hls_run_asset_playlist(Download *d, MediaStage *stage, const char *destination,
#else
int hls_run_asset_playlist(Download *d, const char *destination,
#endif
                           const HlsPlaylist *playlist, const char *fingerprint,
                           uint64_t *bytes, bool last_track) {
  if (!playlist || !playlist->segment_count ||
      playlist->segment_count > HLS_MAX_SEGMENTS ||
      playlist->map_count > HLS_MAX_MAPS || !playlist->segments ||
      (playlist->map_count && !playlist->maps))
    return -1;
  return run_asset_playlist(d, destination, playlist, fingerprint, bytes,
                            last_track, NULL
#ifdef _WIN32
                            , stage
#endif
                            );
}

bool hls_fetch_stream_manifest(CurlStreamBudget *budget, const char *url,
                               unsigned char *buffer, size_t capacity,
                               size_t *length) {
  if (capacity > HLS_MAX_PLAYLIST_BYTES)
    capacity = HLS_MAX_PLAYLIST_BYTES;
  return curl_stream_get(budget, url, 0, 0, buffer, capacity, length);
}

int media_preflight_time_left(const PreflightReader *reader) {
  const CurlStreamBudget *budget = reader->budget;
  if (budget->cancel && atomic_load(budget->cancel))
    return 0;
  int64_t left = budget->deadline_ms - dm_monotonic_ms();
  return left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
}

bool media_preflight_read(const PreflightReader *reader, const char *url,
                           HlsByteRange range, size_t limit, size_t *length) {
  if (!media_preflight_time_left(reader) || !reader->budget->requests_left ||
      !curl_stream_url_allowed(reader->budget->manifest_url, url))
    return false;
  if (limit > reader->budget->bytes_left)
    limit = reader->budget->bytes_left;
  if (!limit || limit > reader->capacity || range.length > limit)
    return false;
  return reader->get(reader->context, reader->budget, url, range.start,
                     range.length, reader->buffer, limit, length) &&
         *length > 0 && *length <= limit && (!range.length || *length == range.length) &&
         media_preflight_time_left(reader);
}

static bool preflight_playlist(const PreflightReader *reader, const char *url,
                               HlsPlaylist *playlist) {
  size_t bytes;
  size_t limit = reader->capacity < HLS_MAX_PLAYLIST_BYTES
                     ? reader->capacity : HLS_MAX_PLAYLIST_BYTES;
  return media_preflight_read(reader, url, (HlsByteRange){0}, limit, &bytes) &&
         hls_parse((const char *)reader->buffer, bytes, url, playlist, NULL, 0) == HLS_OK &&
         !playlist->has_key_declaration && !playlist->has_discontinuity_sequence &&
         digest_bytes(reader->buffer, bytes, playlist->stream_digest);
}

static bool valid_preflight_range(HlsByteRange range) {
  return !range.length || range.length - 1 <= UINT64_MAX - range.start;
}

static bool preflight_layout(const PreflightReader *reader, const HlsPlaylist *playlist) {
  if (playlist->is_master || !playlist->end_list || !playlist->segment_count)
    return false;
  const char *origin = reader->budget->manifest_url;
  for (size_t i = 0; i < playlist->segment_count; i++) {
    const HlsSegment *segment = &playlist->segments[i];
    if (!valid_preflight_range(segment->range) ||
        !curl_stream_url_allowed(origin, segment->url))
      return false;
    if (segment->map_index != HLS_NO_MAP && segment->map_index >= playlist->map_count)
      return false;
  }
  for (size_t i = 0; i < playlist->map_count; i++) {
    const HlsMap *map = &playlist->maps[i];
    if (!valid_preflight_range(map->range) || !curl_stream_url_allowed(origin, map->url))
      return false;
  }
  return true;
}

static bool copy_preflight_file(FILE *input, FILE *output) {
  unsigned char buffer[8192];
  size_t bytes;
  while ((bytes = fread(buffer, 1, sizeof(buffer), input)) > 0)
    if (fwrite(buffer, 1, bytes, output) != bytes)
      return false;
  return !ferror(input);
}

static FILE *stage_preflight_asset(const PreflightReader *reader, const char *url,
                                   HlsByteRange range, FILE *map) {
  size_t bytes;
  if (!media_preflight_read(reader, url, range, reader->capacity, &bytes))
    return NULL;
  FILE *file = file_open_scratch(NULL);
  if (file && (!map || (fseek(map, 0, SEEK_SET) == 0 && copy_preflight_file(map, file))) &&
      fwrite(reader->buffer, 1, bytes, file) == bytes && fseek(file, 0, SEEK_SET) == 0)
    return file;
  if (file)
    fclose(file);
  return NULL;
}

bool media_preflight_mux(const PreflightReader *reader, const MuxerInput *inputs,
                         const MediaSampleRole *roles, size_t count, MuxerFormat format,
                         MediaSample *sample) {
  for (size_t i = 0; i < count; i++)
    if (!inputs[i].file || fseek(inputs[i].file, 0, SEEK_SET) != 0)
      return false;
  FILE *output = file_open_scratch(NULL);
  if (!output)
    return false;
  bool ok = media_mux_sample(inputs, roles, count, output, format, reader->budget->cancel,
                             media_preflight_time_left(reader), sample);
  fclose(output);
  return ok;
}

static bool same_sample_stream(const HlsSampleStream *a, const HlsSampleStream *b) {
  return strcmp(a->codec, b->codec) == 0 && a->profile == b->profile &&
         a->width == b->width && a->height == b->height &&
         a->sample_rate == b->sample_rate && a->channels == b->channels;
}

static bool same_sample_layout(const HlsSample *a, const HlsSample *b) {
  return same_sample_stream(&a->video, &b->video) &&
         same_sample_stream(&a->audio, &b->audio);
}

bool media_preflight_timing(const HlsSample *sample) {
  const HlsSampleStream *video = &sample->video, *audio = &sample->audio;
  /* Segment boundaries and audio priming may differ. */
  return !video->codec[0] || !audio->codec[0] ||
         ((long double)video->first_dts_us - audio->last_dts_us <= 1000000 &&
          (long double)audio->first_dts_us - video->last_dts_us <= 1000000);
}

bool media_caption_timing(const MediaSample *sample, double duration) {
  long double first = sample->av.video.first_dts_us;
  long double end = duration > 0 ? first + duration * 1000000.0L : sample->av.video.last_dts_us;
  return sample->subtitle.codec[0] && sample->subtitle.first_dts_us >= first - 1000000 &&
         sample->subtitle_end_us <= end + 1000000;
}

static bool later_sample(const HlsSample *previous, const HlsSample *current) {
  return same_sample_layout(previous, current) &&
         (!current->video.codec[0] || current->video.first_dts_us > previous->video.last_dts_us) &&
         (!current->audio.codec[0] || current->audio.first_dts_us > previous->audio.last_dts_us);
}

void media_preflight_close(PreflightTrack *track) {
  if (track->first)
    fclose(track->first);
  if (track->last)
    fclose(track->last);
  *track = (PreflightTrack){0};
}

bool media_preflight_track(const PreflightReader *reader,
                           const HlsPlaylist *playlist, MediaSampleRole role,
                           MuxerFormat format, PreflightTrack *track) {
  if (!preflight_layout(reader, playlist))
    return false;

  /* Equivalent map declarations share evidence even across map indexes. */
  size_t canonical[HLS_MAX_MAPS];
  for (size_t i = 0; i < playlist->map_count; i++) {
    const HlsMap *map = &playlist->maps[i];
    canonical[i] = i;
    for (size_t j = 0; j < i; j++) {
      const HlsMap *prior = &playlist->maps[j];
      if (map->range.length == prior->range.length && map->range.start == prior->range.start &&
          strcmp(map->url, prior->url) == 0) {
        canonical[i] = j;
        break;
      }
    }
  }

  FILE *maps[HLS_MAX_MAPS] = {0};
  HlsSample previous = {0};
  bool complete = false;
  for (size_t i = 0; i < playlist->segment_count; i++) {
    const HlsSegment *segment = &playlist->segments[i];
    bool first = i == 0, last = i == playlist->segment_count - 1;
    track->duration += segment->duration;
    FILE *map_file = NULL;
    if (segment->map_index != HLS_NO_MAP) {
      size_t index = canonical[segment->map_index];
      const HlsMap *map = &playlist->maps[index];
      map_file = maps[index];
      if (!map_file) {
        map_file = maps[index] = stage_preflight_asset(reader, map->url, map->range, NULL);
        if (!map_file)
          goto cleanup;
      } else if (!first && !last) {
        continue;
      }
    } else if (!first && !last) {
      continue;
    }

    FILE *file = stage_preflight_asset(reader, segment->url, segment->range, map_file);
    if (!file)
      goto cleanup;
    MuxerInput input = {.file = file};
    MediaSample sample;
    bool ok = media_preflight_mux(reader, &input, &role, 1, format, &sample) &&
              media_preflight_timing(&sample.av) && (first || later_sample(&previous, &sample.av));
    if (ok && first) {
      track->first = file;
      track->first_info = sample.av;
    } else if (ok && last) {
      track->last = file;
    } else {
      fclose(file);
    }
    if (!ok)
      goto cleanup;
    previous = sample.av;
    track->last_video_dts_us = sample.av.video.last_dts_us;
  }
  complete = true;

cleanup:
  for (size_t i = 0; i < playlist->map_count; i++)
    if (maps[i])
      fclose(maps[i]);
  if (!complete)
    media_preflight_close(track);
  return complete;
}

static bool prove_audio_choice(const PreflightReader *reader, const HlsPlaylist *master,
                               const HlsRendition *rendition, const PreflightTrack *video,
                               MuxerFormat format, PreflightTrack *companion,
                               HlsVerifiedChoice *verified) {
  if (!rendition->uri[0]) {
    size_t muxed = 0;
    for (size_t i = 0; i < master->audio_rendition_count; i++) {
      const HlsRendition *other = &master->audio_renditions[i];
      if (!other->uri[0] && strcmp(other->group_id, rendition->group_id) == 0)
        muxed++;
    }
    return muxed == 1 && video->first_info.audio.codec[0];
  }
  /* The runner copies every stream of the primary plus the external audio. */
  if (video->first_info.audio.codec[0])
    return false;
  HlsPlaylist playlist = {0};
  MediaSample sample;
  bool ok = preflight_playlist(reader, rendition->uri, &playlist) &&
            media_preflight_track(reader, &playlist, SAMPLE_AUDIO, format, companion);
  char digest[65];
  memcpy(digest, playlist.stream_digest, sizeof(digest));
  hls_playlist_free(&playlist);
  MuxerInput inputs[] = {{.file = video->first}, {.file = companion->first}};
  const MediaSampleRole roles[] = {SAMPLE_VIDEO, SAMPLE_AUDIO};
  if (ok)
    ok = media_preflight_mux(reader, inputs, roles, 2, format, &sample) &&
         media_preflight_timing(&sample.av);
  if (ok)
    verified->sample = sample.av;
  if (ok && (video->last || companion->last)) {
    if (video->last)
      inputs[0].file = video->last;
    if (companion->last)
      inputs[1].file = companion->last;
    ok = media_preflight_mux(reader, inputs, roles, 2, format, &sample) &&
         media_preflight_timing(&sample.av);
  }
  if (!ok)
    media_preflight_close(companion);
  else
    memcpy(verified->stream_layout + 128, digest, 64);
  return ok;
}

static FILE *stage_preflight_webvtt(const PreflightReader *reader, const char *url,
                                   int64_t *offset, char *digest) {
  HlsPlaylist playlist = {0};
  bool ok = preflight_playlist(reader, url, &playlist) && preflight_layout(reader, &playlist) &&
            !playlist.map_count && playlist.segment_count <= reader->budget->requests_left;
  if (ok)
    memcpy(digest, playlist.stream_digest, 64);
  FILE *file = ok ? file_open_scratch(NULL) : NULL;
  for (size_t i = 0; file && ok && i < playlist.segment_count; i++) {
    const HlsSegment *segment = &playlist.segments[i];
    FILE *part = stage_preflight_asset(reader, segment->url, segment->range, NULL);
    int64_t mapped;
    ok = media_webvtt_header(part, &mapped);
    if (ok && i == 0) {
      *offset = mapped;
      ok = fseek(part, 0, SEEK_SET) == 0;
    } else if (ok) {
      ok = mapped == *offset && fputs("\n\n", file) != EOF;
    }
    if (ok)
      ok = copy_preflight_file(part, file);
    if (part)
      fclose(part);
  }
  hls_playlist_free(&playlist);
  if (!ok && file) {
    fclose(file);
    return NULL;
  }
  return file;
}

static bool prove_caption_choice(const PreflightReader *reader, const HlsRendition *caption,
                                 const PreflightTrack *video, const PreflightTrack *audio,
                                 char *digest) {
  if (!caption->uri[0])
    return false;
  int64_t offset = 0;
  FILE *text = stage_preflight_webvtt(reader, caption->uri, &offset, digest);
  if (!text)
    return false;
  MuxerTrackMetadata metadata = {.language = caption->language, .title = caption->name,
      .is_default = caption->is_default, .forced = caption->forced};
  MuxerInput inputs[3] = {{.file = video->first}};
  MediaSampleRole roles[3] = {audio->first ? SAMPLE_VIDEO : SAMPLE_AV};
  size_t count = 1;
  if (audio->first) {
    roles[count] = SAMPLE_AUDIO;
    inputs[count++] = (MuxerInput){.file = audio->first};
  }
  roles[count] = SAMPLE_SUBTITLE;
  inputs[count++] = (MuxerInput){.file = text, .offset_us = offset, .metadata = &metadata};
  MediaSample sample;
  bool ok = media_preflight_mux(reader, inputs, roles, count, MUXER_MATROSKA, &sample) &&
            media_caption_timing(&sample, video->duration);
  fclose(text);
  return ok;
}

static bool prove_variant(const PreflightReader *reader, HlsPlaylist *master,
                          size_t ordinal, const char *selection, HlsVerifiedChoice *choice) {
  const HlsVariant *variant = &master->variants[ordinal];
  char video_id[HLS_SELECTION_MAX];
  snprintf(video_id, sizeof(video_id), "v%zu.%" PRIu64, ordinal, variant->bandwidth);
  if (hls_select_variant(master, selection ? selection : video_id, NULL, 0) != HLS_OK)
    return false;
  if (selection && (master->selected_audio == SIZE_MAX) != !variant->audio_group[0])
    return false;
  size_t subtitle = master->selected_subtitle;
  MuxerFormat format = subtitle == SIZE_MAX ? MUXER_MP4 : MUXER_MATROSKA;

  HlsPlaylist playlist = {0};
  PreflightTrack video = {0}, companion = {0};
  bool ok = preflight_playlist(reader, master->selected_url, &playlist) &&
            media_preflight_track(reader, &playlist, SAMPLE_AV, format, &video);
  char video_digest[65];
  memcpy(video_digest, playlist.stream_digest, sizeof(video_digest));
  hls_playlist_free(&playlist);
  if (!ok)
    return false;

  HlsVerifiedChoice verified = {.sample = video.first_info, .bandwidth = variant->bandwidth,
                                .duration = video.duration};
  stream_layout_init(verified.stream_layout);
  memcpy(verified.stream_layout, master->stream_digest, 64);
  memcpy(verified.stream_layout + 64, video_digest, 64);
  strcpy(verified.selection, video_id);
  if (variant->audio_group[0]) {
    ok = false;
    size_t exact = master->selected_audio;
    /* Probe a declared default first, then compatible alternatives in order. */
    for (unsigned pass = 0; pass < 2 && !ok; pass++) {
      for (size_t i = 0; i < master->audio_rendition_count && !ok; i++) {
        const HlsRendition *audio = &master->audio_renditions[i];
        if ((exact != SIZE_MAX && exact != i) || audio->is_default != (pass == 0) ||
            strcmp(audio->group_id, variant->audio_group) != 0)
          continue;
        snprintf(verified.selection, sizeof(verified.selection), "v%zu.%" PRIu64 "|a%zu",
                 ordinal, variant->bandwidth, i);
        if (hls_select_variant(master, verified.selection, NULL, 0) != HLS_OK)
          continue;
        verified.sample = video.first_info;
        ok = prove_audio_choice(reader, master, audio, &video, format, &companion,
                                &verified);
        if (ok) {
          strcpy(verified.audio_language, audio->language);
          strcpy(verified.audio_name, audio->name);
        }
      }
    }
  }
  if (ok && subtitle != SIZE_MAX) {
    const HlsRendition *caption = &master->subtitle_renditions[subtitle];
    size_t used = strlen(verified.selection);
    snprintf(verified.selection + used, sizeof(verified.selection) - used, "|s%zu", subtitle);
    ok = prove_caption_choice(reader, caption, &video, &companion, verified.stream_layout + 192);
  }
  media_preflight_close(&companion);
  media_preflight_close(&video);
  if (ok) {
    strcpy(verified.extension, subtitle == SIZE_MAX ? ".mp4" : ".mkv");
    *choice = verified;
  }
  return ok;
}

static bool higher_quality(uint32_t w, uint32_t h, uint64_t bitrate, size_t ordinal,
                           uint32_t best_w, uint32_t best_h, uint64_t best_bitrate,
                           size_t best_ordinal) {
  uint64_t pixels = (uint64_t)w * h, best_pixels = (uint64_t)best_w * best_h;
  if (pixels != best_pixels)
    return pixels > best_pixels;
  if (bitrate != best_bitrate)
    return bitrate > best_bitrate;
  return ordinal < best_ordinal;
}

static bool preflight_master(const PreflightReader *reader, HlsPlaylist *playlist,
                             const char *selection, HlsVerifiedChoice *choice) {
  if (selection && *selection) {
    HlsSelection parsed;
    return parse_selection(selection, &parsed, NULL, 0) == HLS_OK &&
           parsed.has_video &&
           parsed.video_ordinal < playlist->variant_count &&
           prove_variant(reader, playlist, (size_t)parsed.video_ordinal, selection, choice);
  }
  bool tried[HLS_MAX_VARIANTS] = {0};
  size_t best = SIZE_MAX;
  while (reader->budget->requests_left && reader->budget->bytes_left && media_preflight_time_left(reader)) {
    size_t next = SIZE_MAX;
    for (size_t j = 0; j < playlist->variant_count; j++) {
      const HlsVariant *candidate = &playlist->variants[j];
      if (!tried[j] && (next == SIZE_MAX ||
          higher_quality(candidate->width, candidate->height, candidate->bandwidth, j,
                         playlist->variants[next].width, playlist->variants[next].height,
                         playlist->variants[next].bandwidth, next)))
        next = j;
    }
    if (next == SIZE_MAX)
      break;
    tried[next] = true;
    HlsVerifiedChoice candidate;
    if (prove_variant(reader, playlist, next, NULL, &candidate) &&
        (best == SIZE_MAX || higher_quality(candidate.sample.video.width,
                                            candidate.sample.video.height, candidate.bandwidth, next,
                                            choice->sample.video.width, choice->sample.video.height,
                                            choice->bandwidth, best))) {
      *choice = candidate;
      best = next;
    }
  }
  return best != SIZE_MAX;
}

bool hls_preflight_read(CurlStreamBudget *budget, const char *selection,
                        HlsVerifiedChoice *choice, HlsPreflightGet get, void *context) {
  if (!choice)
    return false;
  *choice = (HlsVerifiedChoice){0};
  if (!budget || !budget->manifest_url || !get || !budget->bytes_left ||
      strlen(budget->manifest_url) >= HLS_URL_MAX)
    return false;
  size_t capacity = budget->bytes_left;
  if (capacity > 8 * 1024 * 1024)
    capacity = 8 * 1024 * 1024;
  PreflightReader reader = {.budget = budget, .get = get, .context = context,
                            .buffer = malloc(capacity), .capacity = capacity};
  if (!reader.buffer)
    return false;
  HlsPlaylist playlist = {0};
  HlsVerifiedChoice verified = {0};
  bool ok = preflight_playlist(&reader, budget->manifest_url, &playlist);
  if (ok && playlist.is_master) {
    ok = preflight_master(&reader, &playlist, selection, &verified);
  } else if (ok && (!selection || !*selection)) {
    PreflightTrack track = {0};
    ok = media_preflight_track(&reader, &playlist, SAMPLE_AV, MUXER_MP4, &track);
    if (ok) {
      verified.sample = track.first_info;
      verified.duration = track.duration;
      strcpy(verified.extension, ".mp4");
      stream_layout_init(verified.stream_layout);
      memcpy(verified.stream_layout, playlist.stream_digest, 64);
    }
    media_preflight_close(&track);
  } else {
    ok = false;
  }
  hls_playlist_free(&playlist);
  free(reader.buffer);
  if (!ok || !media_preflight_time_left(&reader))
    return false;
  *choice = verified;
  return true;
}

bool media_preflight_get(void *context, CurlStreamBudget *budget, const char *url,
                                uint64_t start, uint64_t count, unsigned char *buffer,
                                size_t capacity, size_t *length) {
  (void)context;
  return curl_stream_get(budget, url, start, count, buffer, capacity, length);
}

bool hls_stream_layout_matches(CurlStreamBudget *budget, const char *selection,
                               const char *layout) {
  if (strlen(layout) != STREAM_LAYOUT_SIZE - 1)
    return false;
  unsigned char *data = malloc(HLS_MAX_PLAYLIST_BYTES);
  if (!data)
    return false;
  PreflightReader reader = {.budget = budget, .get = media_preflight_get,
                            .buffer = data, .capacity = HLS_MAX_PLAYLIST_BYTES};
  HlsPlaylist root = {0};
  bool ok = preflight_playlist(&reader, budget->manifest_url, &root) &&
            memcmp(layout, root.stream_digest, 64) == 0;
  char observed[STREAM_LAYOUT_SIZE];
  stream_layout_init(observed);
  memcpy(observed, root.stream_digest, 64);
  if (ok && root.is_master) {
    ok = selection && *selection && hls_select_variant(&root, selection, NULL, 0) == HLS_OK;
    if (ok) {
      const char *urls[] = {root.selected_url,
          root.selected_audio == SIZE_MAX ? NULL : root.audio_renditions[root.selected_audio].uri,
          root.selected_subtitle == SIZE_MAX ? NULL : root.subtitle_renditions[root.selected_subtitle].uri};
      for (unsigned i = 0; ok && i < 3; i++) {
        if (!urls[i] || !urls[i][0])
          continue;
        HlsPlaylist leaf = {0};
        ok = preflight_playlist(&reader, urls[i], &leaf) && preflight_layout(&reader, &leaf);
        if (ok)
          memcpy(observed + (i + 1) * 64, leaf.stream_digest, 64);
        hls_playlist_free(&leaf);
      }
    }
  } else if (ok) {
    ok = (!selection || !*selection) && preflight_layout(&reader, &root);
  }
  hls_playlist_free(&root);
  free(data);
  return ok && strcmp(layout, observed) == 0;
}

int hls_fetch_manifest(Download *d, unsigned char *buffer, size_t capacity,
                       size_t *length, char *base, char *fingerprint) {
  if (!buffer || !length || !base || !fingerprint ||
      capacity > HLS_MAX_PLAYLIST_BYTES)
    return -1;
  const RequestOptions *r = d->request;
  RequestContext context = {
      .cookie = r && r->cookie[0] ? r->cookie : NULL,
      .referrer = r && r->referrer[0] ? r->referrer : NULL,
      .user_agent = r && r->user_agent[0] ? r->user_agent : NULL,
      .extra_headers = r && r->extra_headers[0] ? r->extra_headers : NULL,
      .auth_user = r && r->auth_user[0] ? r->auth_user : NULL,
      .negotiated_auth = r && r->negotiated_auth,
      .auth_password = r && r->auth_password[0] ? r->auth_password : NULL,
      .sensitive = r && r->browser_context && !r->public_audio_context};
  if (d->strict_stream)
    context = (RequestContext){.sensitive = true, .stream_origin = queue_manager_media_url(d)};
  if (d->requires_browser_context && (!r || !r->browser_context))
    return -5;
  HlsBody body = {.data = buffer, .limit = capacity, .download = d};
  long http_status = 0;
  if (!fetch_body(d, &context, queue_manager_media_url(d), &body, base, &http_status)) {
    const char *error = manifest_http_error(http_status);
    if (error) {
      queue_manager_set_site_error(d->id, error);
      return -10;
    }
    return -1;
  }
  if (d->strict_stream && !dash_manifest_layout_matches(d->stream_layout, buffer, body.size, base, d->site_format_id)) {
    queue_manager_set_site_error(d->id, "Verified DASH layout changed");
    return -9;
  }
  EVP_MD_CTX *digest = EVP_MD_CTX_new();
  unsigned char hash[32];
  unsigned int hash_size = 0;
  bool ok = digest && EVP_DigestInit_ex(digest, EVP_sha256(), NULL) == 1 &&
            EVP_DigestUpdate(digest, buffer, body.size) == 1 &&
            EVP_DigestUpdate(digest, base, strlen(base) + 1) == 1 &&
            EVP_DigestFinal_ex(digest, hash, &hash_size) == 1 &&
            hash_size == 32;
  EVP_MD_CTX_free(digest);
  if (!ok)
    return -1;
  const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    fingerprint[i * 2] = digits[hash[i] >> 4];
    fingerprint[i * 2 + 1] = digits[hash[i] & 15];
  }
  fingerprint[64] = 0;
  *length = body.size;
  return 0;
}
