// SPDX-License-Identifier: MIT
#include "dash.h"
#include <ctype.h>
#include <curl/curl.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DASH_NS "urn:mpeg:dash:schema:mpd:2011"
typedef struct {
  DashResult result;
  const char *message;
} Parse;
static bool fail(Parse *p, DashResult result, const char *message);
typedef struct {
  bool has_video, has_audio, has_subtitles;
  uint64_t video_ordinal, video_bandwidth, audio_ordinal, subtitle_ordinal;
} DashSelection;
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
static bool parse_selection(Parse *p, const char *text, DashSelection *out) {
  memset(out, 0, sizeof(*out));
  if (!text || !*text)
    return true;
  size_t length = 0;
  while (length < DASH_SELECTION_MAX && text[length])
    length++;
  if (length == DASH_SELECTION_MAX)
    return fail(p, DASH_LIMIT, "DASH selection descriptor is too long");
  size_t position = 0;
  unsigned int previous_kind = 0;
  while (position < length) {
    size_t end = position;
    while (end < length && text[end] != '|')
      end++;
    char kind = text[position++];
    unsigned int rank = kind == 'v' ? 1 : kind == 'a' ? 2 : kind == 's' ? 3 : 0;
    if (!rank || rank <= previous_kind)
      return fail(
          p, DASH_INVALID,
          "DASH selection must use canonical v|a|s order without repeats");
    previous_kind = rank;
    size_t number_end = end;
    if (kind == 'v') {
      size_t dot = position;
      while (dot < end && text[dot] != '.')
        dot++;
      if (dot == end)
        return fail(p, DASH_INVALID, "malformed DASH video selection ID");
      number_end = dot;
    }
    uint64_t ordinal = 0;
    if (!selection_number(text, &position, number_end, &ordinal))
      return fail(p, DASH_INVALID, "malformed DASH selection ordinal");
    if (kind == 'v') {
      position++;
      if (!selection_number(text, &position, end, &out->video_bandwidth) ||
          !out->video_bandwidth)
        return fail(p, DASH_INVALID,
                    "malformed DASH video selection bandwidth");
      out->has_video = true;
      out->video_ordinal = ordinal;
    } else if (kind == 'a') {
      out->has_audio = true;
      out->audio_ordinal = ordinal;
    } else {
      out->has_subtitles = true;
      out->subtitle_ordinal = ordinal;
    }
    if (position != end)
      return fail(p, DASH_INVALID, "malformed DASH selection descriptor");
    if (end < length)
      position = end + 1;
    else
      position = end;
    if (end + 1 == length && text[end] == '|')
      return fail(p, DASH_INVALID, "malformed DASH selection descriptor");
  }
  return true;
}
static bool fail(Parse *p, DashResult result, const char *message) {
  if (p->result == DASH_OK) {
    p->result = result;
    p->message = message;
  }
  return false;
}
static bool named(xmlNode *n, const char *name) {
  return n && n->type == XML_ELEMENT_NODE &&
         !xmlStrcmp(n->name, (const xmlChar *)name) &&
         (!n->ns || !n->ns->href ||
          !xmlStrcmp(n->ns->href, (const xmlChar *)DASH_NS));
}
static xmlNode *child(Parse *p, xmlNode *n, const char *name) {
  xmlNode *found = NULL;
  for (xmlNode *c = n ? n->children : NULL; c; c = c->next)
    if (named(c, name)) {
      if (found) {
        fail(p, DASH_INVALID, "duplicate singleton element");
        return NULL;
      }
      found = c;
    }
  return found;
}
static char *property(xmlNode *n, const char *name) {
  return (char *)xmlGetProp(n, (const xmlChar *)name);
}
static bool uint_value(Parse *p, const char *s, uint64_t *out) {
  if (!s || !*s)
    return fail(p, DASH_INVALID, "missing integer");
  uint64_t v = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9' || v > (UINT64_MAX - (unsigned)(*s - '0')) / 10)
      return fail(p, DASH_INVALID, "invalid or overflowing integer");
    v = v * 10 + (unsigned)(*s - '0');
  }
  *out = v;
  return true;
}
static char *inherited(xmlNode **nodes, size_t count, const char *name) {
  for (size_t i = 0; i < count; i++) {
    char *s = property(nodes[i], name);
    if (s)
      return s;
  }
  return NULL;
}
static bool number(Parse *p, xmlNode **nodes, size_t count, const char *name,
                   uint64_t def, uint64_t *out) {
  char *s = inherited(nodes, count, name);
  *out = def;
  if (!s)
    return true;
  bool ok = uint_value(p, s, out);
  xmlFree(s);
  return ok;
}
static bool duration(Parse *p, xmlNode *n, const char *name, double *out,
                     bool allow_zero) {
  char *s = property(n, name);
  if (!s)
    return true;
  const char *t = s;
  long double seconds = 0;
  int last = 0;
  bool any = false, ok = true;
  if (strncmp(t, "PT", 2))
    ok = false;
  else
    t += 2;
  while (ok && *t) {
    if (!isdigit((unsigned char)*t)) {
      ok = false;
      break;
    }
    long double v = 0;
    while (isdigit((unsigned char)*t)) {
      v = v * 10 + (*t++ - '0');
      if (v > 1e12L) {
        ok = false;
        break;
      }
    }
    bool fraction = false;
    if (*t == '.') {
      fraction = true;
      t++;
      if (!isdigit((unsigned char)*t))
        ok = false;
      long double scale = .1L;
      while (isdigit((unsigned char)*t)) {
        v += (*t++ - '0') * scale;
        scale *= .1L;
      }
    }
    int rank = *t == 'H' ? 1 : *t == 'M' ? 2 : *t == 'S' ? 3 : 0;
    if (!rank || rank <= last || (fraction && rank != 3)) {
      ok = false;
      break;
    }
    seconds += v * (rank == 1 ? 3600 : rank == 2 ? 60 : 1);
    last = rank;
    any = true;
    t++;
  }
  xmlFree(s);
  if (!ok || !any || (seconds == 0 && !allow_zero) || seconds > 1e12L)
    return fail(p, DASH_INVALID,
                "invalid ISO duration (PT hours/minutes/seconds required)");
  *out = (double)seconds;
  return true;
}
static bool resolve(Parse *p, const char *base, const char *ref, char *out) {
  CURLU *u = curl_url();
  char *url = NULL, *scheme = NULL, *user = NULL, *password = NULL;
  bool ok = u && strlen(ref) < DASH_URL_MAX;
  if (ok)
    ok = curl_url_set(u, CURLUPART_URL, base, 0) == CURLUE_OK &&
         curl_url_set(u, CURLUPART_URL, ref, 0) == CURLUE_OK &&
         curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
         (!strcmp(scheme, "http") || !strcmp(scheme, "https"));
  if (ok && (curl_url_get(u, CURLUPART_USER, &user, 0) == CURLUE_OK ||
             curl_url_get(u, CURLUPART_PASSWORD, &password, 0) == CURLUE_OK))
    ok = false;
  if (ok)
    ok = curl_url_set(u, CURLUPART_FRAGMENT, NULL, 0) == CURLUE_OK &&
         curl_url_get(u, CURLUPART_URL, &url, 0) == CURLUE_OK &&
         strlen(url) < DASH_URL_MAX;
  if (ok)
    strcpy(out, url);
  curl_free(url);
  curl_free(scheme);
  curl_free(user);
  curl_free(password);
  curl_url_cleanup(u);
  return ok || fail(p, DASH_INVALID, "invalid or oversized HTTP(S) URL");
}
static bool base_for(Parse *p, xmlNode **levels, const char *base, char *out) {
  if (!resolve(p, base, base, out))
    return false;
  for (size_t i = 0; i < 4; i++) {
    xmlNode *b = child(p, levels[i], "BaseURL");
    if (p->result)
      return false;
    if (!b)
      continue;
    char *s = (char *)xmlNodeGetContent(b);
    if (!s)
      return fail(p, DASH_NO_MEMORY, "base URL allocation failed");
    char *start = s;
    while (isspace((unsigned char)*start))
      start++;
    size_t len = strlen(start);
    while (len && isspace((unsigned char)start[len - 1]))
      start[--len] = 0;
    char next[DASH_URL_MAX];
    bool ok = *start && resolve(p, out, start, next);
    xmlFree(s);
    if (!ok)
      return fail(p, DASH_INVALID, "empty base URL");
    strcpy(out, next);
  }
  return true;
}
static bool append_text(Parse *p, char *out, size_t *length, const char *text,
                        size_t count) {
  if (count >= DASH_URL_MAX - *length)
    return fail(p, DASH_LIMIT, "expanded segment URL too long");
  memcpy(out + *length, text, count);
  *length += count;
  out[*length] = 0;
  return true;
}
static bool expand(Parse *p, const char *pattern, const DashTrack *track,
                   uint64_t num, uint64_t time, char *out) {
  size_t len = 0;
  out[0] = 0;
  while (*pattern) {
    if (*pattern != '$') {
      if (!append_text(p, out, &len, pattern++, 1))
        return false;
      continue;
    }
    pattern++;
    if (*pattern == '$') {
      if (!append_text(p, out, &len, "$", 1))
        return false;
      pattern++;
      continue;
    }
    const char *end = strchr(pattern, '$');
    if (!end)
      return fail(p, DASH_INVALID, "unterminated template identifier");
    size_t n = (size_t)(end - pattern);
    char token[64];
    if (n >= sizeof(token))
      return fail(p, DASH_UNSUPPORTED, "unsupported template identifier");
    memcpy(token, pattern, n);
    token[n] = 0;
    char *fmt = strchr(token, '%');
    int width = 0;
    if (fmt) {
      *fmt++ = 0;
      if (*fmt++ != '0')
        return fail(p, DASH_UNSUPPORTED, "unsupported template numeric format");
      const char *start = fmt;
      while (isdigit((unsigned char)*fmt)) {
        width = width * 10 + (*fmt++ - '0');
        if (width > 20)
          return fail(p, DASH_LIMIT, "numeric padding too large");
      }
      if (fmt == start || strcmp(fmt, "d"))
        return fail(p, DASH_UNSUPPORTED, "unsupported template numeric format");
    }
    char digits[32];
    const char *value = digits;
    uint64_t v;
    if (!strcmp(token, "RepresentationID")) {
      if (fmt || !track->representation_id[0])
        return fail(p, DASH_INVALID, "missing or formatted representation ID");
      value = track->representation_id;
    } else {
      if (!strcmp(token, "Number"))
        v = num;
      else if (!strcmp(token, "Time"))
        v = time;
      else if (!strcmp(token, "Bandwidth"))
        v = track->bandwidth;
      else
        return fail(p, DASH_UNSUPPORTED, "unsupported template identifier");
      int wrote = snprintf(digits, sizeof(digits), "%0*llu", width,
                           (unsigned long long)v);
      if (wrote < 0 || (size_t)wrote >= sizeof(digits))
        return fail(p, DASH_LIMIT, "template formatting overflow");
    }
    if (!append_text(p, out, &len, value, strlen(value)))
      return false;
    pattern = end + 1;
  }
  return true;
}
static bool add_segment(Parse *p, DashTrack *track, uint64_t number,
                        uint64_t time, uint64_t d) {
  if (track->segment_count == DASH_MAX_SEGMENTS)
    return fail(p, DASH_LIMIT, "too many segments");
  DashSegment *s = &track->segments[track->segment_count++];
  s->number = number;
  s->time = time;
  s->duration = d;
  return true;
}
static bool timeline(Parse *p, xmlNode *tl, DashTrack *track, uint64_t start,
                     double seconds) {
  uint64_t time = 0, num = start;
  bool have = false;
  for (xmlNode *s = tl->children; s; s = s->next) {
    if (s->type != XML_ELEMENT_NODE)
      continue;
    if (!named(s, "S"))
      return fail(p, DASH_UNSUPPORTED, "unsupported timeline element");
    xmlNode *one[] = {s};
    uint64_t d = 0, t = 0;
    char *explicit_t = property(s, "t");
    bool ok = number(p, one, 1, "d", 0, &d) && d;
    if (explicit_t) {
      ok = ok && uint_value(p, explicit_t, &t);
      xmlFree(explicit_t);
      if (have && t < time)
        ok = false;
      time = t;
    }
    if (!ok)
      return fail(p, DASH_INVALID, "invalid timeline duration or overlap");
    char *repeat = property(s, "r");
    uint64_t repetitions = 0, count = 1;
    if (repeat && !strcmp(repeat, "-1")) {
      xmlNode *next = s->next;
      while (next && next->type != XML_ELEMENT_NODE)
        next = next->next;
      uint64_t bound = 0;
      if (next) {
        char *nt = property(next, "t");
        ok = nt && uint_value(p, nt, &bound);
        xmlFree(nt);
        if (!ok) {
          xmlFree(repeat);
          return fail(p, DASH_UNSUPPORTED,
                      "negative repeat needs next explicit time");
        }
      } else if (seconds > 0) {
        long double end = (long double)seconds * track->timescale +
                          track->presentation_time_offset;
        if (end >= 0x1p64L) {
          xmlFree(repeat);
          return fail(p, DASH_INVALID, "period timeline overflow");
        }
        bound = (uint64_t)ceill(end);
      } else {
        xmlFree(repeat);
        return fail(p, DASH_UNSUPPORTED, "unbounded negative repeat");
      }
      if (bound <= time) {
        xmlFree(repeat);
        return fail(p, DASH_INVALID, "invalid repeat boundary");
      }
      count = (bound - time) / d + ((bound - time) % d != 0);
      if (next && (bound - time) % d) {
        xmlFree(repeat);
        return fail(p, DASH_INVALID, "timeline repeat overlaps next entry");
      }
    } else if (repeat) {
      ok = uint_value(p, repeat, &repetitions);
      if (!ok || repetitions == UINT64_MAX) {
        xmlFree(repeat);
        return fail(p, DASH_INVALID, "repeat overflow");
      }
      count = repetitions + 1;
    }
    xmlFree(repeat);
    if (count > DASH_MAX_SEGMENTS - track->segment_count)
      return fail(p, DASH_LIMIT, "too many timeline segments");
    for (uint64_t j = 0; j < count; j++) {
      if (time > UINT64_MAX - d || num > UINT64_MAX - j)
        return fail(p, DASH_INVALID, "segment timeline overflow");
      if (!add_segment(p, track, num + j, time, d))
        return false;
      time += d;
    }
    if (num >
        UINT64_MAX -
            count) { /* Last number may be UINT64_MAX, but cannot advance. */
      xmlNode *next = s->next;
      while (next && next->type != XML_ELEMENT_NODE)
        next = next->next;
      if (next)
        return fail(p, DASH_INVALID, "segment number overflow");
    } else
      num += count;
    have = true;
  }
  return track->segment_count > 0 || fail(p, DASH_INVALID, "empty timeline");
}
static bool dash_byte_range(Parse *p, const char *text, uint64_t *start, uint64_t *length) {
  if (!text)
    return true;
  const char *separator = strchr(text, '-');
  char first[21];
  if (!separator || separator == text || (size_t)(separator - text) >= sizeof(first))
    return false;
  size_t digits = (size_t)(separator - text);
  memcpy(first, text, digits);
  first[digits] = 0;
  uint64_t end;
  if (!uint_value(p, first, start) || !uint_value(p, separator + 1, &end) ||
      end < *start || end >= INT64_MAX)
    return false;
  *length = end - *start + 1;
  return true;
}

/* A self-contained SegmentBase representation can be acquired as one
 * resource. Its initialization and index stay at their original offsets. */
static bool fill_segment_base(Parse *p, xmlNode **nodes, size_t count,
                              const char *url, const char *manifest_url,
                              DashTrack *track) {
  if (strcmp(url, manifest_url) == 0)
    return fail(p, DASH_UNSUPPORTED, "SegmentBase requires a media BaseURL");
  xmlNode *initialization = NULL;
  for (size_t i = 0; i < count; ++i) {
    if (child(p, nodes[i], "RepresentationIndex"))
      return fail(p, DASH_UNSUPPORTED, "separate DASH index unsupported");
    if (!initialization)
      initialization = child(p, nodes[i], "Initialization");
  }
  if (p->result)
    return false;
  char *initial_url = initialization ? property(initialization, "sourceURL") : NULL;
  char *initial_range = initialization ? property(initialization, "range") : NULL;
  char *index = inherited(nodes, count, "indexRange");
  char resolved[DASH_URL_MAX];
  uint64_t start, length;
  bool valid = dash_byte_range(p, index, &start, &length) &&
               dash_byte_range(p, initial_range, &start, &length);
  bool same = !initial_url ||
              (resolve(p, url, initial_url, resolved) && strcmp(resolved, url) == 0);
  xmlFree(initial_url);
  xmlFree(initial_range);
  xmlFree(index);
  if (!valid)
    return fail(p, DASH_INVALID, "invalid SegmentBase byte range");
  if (!same)
    return fail(p, DASH_UNSUPPORTED, "separate SegmentBase initialization unsupported");
  track->segments = calloc(1, sizeof(*track->segments));
  if (!track->segments)
    return fail(p, DASH_NO_MEMORY, "segment allocation failed");
  strcpy(track->segments[0].url, url);
  track->segments[0].number = 1;
  track->segment_count = 1;
  track->present = true;
  return true;
}

static bool fill_track(Parse *p, xmlNode **levels, const char *base,
                       double seconds, DashTrack *track) {
  char resolved[DASH_URL_MAX];
  if (!base_for(p, levels, base, resolved))
    return false;
  xmlNode *schemes[3][4] = {{0}};
  size_t counts[3] = {0};
  enum { TEMPLATE, LIST, BASE };
  int selected = -1;
  for (int i = 3; i >= 0; i--) {
    if (child(p, levels[i], "ContentProtection"))
      return fail(p, DASH_UNSUPPORTED, "DRM/content protection unsupported");
    xmlNode *at_level[] = {child(p, levels[i], "SegmentTemplate"),
                          child(p, levels[i], "SegmentList"),
                          child(p, levels[i], "SegmentBase")};
    if (p->result)
      return false;
    int scheme = -1;
    for (int j = TEMPLATE; j <= BASE; ++j) {
      if (!at_level[j])
        continue;
      if (scheme >= 0)
        return fail(p, DASH_INVALID, "conflicting segment schemes");
      scheme = j;
      schemes[j][counts[j]++] = at_level[j];
    }
    if (selected < 0)
      selected = scheme;
  }
  if (selected < 0)
    return fail(p, DASH_UNSUPPORTED, "no supported segment scheme");
  xmlNode **nodes = schemes[selected];
  size_t count = counts[selected];
  track->uses_template = selected == TEMPLATE;
  if (selected != BASE) {
    for (size_t i = 0; i < count; i++) {
      track->external_index |= xmlHasProp(nodes[i], (const xmlChar *)"index") != NULL ||
                               xmlHasProp(nodes[i], (const xmlChar *)"indexRange") != NULL;
      for (xmlNode *node = nodes[i]->children; node; node = node->next)
        track->external_index |= named(node, "RepresentationIndex");
    }
  }
  char *delta = inherited(nodes, count, "eptDelta");
  bool shifted = delta && strcmp(delta, "0");
  xmlFree(delta);
  if (shifted)
    return fail(p, DASH_UNSUPPORTED, "nonzero eptDelta unsupported");
  if (!number(p, nodes, count, "timescale", 1, &track->timescale) ||
      !track->timescale ||
      !number(p, nodes, count, "presentationTimeOffset", 0,
              &track->presentation_time_offset))
    return fail(p, DASH_INVALID, "invalid timescale");
  if (selected == BASE)
    return fill_segment_base(p, nodes, count, resolved, base, track);
  for (size_t i = 0; i < count; ++i)
    track->numbered |= xmlHasProp(nodes[i], (const xmlChar *)"startNumber") != NULL;
  uint64_t start = 1, d = 0;
  if (!number(p, nodes, count, "startNumber", 1, &start) ||
      !number(p, nodes, count, "duration", 0, &d))
    return false;
  track->segments = calloc(DASH_MAX_SEGMENTS, sizeof(*track->segments));
  if (!track->segments)
    return fail(p, DASH_NO_MEMORY, "segment allocation failed");
  xmlNode *tl = NULL, *init = NULL, *urls = NULL;
  for (size_t i = 0; i < count; i++) {
    if (!tl)
      tl = child(p, nodes[i], "SegmentTimeline");
    if (!init)
      init = child(p, nodes[i], "Initialization");
    if (!urls)
      for (xmlNode *c = nodes[i]->children; c; c = c->next)
        if (named(c, "SegmentURL")) {
          urls = nodes[i];
          break;
        }
  }
  if (p->result)
    return false;
  track->uses_timeline = tl != NULL;
  if (tl && !timeline(p, tl, track, start, seconds))
    return false;
  if (selected == LIST) {
    if (!urls)
      return fail(p, DASH_INVALID, "empty segment list");
    if (init) {
      char *range = property(init, "range"),
           *source = property(init, "sourceURL");
      bool ok = (source || range) &&
                dash_byte_range(p, range, &track->initialization_start,
                                &track->initialization_length) &&
                resolve(p, resolved, source ? source : resolved, track->initialization_url);
      xmlFree(range);
      xmlFree(source);
      if (!ok)
        return fail(p, DASH_INVALID, "invalid initialization URL or byte range");
    }
    size_t index = 0;
    for (xmlNode *c = urls->children; c; c = c->next)
      if (named(c, "SegmentURL")) {
        char *irange = property(c, "indexRange"), *idx = property(c, "index");
        bool indexed = irange || idx;
        xmlFree(irange);
        xmlFree(idx);
        if (indexed)
          return fail(p, DASH_UNSUPPORTED, "segment indexes unsupported");
        if (!tl) {
          if (start > UINT64_MAX - index || (d && index > UINT64_MAX / d))
            return fail(p, DASH_INVALID, "segment list overflow");
          if (!add_segment(p, track, start + index, d * index, d))
            return false;
        }
        if (index >= track->segment_count)
          return fail(p, DASH_INVALID, "segment list/timeline count mismatch");
        DashSegment *segment = &track->segments[index];
        char *range = property(c, "mediaRange"), *media = property(c, "media");
        bool ok = (media || range) &&
                  dash_byte_range(p, range, &segment->range_start, &segment->range_length) &&
                  resolve(p, resolved, media ? media : resolved, segment->url);
        xmlFree(range);
        xmlFree(media);
        if (!ok)
          return fail(p, DASH_INVALID, "invalid segment URL or byte range");
        index++;
      }
    if (index != track->segment_count)
      return fail(p, DASH_INVALID, "segment list/timeline count mismatch");
  } else {
    char *media = inherited(nodes, count, "media"),
         *initial = inherited(nodes, count, "initialization");
    if (!media) {
      xmlFree(initial);
      return fail(p, DASH_INVALID, "missing media template");
    }
    bool ok = true;
    if (!tl) {
      long double ticks = (long double)seconds * track->timescale;
      if (!d || seconds <= 0)
        ok = fail(
            p, DASH_INVALID,
            "duration template requires finite period and positive duration");
      else if (ticks >= 0x1p64L)
        ok = fail(p, DASH_INVALID, "period duration overflow");
      else {
        uint64_t total = (uint64_t)ceill(ticks / d);
        if (total > DASH_MAX_SEGMENTS)
          ok = fail(p, DASH_LIMIT, "too many segments");
        for (uint64_t i = 0; ok && i < total; i++) {
          if (start > UINT64_MAX - i ||
              (d && i > (UINT64_MAX - track->presentation_time_offset) / d))
            ok = fail(p, DASH_INVALID, "segment number/time overflow");
          else
            ok = add_segment(p, track, start + i,
                             track->presentation_time_offset + d * i, d);
        }
      }
    }
    char expanded[DASH_URL_MAX];
    if (ok && initial)
      ok = expand(p, initial, track, start, 0, expanded) &&
           resolve(p, resolved, expanded, track->initialization_url);
    for (size_t i = 0; ok && i < track->segment_count; i++)
      ok = expand(p, media, track, track->segments[i].number,
                  track->segments[i].time, expanded) &&
           resolve(p, resolved, expanded, track->segments[i].url);
    xmlFree(media);
    xmlFree(initial);
    if (!ok)
      return false;
  }
  track->present = true;
  return true;
}
static bool validate_tree(Parse *p, xmlNode *n, unsigned depth, size_t *count) {
  if (depth > 32)
    return fail(p, DASH_LIMIT, "XML nesting too deep");
  for (; n; n = n->next) {
    if (++*count > 32768)
      return fail(p, DASH_LIMIT, "too many XML nodes");
    if (n->type == XML_ENTITY_REF_NODE || n->type == XML_DTD_NODE)
      return fail(p, DASH_UNSUPPORTED, "XML entities/DTD unsupported");
    if (n->type == XML_ELEMENT_NODE)
      for (xmlAttr *a = n->properties; a; a = a->next)
        if (a->ns && a->ns->href &&
            (!xmlStrcmp(a->ns->href,
                        (xmlChar *)"http://www.w3.org/1999/xlink") ||
             (!xmlStrcmp(a->ns->href,
                         (xmlChar *)"http://www.w3.org/XML/1998/namespace") &&
              !xmlStrcmp(a->name, (xmlChar *)"base"))))
          return fail(p, DASH_UNSUPPORTED,
                      "external links/xml:base unsupported");
    if (n->children && !validate_tree(p, n->children, depth + 1, count))
      return false;
  }
  return true;
}
static bool catalog_string(Parse *p, xmlNode **nodes, size_t count,
                           const char *name, char *out, size_t capacity) {
  char *value = inherited(nodes, count, name);
  if (!value) {
    out[0] = 0;
    return true;
  }
  size_t length = strlen(value);
  bool ok = length < capacity;
  if (ok)
    memcpy(out, value, length + 1);
  xmlFree(value);
  return ok || fail(p, DASH_LIMIT, "DASH catalog metadata value is too long");
}
static bool catalog_entry(Parse *p, xmlNode *set, xmlNode *rep,
                          size_t adaptation_ordinal,
                          size_t representation_ordinal,
                          DashRepresentation *entry) {
  xmlNode *nodes[] = {rep, set};
  char *bandwidth = property(rep, "bandwidth");
  bool ok = uint_value(p, bandwidth, &entry->bandwidth) && entry->bandwidth;
  xmlFree(bandwidth);
  if (!ok)
    return fail(p, DASH_INVALID, "invalid representation bandwidth");
  char *id = property(rep, "id");
  if (id) {
    size_t length = strlen(id);
    ok = length < sizeof(entry->representation_id);
    if (ok)
      memcpy(entry->representation_id, id, length + 1);
    xmlFree(id);
    if (!ok)
      return fail(p, DASH_LIMIT, "representation ID too long");
  }
  entry->adaptation_ordinal = adaptation_ordinal;
  entry->representation_ordinal = representation_ordinal;
  for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
    for (xmlNode *role = nodes[i]->children; role; role = role->next) {
      if (!named(role, "Role"))
        continue;
      char *scheme = property(role, "schemeIdUri"), *value = property(role, "value");
      if (scheme && !strcmp(scheme, "urn:mpeg:dash:role:2011") && value &&
          (!strcmp(value, "main") || !strcmp(value, "default")))
        entry->main_audio = true;
      xmlFree(scheme);
      xmlFree(value);
    }
  }
  return catalog_string(p, nodes, 2, "codecs", entry->codecs,
                        sizeof(entry->codecs)) &&
         catalog_string(p, nodes, 2, "lang", entry->language,
                        sizeof(entry->language)) &&
         catalog_string(p, nodes, 2, "mimeType", entry->mime_type,
                        sizeof(entry->mime_type)) &&
         number(p, nodes, 2, "width", 0, &entry->width) &&
         number(p, nodes, 2, "height", 0, &entry->height);
}
bool dash_subtitle_supported(const DashRepresentation *entry) {
  return strcmp(entry->mime_type, "text/vtt") == 0 ||
         strcmp(entry->mime_type, "application/x-srt") == 0 ||
         strcmp(entry->mime_type, "text/srt") == 0;
}

void dash_manifest_free(DashManifest *m) {
  if (!m)
    return;
  if (m->next_period) {
    dash_manifest_free(m->next_period);
    free(m->next_period);
  }
  free(m->video.segments);
  free(m->audio.segments);
  free(m->subtitle.segments);
  memset(m, 0, sizeof(*m));
}
static bool parse_period(Parse *p, xmlNode *root, xmlNode *period, const char *base,
                         DashSelection requested, bool catalog_only, DashManifest *m) {
  xmlNode *chosen_video = NULL, *chosen_audio = NULL, *video_set = NULL,
          *audio_set = NULL, *chosen_subtitle = NULL, *subtitle_set = NULL;
  size_t chosen_video_ordinal = SIZE_MAX, chosen_audio_ordinal = SIZE_MAX;
  bool video_ordinal_found = false, audio_ordinal_found = false;
  size_t adaptation_ordinal = 0;
  for (xmlNode *set = period->children; set; set = set->next)
    if (named(set, "AdaptationSet")) {
      size_t representation_ordinal = 0;
      for (xmlNode *rep = set->children; rep; rep = rep->next)
        if (named(rep, "Representation")) {
          xmlNode *anc[] = {rep, set};
          char *kind = inherited(anc, 2, "contentType"),
               *mime = inherited(anc, 2, "mimeType");
          bool video = kind ? !strcmp(kind, "video")
                            : mime && !strncmp(mime, "video/", 6);
          bool audio = kind ? !strcmp(kind, "audio")
                            : mime && !strncmp(mime, "audio/", 6);
          bool text =
              kind ? !strcmp(kind, "text")
                   : mime && (!strncmp(mime, "text/", 5) ||
                              !strcmp(mime, "application/ttml+xml") ||
                              !strcmp(mime, "application/x-srt"));
          xmlFree(kind);
          xmlFree(mime);
          DashRepresentation *entry = NULL;
          size_t ordinal = 0;
          if (video) {
            if (m->video_catalog_count == DASH_MAX_VIDEO_REPRESENTATIONS) {
              fail(p, DASH_LIMIT, "DASH video catalog limit exceeded");
              return false;
            }
            ordinal = m->video_catalog_count;
            entry = &m->video_catalog[ordinal];
          } else if (audio) {
            if (m->audio_catalog_count == DASH_MAX_AUDIO_REPRESENTATIONS) {
              fail(p, DASH_LIMIT, "DASH audio catalog limit exceeded");
              return false;
            }
            ordinal = m->audio_catalog_count;
            entry = &m->audio_catalog[ordinal];
          } else if (text) {
            if (m->text_catalog_count == DASH_MAX_TEXT_REPRESENTATIONS) {
              fail(p, DASH_LIMIT, "DASH text catalog limit exceeded");
              return false;
            }
            ordinal = m->text_catalog_count;
            entry = &m->text_catalog[ordinal];
          }
          if (entry) {
            if (!catalog_entry(p, set, rep, adaptation_ordinal,
                               representation_ordinal, entry))
              return false;
            if (video) {
              m->video_catalog_count++;
              if (requested.has_video) {
                if (requested.video_ordinal == ordinal) {
                  video_ordinal_found = true;
                  if (requested.video_bandwidth == entry->bandwidth) {
                    chosen_video = rep;
                    video_set = set;
                    chosen_video_ordinal = ordinal;
                  }
                }
              } else if (!chosen_video ||
                         entry->bandwidth >
                             m->video_catalog[chosen_video_ordinal].bandwidth) {
                chosen_video = rep;
                video_set = set;
                chosen_video_ordinal = ordinal;
              }
            } else if (audio) {
              m->audio_catalog_count++;
              if (requested.has_audio) {
                if (requested.audio_ordinal == ordinal) {
                  audio_ordinal_found = true;
                  chosen_audio = rep;
                  audio_set = set;
                  chosen_audio_ordinal = ordinal;
                }
              } else if (!chosen_audio ||
                         entry->bandwidth >
                             m->audio_catalog[chosen_audio_ordinal].bandwidth) {
                chosen_audio = rep;
                audio_set = set;
                chosen_audio_ordinal = ordinal;
              }
            } else {
              m->text_catalog_count++;
              if (requested.has_subtitles && requested.subtitle_ordinal == ordinal &&
                  dash_subtitle_supported(entry)) {
                chosen_subtitle = rep;
                subtitle_set = set;
              }
            }
          }
          representation_ordinal++;
        }
      adaptation_ordinal++;
    }
  if (catalog_only)
    return true;
  if (requested.has_video && !video_ordinal_found) {
    fail(p, DASH_INVALID, "unknown DASH video selection ID");
    return false;
  }
  if (requested.has_video && !chosen_video) {
    fail(p, DASH_INVALID,
         "DASH video selection bandwidth is stale or incorrect");
    return false;
  }
  if (requested.has_audio && !audio_ordinal_found) {
    fail(p, DASH_INVALID, "unknown DASH audio selection ID");
    return false;
  }
  if (!chosen_video && !chosen_audio) {
    fail(p, DASH_UNSUPPORTED, "no audio/video representation");
    return false;
  }
  if (requested.has_subtitles && !chosen_subtitle) {
    fail(p, DASH_UNSUPPORTED, "DASH subtitle format or selection unsupported");
    return false;
  }
  xmlNode *chosen[] = {chosen_video, chosen_audio, chosen_subtitle},
          *sets[] = {video_set, audio_set, subtitle_set};
  DashTrack *tracks[] = {&m->video, &m->audio, &m->subtitle};
  DashRepresentation *catalogs[] = {m->video_catalog, m->audio_catalog, m->text_catalog};
  size_t ordinals[] = {chosen_video_ordinal, chosen_audio_ordinal, requested.subtitle_ordinal};
  for (size_t i = 0; i < sizeof(tracks) / sizeof(*tracks); i++)
    if (chosen[i]) {
      DashRepresentation *entry = &catalogs[i][ordinals[i]];
      tracks[i]->bandwidth = entry->bandwidth;
      tracks[i]->catalog_ordinal = ordinals[i];
      tracks[i]->adaptation_ordinal = entry->adaptation_ordinal;
      tracks[i]->representation_ordinal = entry->representation_ordinal;
      strcpy(tracks[i]->representation_id, entry->representation_id);
      xmlNode *levels[] = {root, period, sets[i], chosen[i]};
      if (!fill_track(p, levels, base, m->duration, tracks[i]))
        return false;
    }
  if (m->subtitle.present && (m->subtitle.initialization_url[0] || m->subtitle.segment_count != 1)) {
    fail(p, DASH_UNSUPPORTED, "DASH subtitle selection requires one standalone text resource");
    return false;
  }
  char video_id[40] = "", audio_id[24] = "", subtitle_id[24] = "";
  if (m->video.present) {
    int count = snprintf(video_id, sizeof(video_id), "v%llu.%llu",
                         (unsigned long long)m->video.catalog_ordinal,
                         (unsigned long long)m->video.bandwidth);
    if (count < 0 || (size_t)count >= sizeof(video_id)) {
      fail(p, DASH_LIMIT, "canonical DASH video selection is too long");
      return false;
    }
  }
  if (m->audio.present) {
    int count = snprintf(audio_id, sizeof(audio_id), "a%llu",
                         (unsigned long long)m->audio.catalog_ordinal);
    if (count < 0 || (size_t)count >= sizeof(audio_id)) {
      fail(p, DASH_LIMIT, "canonical DASH audio selection is too long");
      return false;
    }
  }
  if (m->subtitle.present)
    snprintf(subtitle_id, sizeof(subtitle_id), "|s%zu", m->subtitle.catalog_ordinal);
  int selection_length = snprintf(m->selection, sizeof(m->selection), "%s%s%s%s",
                                  video_id,
                                  m->video.present && m->audio.present ? "|" : "",
                                  audio_id, subtitle_id);
  if (selection_length < 0 ||
      (size_t)selection_length >= sizeof(m->selection)) {
    fail(p, DASH_LIMIT, "canonical DASH selection is too long");
    return false;
  }
  return true;
}

static DashResult parse_manifest(const char *text, size_t length,
                                 const char *base, const char *selection,
                                 bool catalog_only, DashManifest *out,
                                 char *error, size_t error_size) {
  Parse p = {DASH_OK, NULL};
  DashSelection requested = {0};
  DashManifest m = {0};
  xmlDoc *doc = NULL;
  if (out)
    memset(out, 0, sizeof(*out));
  if (error && error_size)
    error[0] = 0;
  if (!out || !text || !base || !length || memchr(text, 0, length)) {
    fail(&p, DASH_INVALID, "invalid parser arguments or embedded NUL");
    goto done;
  }
  if (!parse_selection(&p, selection, &requested))
    goto done;
  if (length > DASH_MAX_MANIFEST_BYTES) {
    fail(&p, DASH_LIMIT, "manifest too large");
    goto done;
  }
  /* UTF-8 is forced: ASCII DTD delimiters cannot hide in UTF-16/32. No DTDLOAD,
   * NOENT, RECOVER, XINCLUDE or HUGE; default libxml limits remain in effect.
   */
  for (size_t i = 0; i + 9 <= length; i++)
    if (!memcmp(text + i, "<!DOCTYPE", 9) ||
        !memcmp(text + i, "<!ENTITY ", 9)) {
      fail(&p, DASH_UNSUPPORTED, "XML entities/DTD unsupported");
      goto done;
    }
  int options = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING;
#if LIBXML_VERSION >= 21300
  options |= XML_PARSE_NO_XXE;
#endif
  doc = xmlReadMemory(text, (int)length, NULL, "UTF-8", options);
  if (!doc) {
    fail(&p, DASH_INVALID, "malformed UTF-8 XML");
    goto done;
  }
  size_t count = 0;
  if (doc->intSubset || doc->extSubset ||
      !validate_tree(&p, doc->children, 0, &count)) {
    fail(&p, DASH_UNSUPPORTED, "XML DTD unsupported");
    goto done;
  }
  xmlNode *root = xmlDocGetRootElement(doc);
  if (!named(root, "MPD")) {
    fail(&p, DASH_INVALID, "expected DASH MPD root");
    goto done;
  }
  char *type = property(root, "type");
  m.dynamic = type && strcmp(type, "dynamic") == 0;
  bool known_type = !type || m.dynamic || strcmp(type, "static") == 0;
  xmlFree(type);
  if (!known_type) {
    fail(&p, DASH_UNSUPPORTED, "unknown MPD type");
    goto done;
  }
  double presentation = 0;
  m.minimum_update_period = 5;
  if (!duration(&p, root, "minimumUpdatePeriod", &m.minimum_update_period, true) ||
      !duration(&p, root, "mediaPresentationDuration", &presentation, false))
    goto done;
  DashManifest *current = &m;
  size_t periods = 0, segments = 0;
  double start = 0;
  for (xmlNode *period = root->children; period; period = period->next) {
    if (!named(period, "Period"))
      continue;
    if (++periods > 64) {
      fail(&p, DASH_LIMIT, "too many DASH periods");
      goto done;
    }
    double explicit_start = start;
    if (!duration(&p, period, "start", &explicit_start, true))
      goto done;
    if (periods > 1 && fabs(explicit_start - start) > 0.000001) {
      fail(&p, DASH_UNSUPPORTED, "noncontiguous DASH periods");
      goto done;
    }
    current->period_start = explicit_start;
    current->dynamic = m.dynamic;
    xmlNode *next = period->next;
    while (next && !named(next, "Period"))
      next = next->next;
    double end = next ? 0 : presentation;
    if (next && !duration(&p, next, "start", &end, true))
      goto done;
    current->duration = end > explicit_start ? end - explicit_start : 0;
    if (!duration(&p, period, "duration", &current->duration, false) ||
        !parse_period(&p, root, period, base, requested, catalog_only, current))
      goto done;
    if (m.dynamic && !catalog_only &&
        ((current->video.present && !current->video.numbered && !current->video.segments[0].duration) ||
         (current->audio.present && !current->audio.numbered && !current->audio.segments[0].duration))) {
      fail(&p, DASH_UNSUPPORTED, "dynamic MPD requires explicit numbering or segment timing");
      goto done;
    }
    segments += current->video.segment_count + current->audio.segment_count +
                current->subtitle.segment_count;
    if (segments > 3 * DASH_MAX_SEGMENTS) {
      fail(&p, DASH_LIMIT, "too many segments across DASH periods");
      goto done;
    }
    if (!next)
      break;
    if (current->duration <= 0) {
      fail(&p, DASH_UNSUPPORTED, "unknown DASH period transition time");
      goto done;
    }
    start = explicit_start + current->duration;
    current->next_period = calloc(1, sizeof(*current));
    if (!(current = current->next_period)) {
      fail(&p, DASH_NO_MEMORY, "period allocation failed");
      goto done;
    }
  }
  if (!periods)
    fail(&p, DASH_INVALID, "missing period");

done:
  xmlFreeDoc(doc);
  if (p.result == DASH_OK)
    *out = m;
  else
    dash_manifest_free(&m);
  if (p.result != DASH_OK && error && error_size) {
    const char *s = p.message ? p.message : "parse failed";
    size_t n = strlen(s);
    if (n >= error_size)
      n = error_size - 1;
    memcpy(error, s, n);
    error[n] = 0;
  }
  return p.result;
}

DashResult dash_parse_selected(const char *text, size_t length, const char *base,
                               const char *selection, DashManifest *out,
                               char *error, size_t error_size) {
  return parse_manifest(text, length, base, selection, false, out, error, error_size);
}

DashResult dash_parse(const char *text, size_t length, const char *base,
                      DashManifest *out, char *error, size_t error_size) {
  return dash_parse_selected(text, length, base, NULL, out, error, error_size);
}

/* DASH shares the HLS whole-file asset pool, hashed resume state, validator
 * checks and ordered assembly; only manifest interpretation and final mux
 * differ. */
#include "../core/queue_manager.h"
#include "../persistence/db.h"
#include "media_remux.h"
#include "../platform/curl_stream.h"
#include "../platform/thread.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "finalize.h"
#include "engine_runner.h"
#include <inttypes.h>
#include "hls.h"
#include <openssl/evp.h>
#ifdef _WIN32
#include "media_assets.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/file.h>
#endif
static bool dash_stopped(Download *d) {
  return atomic_load(&d->cancel_requested) || atomic_load(&d->pause_requested);
}
#ifndef _WIN32
static bool owned_file(int fd) {
  struct stat st;
  return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
         st.st_uid == getuid() && st.st_nlink == 1;
}
static bool dash_path(const char *base, const char *suffix, char *out,
                      size_t capacity) {
  int n = snprintf(out, capacity, "%s%s", base, suffix);
  return n >= 0 && (size_t)n < capacity;
}
static bool owned_directory(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
         st.st_uid == getuid() && !(st.st_mode & 077);
}
void dash_discard_state(const char *destination) {
  char dir[1200], path[1300];
  if (!dash_path(destination, ".dashparts", dir, sizeof(dir)) ||
      !owned_directory(dir) || !dash_path(dir, "/lock", path, sizeof(path)))
    return;
  int lock = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
  if (!owned_file(lock) || flock(lock, LOCK_EX | LOCK_NB) != 0) {
    if (lock >= 0)
      close(lock);
    return;
  }
  const char *files[] = {"/video.mp4", "/audio.m4a", "/captions", "/merged.mp4"};
  for (size_t i = 0; i < sizeof(files) / sizeof(*files); i++)
    if (dash_path(dir, files[i], path, sizeof(path))) {
      hls_discard_state(path);
      unlink(path);
    }
  if (dash_path(dir, "/lock", path, sizeof(path)))
    unlink(path);
  rmdir(dir);
  flock(lock, LOCK_UN);
  close(lock);
}
static bool reserve_track(const char *path) {
  int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  bool ok = owned_file(fd);
  if (fd >= 0)
    close(fd);
  return ok;
}
#endif

static bool selected_fingerprint(const char root[65], const char *selection,
                                 char output[65]) {
  char identity[STREAM_LAYOUT_SIZE + 192];
  int count = snprintf(identity, sizeof(identity), "%s|%s", root,
                       selection ? selection : "");
  if (count < 0 || (size_t)count >= sizeof(identity))
    return false;
  unsigned char digest[32];
  unsigned int size = 0;
  if (EVP_Digest(identity, (size_t)count, digest, &size, EVP_sha256(), NULL) != 1 ||
      size != 32)
    return false;
  const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) {
    output[i * 2] = digits[digest[i] >> 4];
    output[i * 2 + 1] = digits[digest[i] & 15];
  }
  output[64] = '\0';
  return true;
}

static bool asset_playlist(const DashTrack *track, HlsPlaylist *out) {
  HlsPlaylist p = {.end_list = true, .segment_count = track->segment_count};
  p.segments = calloc(p.segment_count, sizeof(*p.segments));
  if (!p.segments)
    return false;
  if (track->initialization_url[0]) {
    p.maps = calloc(1, sizeof(*p.maps));
    if (!p.maps) {
      hls_playlist_free(&p);
      return false;
    }
    p.map_count = 1;
    strcpy(p.maps[0].url, track->initialization_url);
    p.maps[0].range = (HlsByteRange){track->initialization_start, track->initialization_length};
  }
  for (size_t i = 0; i < p.segment_count; i++) {
    strcpy(p.segments[i].url, track->segments[i].url);
    p.segments[i].sequence = track->segments[i].number;
    p.segments[i].range = (HlsByteRange){track->segments[i].range_start,
                                         track->segments[i].range_length};
    p.segments[i].duration =
        (double)track->segments[i].duration / track->timescale;
    p.segments[i].map_index = p.map_count ? 0 : HLS_NO_MAP;
  }
  *out = p;
  return true;
}

static MuxerFormat dash_output_format(const DashManifest *manifest) {
  bool video_webm = manifest->video.present &&
      strcmp(manifest->video_catalog[manifest->video.catalog_ordinal].mime_type, "video/webm") == 0;
  bool audio_webm = manifest->audio.present &&
      strcmp(manifest->audio_catalog[manifest->audio.catalog_ordinal].mime_type, "audio/webm") == 0;
  if (manifest->subtitle.present || (manifest->video.present && manifest->audio.present &&
                                    video_webm != audio_webm))
    return MUXER_MATROSKA;
  return video_webm || audio_webm ? MUXER_WEBM : MUXER_MP4;
}

static bool verify_dash_track(const PreflightReader *reader, const DashTrack *track,
                              MediaSampleRole role, PreflightTrack *sample) {
  HlsPlaylist playlist = {0};
  bool ok = asset_playlist(track, &playlist) &&
            media_preflight_track(reader, &playlist, role, MUXER_MATROSKA, sample);
  hls_playlist_free(&playlist);
  return ok;
}

static bool supported_dash_layout(const DashManifest *manifest) {
  const DashTrack *tracks[] = {&manifest->video, &manifest->audio, &manifest->subtitle};
  for (size_t i = 0; i < sizeof(tracks) / sizeof(tracks[0]); i++)
    if (tracks[i]->present && (tracks[i]->external_index || tracks[i]->presentation_time_offset))
      return false;
  return !manifest->subtitle.present ||
         (!manifest->subtitle.uses_template && !manifest->subtitle.segments[0].range_length);
}

static FILE *dash_caption_sample(const PreflightReader *reader, const DashTrack *track,
                                 bool webvtt) {
  size_t bytes;
  if (!media_preflight_read(reader, track->segments[0].url, (HlsByteRange){0},
                            reader->capacity, &bytes))
    return NULL;
  FILE *file = file_open_scratch(NULL);
  if (!file)
    return NULL;
  bool ok = fwrite(reader->buffer, 1, bytes, file) == bytes && fseek(file, 0, SEEK_SET) == 0;
  if (ok && webvtt) {
    int64_t offset;
    ok = media_webvtt_header(file, &offset) && offset == 0 && fseek(file, 0, SEEK_SET) == 0;
  }
  if (ok)
    return file;
  fclose(file);
  return NULL;
}

static bool dash_verify_tuple(const PreflightReader *reader, const char *xml, size_t length,
                              const char *selection, PreflightTrack *video,
                              DashVerifiedChoice *choice) {
  if (!media_preflight_time_left(reader))
    return false;
  DashManifest manifest = {0};
  PreflightTrack audio = {0};
  FILE *caption = NULL;
  bool ok = dash_parse_selected(xml, length, reader->budget->manifest_url, selection,
                                &manifest, NULL, 0) == DASH_OK &&
            manifest.video.present && strcmp(selection, manifest.selection) == 0 &&
            supported_dash_layout(&manifest);
  if (!ok)
    goto cleanup;
  if (!video->first && !verify_dash_track(reader, &manifest.video, SAMPLE_VIDEO, video)) {
    ok = false;
    goto cleanup;
  }
  MuxerInput inputs[3] = {{.file = video->first}};
  MediaSampleRole roles[] = {SAMPLE_VIDEO, SAMPLE_AUDIO, SAMPLE_SUBTITLE};
  size_t count = 1;
  MuxerTrackMetadata audio_meta = {0};
  if (manifest.audio.present) {
    if (!verify_dash_track(reader, &manifest.audio, SAMPLE_AUDIO, &audio)) {
      ok = false;
      goto cleanup;
    }
    const DashRepresentation *entry = &manifest.audio_catalog[manifest.audio.catalog_ordinal];
    audio_meta.language = entry->language;
    audio_meta.is_default = true;
    inputs[count++] = (MuxerInput){.file = audio.first, .metadata = &audio_meta};
  }
  const DashRepresentation *text = NULL;
  bool webvtt = false;
  if (manifest.subtitle.present) {
    text = &manifest.text_catalog[manifest.subtitle.catalog_ordinal];
    webvtt = strcmp(text->mime_type, "text/vtt") == 0;
    caption = dash_caption_sample(reader, &manifest.subtitle, webvtt);
    if (!caption) {
      ok = false;
      goto cleanup;
    }
    roles[count] = SAMPLE_SUBTITLE;
    inputs[count++] = (MuxerInput){.file = caption, .language = text->language};
  }
  MuxerFormat format = dash_output_format(&manifest);
  double duration = manifest.duration > 0 ? manifest.duration : video->duration;
  if (duration <= 0)
    duration = (double)(((long double)video->last_video_dts_us -
                         video->first_info.video.first_dts_us) / 1000000);
  MediaSample sample, end;
  ok = media_preflight_mux(reader, inputs, roles, count, format, &sample) &&
       media_preflight_timing(&sample.av) &&
       (!text || (strcmp(sample.subtitle.codec, webvtt ? "webvtt" : "subrip") == 0 &&
                  media_caption_timing(&sample, duration)));
  if (ok && (video->last || audio.last)) {
    if (video->last)
      inputs[0].file = video->last;
    if (audio.last)
      inputs[1].file = audio.last;
    ok = media_preflight_mux(reader, inputs, roles, count - !!text, format, &end) &&
         media_preflight_timing(&end.av);
  }
  if (ok) {
    *choice = (DashVerifiedChoice){.media = {.sample = sample.av,
        .duration = duration, .bandwidth = manifest.video.bandwidth}};
    strcpy(choice->media.selection, manifest.selection);
    strcpy(choice->media.extension, format == MUXER_MATROSKA ? ".mkv" :
                                    format == MUXER_WEBM ? ".webm" : ".mp4");
    if (audio_meta.language)
      strcpy(choice->media.audio_language, audio_meta.language);
    if (text) {
      strcpy(choice->subtitle_codec, sample.subtitle.codec);
      strcpy(choice->subtitle_language, text->language);
    }
  }

cleanup:
  if (caption)
    fclose(caption);
  media_preflight_close(&audio);
  dash_manifest_free(&manifest);
  return ok;
}

static bool better_dash_video(long double pixels, uint64_t bandwidth, size_t index,
                              long double prior_pixels, uint64_t prior_bandwidth, size_t prior) {
  if (pixels != prior_pixels)
    return pixels > prior_pixels;
  if (bandwidth != prior_bandwidth)
    return bandwidth > prior_bandwidth;
  return index < prior;
}

static bool dash_best_audio(const PreflightReader *reader, const char *xml, size_t length,
                            const DashManifest *catalog, size_t ordinal,
                            DashVerifiedChoice *choice) {
  char id[DASH_SELECTION_MAX];
  uint64_t bandwidth = catalog->video_catalog[ordinal].bandwidth;
  PreflightTrack video = {0};
  bool ok = false;
  if (!catalog->audio_catalog_count) {
    snprintf(id, sizeof(id), "v%zu.%llu", ordinal, (unsigned long long)bandwidth);
    ok = dash_verify_tuple(reader, xml, length, id, &video, choice);
  }
  /* A missing declared companion cannot turn a video into a silent offer. */
  for (unsigned pass = 0; pass < 2 && !ok; pass++)
    for (size_t i = 0; i < catalog->audio_catalog_count && !ok; i++) {
      if (catalog->audio_catalog[i].main_audio != (pass == 0) ||
          !reader->budget->requests_left || !reader->budget->bytes_left)
        continue;
      snprintf(id, sizeof(id), "v%zu.%llu|a%zu", ordinal, (unsigned long long)bandwidth, i);
      ok = dash_verify_tuple(reader, xml, length, id, &video, choice);
    }
  media_preflight_close(&video);
  return ok;
}

static bool dash_default_choice(const PreflightReader *reader, const char *xml, size_t length,
                                DashVerifiedChoice *choice) {
  DashManifest catalog = {0};
  if (parse_manifest(xml, length, reader->budget->manifest_url, NULL, true,
                     &catalog, NULL, 0) != DASH_OK)
    return false;

  bool tried[DASH_MAX_VIDEO_REPRESENTATIONS] = {0};
  size_t best = SIZE_MAX;
  while (reader->budget->requests_left && reader->budget->bytes_left && media_preflight_time_left(reader)) {
    size_t next = SIZE_MAX;
    for (size_t i = 0; i < catalog.video_catalog_count; i++) {
      const DashRepresentation *entry = &catalog.video_catalog[i];
      if (!tried[i] && (next == SIZE_MAX ||
          better_dash_video((long double)entry->width * entry->height, entry->bandwidth, i,
              (long double)catalog.video_catalog[next].width * catalog.video_catalog[next].height,
              catalog.video_catalog[next].bandwidth, next)))
        next = i;
    }
    if (next == SIZE_MAX)
      break;
    tried[next] = true;
    DashVerifiedChoice candidate;
    if (dash_best_audio(reader, xml, length, &catalog, next, &candidate)) {
      HlsSampleStream *v = &candidate.media.sample.video, *prior = &choice->media.sample.video;
      if (best == SIZE_MAX || better_dash_video((long double)v->width * v->height,
          candidate.media.bandwidth, next, (long double)prior->width * prior->height,
          choice->media.bandwidth, best)) {
        *choice = candidate;
        best = next;
      }
    }
  }
  dash_manifest_free(&catalog);
  return best != SIZE_MAX;
}

/* A live proof binds the selected representations. Segment numbers and the
 * list of available periods legitimately change on each reload. Each bounded
 * epoch still goes through packet-level verification before publication. */
static bool selected_layout(const DashManifest *m, char layout[STREAM_LAYOUT_SIZE]) {
  stream_layout_init(layout);
  const DashRepresentation *entries[] = {
    m->video.present ? &m->video_catalog[m->video.catalog_ordinal] : NULL,
    m->audio.present ? &m->audio_catalog[m->audio.catalog_ordinal] : NULL,
    m->subtitle.present ? &m->text_catalog[m->subtitle.catalog_ordinal] : NULL
  };
  for (size_t i = 0; i < 3; i++)
    if (entries[i] && !stream_layout_set(layout, (unsigned)i, entries[i], sizeof(*entries[i])))
      return false;
  return stream_layout_set(layout, 3, m->selection, strlen(m->selection));
}

bool dash_manifest_layout_matches(const char *layout, const unsigned char *xml,
                                  size_t length, const char *base, const char *selection) {
  if (stream_layout_matches(layout, 0, xml, length))
    return true;
  DashManifest m = {0};
  char observed[STREAM_LAYOUT_SIZE];
  bool ok = dash_parse_selected((const char *)xml, length, base, selection, &m, NULL, 0) == DASH_OK &&
            selected_layout(&m, observed) && strcmp(layout, observed) == 0;
  dash_manifest_free(&m);
  return ok;
}

bool dash_preflight_read(CurlStreamBudget *budget, const char *selection,
                         DashVerifiedChoice *choice, HlsPreflightGet get, void *context) {
  if (!choice)
    return false;
  *choice = (DashVerifiedChoice){0};
  if (!budget || !get || !budget->manifest_url || !budget->bytes_left ||
      strlen(budget->manifest_url) >= DASH_URL_MAX)
    return false;
  const size_t cap = 8 * 1024 * 1024;
  size_t capacity = budget->bytes_left < cap ? budget->bytes_left : cap;
  PreflightReader reader = {.budget = budget, .get = get, .context = context,
      .buffer = malloc(capacity), .capacity = capacity};
  size_t length, limit = capacity < DASH_MAX_MANIFEST_BYTES ? capacity : DASH_MAX_MANIFEST_BYTES;
  char *xml = NULL;
  if (reader.buffer && media_preflight_read(&reader, budget->manifest_url,
                                           (HlsByteRange){0}, limit, &length)) {
    xml = malloc(length);
    if (xml)
      memcpy(xml, reader.buffer, length);
  }
  bool ok = false;
  DashVerifiedChoice verified = {0};
  if (xml && selection && *selection) {
    PreflightTrack video = {0};
    ok = dash_verify_tuple(&reader, xml, length, selection, &video, &verified);
    media_preflight_close(&video);
  } else if (xml) {
    ok = dash_default_choice(&reader, xml, length, &verified);
  }
  if (ok) {
    stream_layout_init(verified.media.stream_layout);
    DashManifest manifest = {0};
    ok = dash_parse_selected(xml, length, budget->manifest_url, verified.media.selection,
                             &manifest, NULL, 0) == DASH_OK &&
         (manifest.dynamic ? selected_layout(&manifest, verified.media.stream_layout)
                           : stream_layout_set(verified.media.stream_layout, 0, xml, length));
    dash_manifest_free(&manifest);
  }
  free(xml);
  free(reader.buffer);
  if (!ok || !media_preflight_time_left(&reader))
    return false;
  *choice = verified;
  return true;
}

bool dash_stream_layout_matches(CurlStreamBudget *budget, const char *layout) {
  unsigned char *data = malloc(DASH_MAX_MANIFEST_BYTES);
  if (!data)
    return false;
  size_t length;
  bool ok = hls_fetch_stream_manifest(budget, budget->manifest_url, data,
                                      DASH_MAX_MANIFEST_BYTES, &length) &&
            stream_layout_matches(layout, 0, data, length);
  free(data);
  return ok;
}

static int download_track(Download *d, const DashTrack *track, const char *path,
                          const char *fingerprint, uint64_t *bytes,
                          bool last_track
#ifdef _WIN32
                          , MediaStage *stage
#endif
                          ) {
  HlsPlaylist p = {0};
  if (!asset_playlist(track, &p))
    return -1;
#ifdef _WIN32
  int rc = hls_run_asset_playlist(d, stage, path, &p, fingerprint, bytes, last_track);
#else
  int rc = reserve_track(path)
               ? hls_run_asset_playlist(d, path, &p, fingerprint, bytes,
                                        last_track)
               : -1;
#endif
  hls_playlist_free(&p);
  return rc;
}
#ifndef _WIN32
static bool publish_track(const char *source, const char *desired,
                          char *published) {
  for (int i = 0; i < 1000000; i++) {
    if (!path_make_unique(desired, published, 1024))
      return false;
    if (link(source, published) == 0)
      return true;
    if (errno != EEXIST)
      return false;
  }
  return false;
}
static bool sync_parent(const char *path) {
  char parent[1024];
  if (strlen(path) >= sizeof(parent))
    return false;
  strcpy(parent, path);
  char *slash = strrchr(parent, '/');
  if (!slash)
    strcpy(parent, ".");
  else if (slash == parent)
    slash[1] = 0;
  else
    *slash = 0;
  int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  bool ok = fd >= 0 && fsync(fd) == 0;
  if (fd >= 0)
    close(fd);
  return ok;
}
#endif

#define DASH_CAPTURE_EPOCHS 64

typedef struct {
  FILE *epochs[DASH_CAPTURE_EPOCHS];
  size_t count;
  double period_start, period_duration;
  uint64_t next[3], timescales[3], bytes;
  bool timed[3];
  char layout[STREAM_LAYOUT_SIZE], origin[DASH_URL_MAX];
  bool partial, live;
} DashCapture;

static void discard_capture(void *opaque) {
  DashCapture *capture = opaque;
  for (size_t i = 0; i < capture->count; ++i)
    fclose(capture->epochs[i]);
  free(capture);
}

static FILE *open_track(const char *path
#ifdef _WIN32
                        , MediaStage *stage
#endif
                        ) {
#ifdef _WIN32
  FileIdentity identity;
  uint64_t size;
  return media_asset_identity(stage, path, &identity)
      ? media_stage_read_owned(stage, path, &identity, &size) : NULL;
#else
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  FILE *stream = owned_file(fd) ? fdopen(fd, "rb") : NULL;
  if (!stream && fd >= 0)
    close(fd);
  return stream;
#endif
}

/* Download only the suffix after the cursor. Commit the cursor after every
 * selected track has been downloaded and the epoch has a valid container. */
static int capture_period(Download *d, DashCapture *capture, const DashManifest *period,
                          const char *const paths[3], bool continued_window,
                          const DownloadManagerConfig *config
#ifdef _WIN32
                          , MediaStage *stage
#endif
                          ) {
  bool same = capture->count && period->period_start == capture->period_start;
  if (capture->count && period->period_start < capture->period_start)
    return 0;
  if (capture->count && !same && continued_window &&
      (capture->period_duration <= 0 ||
       fabs(capture->period_start + capture->period_duration - period->period_start) > 0.000001))
    return ENGINE_PARTIAL_CAPTURE;
  const DashTrack *tracks[] = {&period->video, &period->audio, &period->subtitle};
  DashTrack pending[3] = {0};
  uint64_t next[3] = {0}, timescales[3] = {0};
  bool timed[3] = {0};
  size_t total_tracks = 0, new_tracks = 0;
  for (size_t i = 0; i < 3; ++i) {
    if (!tracks[i]->present)
      continue;
    ++total_tracks;
    pending[i] = *tracks[i];
    timed[i] = tracks[i]->uses_timeline;
    timescales[i] = tracks[i]->timescale;
    if (same) {
      if (capture->timed[i] != timed[i] || (timed[i] && capture->timescales[i] != timescales[i]))
        return -9;
      while (pending[i].segment_count) {
        const DashSegment *first = pending[i].segments;
        uint64_t position = timed[i] ? first->time : first->number;
        if (position >= capture->next[i]) {
          if (position != capture->next[i])
            return ENGINE_PARTIAL_CAPTURE;
          break;
        }
        if (timed[i] && first->duration > capture->next[i] - position)
          return -9;
        ++pending[i].segments;
        --pending[i].segment_count;
      }
    }
    if (pending[i].segment_count) {
      ++new_tracks;
      const DashSegment *last = &pending[i].segments[pending[i].segment_count - 1];
      uint64_t start = timed[i] ? last->time : last->number;
      uint64_t duration = timed[i] ? last->duration : 1;
      if (UINT64_MAX - start < duration)
        return -9;
      next[i] = start + duration;
    }
  }
  if (!new_tracks)
    return 0;
  if (new_tracks != total_tracks)
    return period->dynamic ? 0 : -9; /* wait for both tracks only while updates are expected */
  if (capture->count == DASH_CAPTURE_EPOCHS) {
    queue_manager_set_site_error(d->id, "DASH capture exceeded the supported window count");
    return -9;
  }
  char layout[STREAM_LAYOUT_SIZE];
  if (!selected_layout(period, layout) || (same && strcmp(layout, capture->layout))) {
    queue_manager_set_site_error(d->id, "Selected DASH tracks changed during capture");
    return -9;
  }
  char identity[65], cursor[128];
  snprintf(cursor, sizeof(cursor), "%zu/%" PRIu64 "/%" PRIu64 "/%" PRIu64,
           capture->count, next[0], next[1], next[2]);
  if (!selected_fingerprint(layout, cursor, identity))
    return -1;
  FILE *epoch = file_open_scratch(d->dest_path);
  if (!epoch)
    return -1;
  MuxerInput inputs[3] = {0};
  MediaSampleRole roles[3];
  const MediaSampleRole track_roles[] = {SAMPLE_VIDEO, SAMPLE_AUDIO, SAMPLE_SUBTITLE};
  size_t count = 0;
  int rc = 0;
  uint64_t bytes = capture->bytes;
  for (size_t i = 0; i < 3 && rc == 0; ++i) {
    if (!pending[i].present)
      continue;
    uint64_t size = 0;
    rc = download_track(d, &pending[i], paths[i], identity, &size, false
#ifdef _WIN32
                        , stage
#endif
                        );
    if (rc == 0) {
      inputs[count].file = open_track(paths[i]
#ifdef _WIN32
                                      , stage
#endif
                                      );
      roles[count++] = track_roles[i];
      bytes += size;
    }
  }
  if (rc == 0) {
    MuxerOptions options = {.format = dash_output_format(period),
        .cancel = &d->cancel_requested, .pause = &d->pause_requested,
        .timeout_sec = config->transfer_timeout_sec};
    MuxerResult result = media_mux_verified(inputs, roles, count, epoch, &options,
                                            period->audio.present);
    if (result != MUXER_OK || fseek(epoch, 0, SEEK_SET) != 0)
      rc = result == MUXER_INTERRUPTED ? -1 : -9;
  }
  for (size_t i = 0; i < count; ++i)
    if (inputs[i].file)
      fclose(inputs[i].file);
  if (rc != 0) {
    fclose(epoch);
    return rc;
  }
  capture->epochs[capture->count++] = epoch;
  strcpy(capture->layout, layout);
  capture->period_start = period->period_start;
  capture->period_duration = period->duration;
  memcpy(capture->next, next, sizeof(next));
  memcpy(capture->timed, timed, sizeof(timed));
  memcpy(capture->timescales, timescales, sizeof(timescales));
  capture->bytes = bytes;
  atomic_store(&d->bytes_downloaded, bytes);
  return 0;
}

static int capture_mpd(Download *d, DashManifest *manifest, unsigned char *xml,
                       const char *const paths[3], const char *output, bool *partial
#ifdef _WIN32
                       , MediaStage *stage
#endif
                       ) {
  DashCapture *capture = d->media_checkpoint;
  const char *url = queue_manager_media_url(d);
  size_t origin_length = strcspn(url, "?#");
  if (!capture) {
    capture = calloc(1, sizeof(*capture));
    if (!capture)
      return -1;
    if (!selected_layout(manifest, capture->layout) || origin_length >= sizeof(capture->origin)) {
      free(capture);
      return -9;
    }
    memcpy(capture->origin, url, origin_length);
    d->media_checkpoint = capture;
    d->free_media_checkpoint = discard_capture;
  }
  if (strlen(capture->origin) != origin_length || strncmp(url, capture->origin, origin_length)) {
    queue_manager_set_site_error(d->id, "Replacement DASH manifest path changed");
    return -9;
  }
  DownloadManagerConfig config;
  config_get(&config);
  const MuxerFormat format = dash_output_format(manifest);
  char selection[DASH_SELECTION_MAX];
  strcpy(selection, manifest->selection);
  capture->live |= manifest->dynamic;
  atomic_store(&d->bytes_downloaded, capture->bytes);
  int rc = 0;
  while (!capture->partial) {
    for (DashManifest *period = manifest; period; period = period->next_period) {
      rc = capture_period(d, capture, period, paths, capture->live, &config
#ifdef _WIN32
                          , stage
#endif
                          );
      if (rc == ENGINE_PARTIAL_CAPTURE && capture->count) {
        capture->partial = true;
        break;
      }
      if (rc != 0)
        return rc;
    }
    if (!manifest->dynamic || capture->partial)
      break;
    unsigned wait = (unsigned)(fmin(60, fmax(0.1, manifest->minimum_update_period)) * 1000);
    for (unsigned ms = 0; ms < wait && !dash_stopped(d); ms += 100)
      dm_thread_sleep_ms(wait - ms < 100 ? wait - ms : 100);
    if (dash_stopped(d))
      return -1;
    char base[DASH_URL_MAX], fingerprint[65], error[128];
    size_t length;
    rc = hls_fetch_manifest(d, xml, DASH_MAX_MANIFEST_BYTES, &length, base, fingerprint);
    if (rc != 0)
      return rc;
    dash_manifest_free(manifest);
    if (dash_parse_selected((char *)xml, length, base, selection, manifest, error, sizeof(error)) != DASH_OK) {
      queue_manager_set_site_error(d->id, error);
      return -9;
    }
  }
  if (!capture->count || dash_stopped(d))
    return -1;
  FILE *joined = file_open_scratch(d->dest_path);
  if (!joined)
    return -1;
  for (size_t i = 0; i < capture->count; ++i)
    rewind(capture->epochs[i]);
  MuxerOptions options = {.format = format, .cancel = &d->cancel_requested,
      .pause = &d->pause_requested, .timeout_sec = config.transfer_timeout_sec};
  MuxerResult result = muxer_join_epochs(capture->epochs, capture->count, joined, &options);
  rc = result == MUXER_OK ? -1 : result == MUXER_INTERRUPTED ? -1 : -9;
  if (result == MUXER_OK && fseek(joined, 0, SEEK_SET) == 0) {
#ifdef _WIN32
    FileIdentity identity;
    FileHandle out = media_asset_reset(stage, output, 0, &identity)
        ? media_stage_open_owned(stage, output, &identity) : INVALID_FILE_HANDLE;
#else
    FileHandle out = open(output, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (!owned_file(out) || !file_handle_resize(out, 0)) {
      file_close(out);
      out = INVALID_FILE_HANDLE;
    }
#endif
    if (out != INVALID_FILE_HANDLE) {
      uint64_t offset = 0;
      rc = media_write_stream(joined, out, &offset, d) ? 0 : -1;
#ifdef _WIN32
      if (rc == 0 && !file_download_flush(out))
#else
      if (rc == 0 && !file_handle_flush(out))
#endif
        rc = -1;
      file_close(out);
    }
  }
  fclose(joined);
  *partial = capture->partial;
  return rc;
}

int dash_run_download(Download *d) {
  if (d->requires_browser_context &&
      (!d->request || !d->request->browser_context))
    return -5;
#ifdef _WIN32
  MediaStage *stage = media_stage_open(d->id, d->dest_path, &d->file_identity);
  if (!stage)
    return -1;
  const char *video = "video.mp4", *audio = "audio.m4a", *subtitle = "captions",
             *merged = "merged.mp4";
#else
  char original[1024], dir[1200], video[1300], audio[1300], subtitle[1300], merged[1300],
      lock_path[1300];
  strcpy(original, d->dest_path);
  if (!dash_path(original, ".dashparts", dir, sizeof(dir)) ||
      !dash_path(dir, "/video.mp4", video, sizeof(video)) ||
      !dash_path(dir, "/audio.m4a", audio, sizeof(audio)) ||
      !dash_path(dir, "/merged.mp4", merged, sizeof(merged)) ||
      !dash_path(dir, "/captions", subtitle, sizeof(subtitle)) ||
      !dash_path(dir, "/lock", lock_path, sizeof(lock_path)))
    return -1;
  int reserved = open(original, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  struct stat claim;
  if (!d->reserved_file || !owned_file(reserved) ||
      fstat(reserved, &claim) != 0 || claim.st_size != 0) {
    if (reserved >= 0)
      close(reserved);
    return -3;
  }
  if ((mkdir(dir, 0700) != 0 && errno != EEXIST) || !owned_directory(dir)) {
    close(reserved);
    return -1;
  }
  int lock = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (!owned_file(lock) || flock(lock, LOCK_EX | LOCK_NB) != 0) {
    if (lock >= 0)
      close(lock);
    close(reserved);
    return -1;
  }
#endif
  int rc = -1;
  bool partial = false;
  DashManifest manifest = {0};
  unsigned char *buffer = malloc(DASH_MAX_MANIFEST_BYTES + 1);
  char base[DASH_URL_MAX], fingerprint[65], error[128];
  size_t length = 0;
  uint64_t vbytes = 0, abytes = 0, sbytes = 0;
  if (!buffer || dash_stopped(d))
    goto finish;
  rc = hls_fetch_manifest(d, buffer, DASH_MAX_MANIFEST_BYTES, &length, base,
                          fingerprint);
  if (rc != 0)
    goto finish;
  rc = -1;
  DashResult parse_result = dash_parse_selected(
      (char *)buffer, length, base,
      d->site_format_id[0] ? d->site_format_id : NULL, &manifest, error,
      sizeof(error));
  if (parse_result != DASH_OK) {
    LOG_WARN("DASH download %u: %s", d->id, error);
    if (parse_result != DASH_NO_MEMORY) {
      queue_manager_set_site_error(d->id, error);
      rc = -9;
    }
    goto finish;
  }
  if (d->strict_stream) {
    const char *suffix = strrchr(d->dest_path, '.');
    MuxerFormat format = dash_output_format(&manifest);
    if (!suffix || strcmp(suffix, format == MUXER_WEBM ? ".webm" :
                          format == MUXER_MATROSKA ? ".mkv" : ".mp4") != 0) {
      queue_manager_set_site_error(d->id, "Verified DASH output no longer matches the destination");
      rc = -9;
      goto finish;
    }
  }
  bool muxed = false;
  MuxerFormat format = dash_output_format(&manifest);
  const char *primary = NULL;
  if (manifest.dynamic || manifest.next_period || d->media_checkpoint) {
    const char *paths[] = {video, audio, subtitle};
    rc = capture_mpd(d, &manifest, buffer, paths, merged, &partial
#ifdef _WIN32
                     , stage
#endif
                     );
    if (rc != 0)
      goto finish;
    atomic_store(&d->finishing, true);
    primary = merged;
    muxed = true;
    goto verify_output;
  }
  char track_identity[65];
  if (!selected_fingerprint(fingerprint, manifest.selection, track_identity))
    goto finish;
  long double estimated_bytes = 0;
  const DashTrack *tracks[] = {&manifest.video, &manifest.audio};
  for (size_t i = 0; i < sizeof(tracks) / sizeof(tracks[0]); i++) {
    const DashTrack *track = tracks[i];
    if (!track->present)
      continue;
    long double duration = 0;
    for (size_t j = 0; j < track->segment_count; j++)
      duration += track->segments[j].duration;
    estimated_bytes += duration / track->timescale * track->bandwidth / 8;
  }
  dm_mutex_t *progress_mutex = queue_manager_get_mutex();
  dm_mutex_lock(progress_mutex);
  atomic_store(&d->bytes_downloaded, 0);
  d->estimated_total_size = estimated_bytes >= (long double)UINT64_MAX
      ? UINT64_MAX : (uint64_t)estimated_bytes;
  dm_mutex_unlock(progress_mutex);
  if (manifest.video.present &&
      (rc = download_track(d, &manifest.video, video, track_identity, &vbytes,
                           !manifest.audio.present && !manifest.subtitle.present
#ifdef _WIN32
                           , stage
#endif
                           )) !=
          0)
    goto finish;
  if (manifest.audio.present &&
      (rc = download_track(d, &manifest.audio, audio, track_identity, &abytes,
                           !manifest.subtitle.present
#ifdef _WIN32
                           , stage
#endif
                           )) !=
          0)
    goto finish;
  if (manifest.subtitle.present &&
      (rc = download_track(d, &manifest.subtitle, subtitle, track_identity, &sbytes,
                           true
#ifdef _WIN32
                           , stage
#endif
                           )) != 0)
    goto finish;
  if (dash_stopped(d)) {
    rc = -1;
    goto finish;
  }
  atomic_store(&d->finishing, true);
  primary = manifest.video.present ? video : audio;
  const char *caption = manifest.subtitle.present ? subtitle : NULL;
  const char *language = caption ? manifest.text_catalog[manifest.subtitle.catalog_ordinal].language : NULL;
  const char *audio_input = manifest.video.present && manifest.audio.present ? audio : NULL;
  const char *audio_lang = audio_input && strchr(d->site_format_id, 'a')
      ? manifest.audio_catalog[manifest.audio.catalog_ordinal].language : NULL;
  MuxerTrackMetadata renditions[2] = {{.language = audio_lang, .is_default = true}};
  const MuxerTrackMetadata *metadata = audio_lang && *audio_lang ? renditions : NULL;
#ifdef _WIN32
  int status = media_asset_remux(d, stage, primary, audio_input, caption, language,
                                 merged, format, metadata);
  muxed = status == 0;
  if (muxed)
    primary = merged;
  else
    LOG_WARN("DASH download %u: remux failed (%d); retained tracks", d->id, status);
#else
  if (reserve_track(merged)) {
    DownloadManagerConfig config;
    config_get(&config);
    int status = media_remux_native(primary, audio_input, caption, language, merged, format, d,
                                    config.transfer_timeout_sec, metadata);
    int fd = open(merged, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    muxed = status == 0 && owned_file(fd) && fstat(fd, &st) == 0 &&
            st.st_size > 0 && fsync(fd) == 0;
    if (fd >= 0)
      close(fd);
    if (muxed)
      primary = merged;
    else
      LOG_WARN("DASH download %u: remux failed (%d); retained tracks", d->id,
               status);
  }
#endif
  if (dash_stopped(d)) {
    rc = -1;
    goto finish;
  }
  if ((caption || d->strict_stream) && !muxed) {
    queue_manager_set_site_error(d->id, d->strict_stream ? "Could not remux the verified DASH output" :
                                                      "Could not remux the selected DASH subtitle");
    rc = -9;
    goto finish;
  }
verify_output:
  ;
  bool video_webm_output = manifest.video.present &&
      strcmp(manifest.video_catalog[manifest.video.catalog_ordinal].mime_type, "video/webm") == 0;
  bool audio_webm_output = manifest.audio.present &&
      strcmp(manifest.audio_catalog[manifest.audio.catalog_ordinal].mime_type, "audio/webm") == 0;
  if (d->request && d->request->expected_sha256[0]) {
#ifdef _WIN32
    FileIdentity identity;
    char path[IPC_MAX_PATH_LEN];
    if (!media_asset_identity(stage, primary, &identity) ||
        !media_stage_file_path(stage, primary, &identity, path, sizeof(path)) ||
        engine_finalize_owned(path, 0, d->request->expected_sha256, &identity) != 0) {
#else
    if (engine_finalize(primary, 0, d->request->expected_sha256) != 0) {
#endif
      rc = -2;
      goto finish;
    }
  }
  const char *suffix = muxed ? (format == MUXER_WEBM ? ".webm" :
                               format == MUXER_MATROSKA ? ".mkv" : ".mp4") :
      manifest.video.present ? (video_webm_output ? ".webm" : ".mp4") :
      (audio_webm_output ? ".webm" : ".m4a");
  const char *audio_suffix = audio_webm_output ? ".audio.webm" : ".audio.m4a";
#ifdef _WIN32
  char desired[IPC_MAX_PATH_LEN], companion[IPC_MAX_PATH_LEN];
  bool separate = !muxed && manifest.video.present && manifest.audio.present;
  rc = -1;
  if (!media_output_path(d->dest_path, suffix, desired, sizeof(desired)))
    goto finish;
  if (separate) {
    int length = snprintf(companion, sizeof(companion), "%s%s", desired, audio_suffix);
    if (length < 0 || (size_t)length >= sizeof(companion))
      goto finish;
  }
  rc = media_publish_assets(d, stage, primary, desired,
                             separate ? audio : NULL, separate ? companion : NULL);
#else
  uint64_t total = vbytes + abytes;
  if (muxed) {
    struct stat st;
    if (stat(primary, &st) != 0 || st.st_size < 0) {
      rc = -1;
      goto finish;
    }
    total = (uint64_t)st.st_size;
  }
  char desired[1024], published[1024] = "", companion[1024] = "";
  size_t stem = strlen(original);
  const char *slash = strrchr(original, '/'), *ext = strrchr(original, '.');
  if (ext && (!slash || ext > slash))
    stem = (size_t)(ext - original);
  if (stem + strlen(suffix) >= sizeof(desired)) {
    rc = -1;
    goto finish;
  }
  memcpy(desired, original, stem);
  strcpy(desired + stem, suffix);
  if (!publish_track(primary, desired, published)) {
    rc = -1;
    goto finish;
  }
  if (!muxed && manifest.video.present && manifest.audio.present) {
    if (!dash_path(published, audio_suffix, desired, sizeof(desired)) ||
        !publish_track(audio, desired, companion)) {
      unlink(published);
      rc = -1;
      goto finish;
    }
  }
  if (!sync_parent(published)) {
    unlink(published);
    if (companion[0])
      unlink(companion);
    rc = -1;
    goto finish;
  }
  struct stat current;
  bool unchanged = lstat(original, &current) == 0 &&
                   current.st_dev == claim.st_dev &&
                   current.st_ino == claim.st_ino && current.st_size == 0;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  rc = unchanged && !dash_stopped(d)
           ? db_complete_media_outputs(d->id, published, companion, total)
           : -1;
  if (rc == 0) {
    strcpy(d->dest_path, published);
    d->total_size = total;
    d->progress = 1.0f;
    atomic_store(&d->auto_filename, false);
    atomic_store(&d->bytes_downloaded, total);
  }
  dm_mutex_unlock(mutex);
  if (rc != 0) {
    unlink(published);
    if (companion[0])
      unlink(companion);
  } else {
    if (unlink(original) != 0)
      LOG_WARN("DASH download %u: could not remove original reservation",
               d->id);
  }
#endif
finish:
  if (rc == 0 || rc == -2 || atomic_load(&d->cancel_requested))
    queue_manager_discard_media_checkpoint(d);
  free(buffer);
  dash_manifest_free(&manifest);
#ifdef _WIN32
  media_close_assets(d, stage, rc);
#else
  close(reserved);
  flock(lock, LOCK_UN);
  close(lock);
  if (rc == 0 || rc == -2 || atomic_load(&d->cancel_requested))
    dash_discard_state(original);
  if (rc == -2)
    unlink(original);
#endif
  return rc == 0 && partial ? ENGINE_PARTIAL_CAPTURE : rc;
}
