// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "log.h"

#include "../platform/file_io.h"
#include "../platform/log_sink.h"
#include "../platform/paths.h"
#include "../platform/thread.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <threads.h>
#include <time.h>

#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

/* Limits chosen so one record never allocates and never tears. */
#define LOG_DEFAULT_MAX_BYTES (5ULL * 1024ULL * 1024ULL)
#define LOG_DEFAULT_MAX_FILES 5U
#define LOG_MESSAGE_MAX 4096U
#define LOG_LINE_MAX 65536U
#define LOG_PATH_MAX 1024U
#define LOG_CATEGORY_MAX 48U
#define LOG_MAX_CATEGORIES 32
#define LOG_CONTEXT_SLOTS 4
#define LOG_CONTEXT_KEY_MAX 32
#define LOG_CONTEXT_VALUE_MAX 256

#if defined(_MSC_VER)
#define CDM_THREAD_LOCAL __declspec(thread)
#else
#define CDM_THREAD_LOCAL _Thread_local
#endif

typedef enum { LOG_FORMAT_TEXT = 0, LOG_FORMAT_JSON } LogFormat;

typedef struct {
  int global_level;
  int count;
  char names[LOG_MAX_CATEGORIES][LOG_CATEGORY_MAX];
  int levels[LOG_MAX_CATEGORIES];
} FilterTable;

typedef struct {
  int global_level;
  FilterTable categories;
  char path[LOG_PATH_MAX];
  LogFormat format;
  unsigned long long max_bytes;
  unsigned max_files;
  bool stderr_copy;
  bool valid;
} ResolvedConfig;

typedef struct {
  char *data;
  size_t cap;
  size_t len;
  bool truncated;
} LineWriter;

typedef struct {
  char key[LOG_CONTEXT_KEY_MAX];
  char value[LOG_CONTEXT_VALUE_MAX];
} LogContextField;

/* Global state */
static dm_mutex_t g_sink_mutex;
static dm_mutex_t g_filter_mutex;
static once_flag g_once = ONCE_FLAG_INIT;

static FILE *g_file = NULL;
static char g_path[LOG_PATH_MAX] = {0};
static char g_role[32] = "app";
static unsigned long long g_bytes_written = 0;
static unsigned long long g_max_bytes = LOG_DEFAULT_MAX_BYTES;
static unsigned g_max_files = LOG_DEFAULT_MAX_FILES;
static unsigned long long g_records_written = 0;
static bool g_stderr_copy = false;
static bool g_console = true;
static bool g_closed = true;
static bool g_initialized = false;
static bool g_native = false;
static LogFormat g_format = LOG_FORMAT_TEXT;
static int g_global_level = LOG_INFO;
static FilterTable g_filter;

static CDM_THREAD_LOCAL LogContextField g_context[LOG_CONTEXT_SLOTS];
static CDM_THREAD_LOCAL int g_context_count = 0;
static CDM_THREAD_LOCAL char g_line[LOG_LINE_MAX];
static CDM_THREAD_LOCAL bool g_rotation_warn_active = false;

#ifndef _WIN32
static volatile sig_atomic_t g_reopen_requested = 0;

static void on_reopen_signal(int signo) {
  (void)signo;
  g_reopen_requested = 1;
}

static void install_reopen_handler(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = on_reopen_signal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_RESTART;
  (void)sigaction(SIGHUP, &action, NULL);
}
#endif

static bool native_sink_requested(void) {
  const char *value = getenv("CDM_LOG_NATIVE");
  return value && strcmp(value, "1") == 0;
}

static void init_mutexes(void) {
  dm_mutex_init(&g_sink_mutex);
  dm_mutex_init(&g_filter_mutex);
}

static void ensure_initialised(void) { call_once(&g_once, init_mutexes); }

static bool text_equals(const char *left, const char *right) {
  if (!left || !right)
    return false;
  while (*left && *right) {
    unsigned char a = (unsigned char)*left++;
    unsigned char b = (unsigned char)*right++;
    if (a >= 'A' && a <= 'Z')
      a = (unsigned char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z')
      b = (unsigned char)(b - 'A' + 'a');
    if (a != b)
      return false;
  }
  return *left == '\0' && *right == '\0';
}

/* Levels ----------------------------------------------------------------- */

const char *log_level_name(LogLevel level) {
  switch (level) {
  case LOG_ERROR:
    return "ERROR";
  case LOG_WARN:
    return "WARN";
  case LOG_INFO:
    return "INFO";
  case LOG_DEBUG:
    return "DEBUG";
  case LOG_LEVEL_OFF:
    return "OFF";
  default:
    return "?";
  }
}

LogLevel log_level_from_string(const char *s) {
  if (!s || !s[0])
    return LOG_LEVEL_INVALID;
  if (text_equals(s, "off"))
    return LOG_LEVEL_OFF;
  for (int i = 0; i < LOG_LEVEL_COUNT; i++) {
    if (text_equals(s, log_level_name((LogLevel)i)))
      return (LogLevel)i;
  }
  return LOG_LEVEL_INVALID;
}

/* Filter table ----------------------------------------------------------- */

static void filter_init(FilterTable *table, int global_level) {
  memset(table, 0, sizeof(*table));
  table->global_level = global_level;
}

static bool parse_filter(const char *spec, FilterTable *table) {
  if (!spec || !spec[0])
    return true;

  bool saw_pair = false;
  const char *p = spec;
  while (*p) {
    while (*p && (*p == ',' || isspace((unsigned char)*p)))
      p++;
    if (!*p)
      break;

    const char *name_start = p;
    while (*p && *p != '=' && *p != ',')
      p++;
    const char *name_end = p;
    while (name_end > name_start && isspace((unsigned char)name_end[-1]))
      name_end--;
    if (*p != '=' || name_end == name_start)
      return false;
    p++;

    while (*p && isspace((unsigned char)*p))
      p++;
    const char *level_start = p;
    while (*p && *p != ',')
      p++;
    const char *level_end = p;
    while (level_end > level_start && isspace((unsigned char)level_end[-1]))
      level_end--;
    if (level_end == level_start)
      return false;

    size_t name_length = (size_t)(name_end - name_start);
    size_t level_length = (size_t)(level_end - level_start);
    if (name_length >= LOG_CATEGORY_MAX || level_length >= 16)
      return false;

    char name[LOG_CATEGORY_MAX];
    char level[16];
    memcpy(name, name_start, name_length);
    name[name_length] = '\0';
    memcpy(level, level_start, level_length);
    level[level_length] = '\0';

    LogLevel parsed = log_level_from_string(level);
    if ((int)parsed == LOG_LEVEL_INVALID)
      return false;

    int slot = -1;
    for (int i = 0; i < table->count; i++) {
      if (strcmp(table->names[i], name) == 0) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      if (table->count >= LOG_MAX_CATEGORIES)
        return false;
      slot = table->count++;
      snprintf(table->names[slot], sizeof(table->names[slot]), "%s", name);
    }
    table->levels[slot] = (int)parsed;
    saw_pair = true;

    if (*p == ',')
      p++;
  }
  return saw_pair;
}

bool log_filter_valid(const char *categories) {
  FilterTable table;
  filter_init(&table, LOG_INFO);
  return parse_filter(categories, &table);
}

static void filter_apply(const FilterTable *table) {
  dm_mutex_lock(&g_filter_mutex);
  g_global_level = table->global_level;
  g_filter.count = table->count;
  for (int i = 0; i < table->count; i++) {
    snprintf(g_filter.names[i], sizeof(g_filter.names[i]), "%s",
             table->names[i]);
    g_filter.levels[i] = table->levels[i];
  }
  dm_mutex_unlock(&g_filter_mutex);
}

static int effective_level(const char *category) {
  dm_mutex_lock(&g_filter_mutex);
  int level = g_global_level;
  if (category) {
    for (int i = 0; i < g_filter.count; i++) {
      if (strcmp(g_filter.names[i], category) == 0) {
        level = g_filter.levels[i];
        break;
      }
    }
  }
  dm_mutex_unlock(&g_filter_mutex);
  return level;
}

/* Categories ------------------------------------------------------------- */

static const char *component_category(const char *component, size_t length) {
  static const struct {
    const char *name;
    const char *category;
  } map[] = {
      {"daemon", "daemon"},     {"cli", "cli"},
      {"core", "core"},         {"engine", "engine"},
      {"persistence", "db"},    {"platform", "platform"},
      {"native_host", "host"},
      {"utils", "utils"},       {"main.c", "main"},
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (strlen(map[i].name) == length &&
        strncmp(map[i].name, component, length) == 0)
      return map[i].category;
  }
  return NULL;
}

const char *log_category(const char *file, const char *category_override) {
  if (category_override && category_override[0])
    return category_override;
  if (!file)
    return "app";

  for (const char *p = file; *p; p++) {
    bool boundary = p == file || p[-1] == '/' || p[-1] == '\\';
    if (!boundary || p[0] != 's' || p[1] != 'r' || p[2] != 'c' ||
        (p[3] != '/' && p[3] != '\\'))
      continue;
    const char *component = p + 4;
    size_t length = strcspn(component, "/\\");
    const char *category = component_category(component, length);
    if (category)
      return category;
  }
  return "app";
}

bool log_enabled(LogLevel level, const char *file,
                 const char *category_override) {
  if ((int)level < 0 || (int)level >= LOG_LEVEL_COUNT)
    return false;
  ensure_initialised();
  int enabled = effective_level(log_category(file, category_override));
  if (enabled >= LOG_LEVEL_OFF)
    return false;
  return (int)level <= enabled;
}

/* Role defaults ---------------------------------------------------------- */

static const char *role_file_name(const char *role) {
  if (!role)
    return "app.log";
  if (strcmp(role, "daemon") == 0)
    return "daemon.log";
  if (strcmp(role, "gui") == 0)
    return "gui.log";
  if (strcmp(role, "host") == 0 || strcmp(role, "native-host") == 0)
    return "native-host.log";
  if (strcmp(role, "popup") == 0 || strcmp(role, "browser-popup") == 0)
    return "browser-popup.log";
  if (strcmp(role, "cli") == 0 || strcmp(role, "test") == 0 ||
      strcmp(role, "tests") == 0)
    return NULL;
  return "app.log";
}

static LogLevel role_default_level(const char *role) {
  if (role && (strcmp(role, "popup") == 0 ||
               strcmp(role, "browser-popup") == 0))
    return LOG_WARN;
  return LOG_INFO;
}

static bool role_default_stderr(const char *role) {
  if (role && strcmp(role, "daemon") == 0) {
    return file_stdin_is_terminal() || getenv("CDM_FOREGROUND") != NULL;
  }
  return true;
}

const char *log_default_path(const char *role, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return out;
  out[0] = '\0';
  const char *name = role_file_name(role);
  if (!name)
    return out;
  cdm_path_state_file(name, out, out_size);
  return out;
}

/* Resolution ------------------------------------------------------------- */

static void resolve_config(const char *role, const LogConfig *config,
                           ResolvedConfig *out, char *error,
                           size_t error_size) {
  memset(out, 0, sizeof(*out));
  if (error && error_size)
    error[0] = '\0';
  out->valid = true;
  out->global_level = (int)role_default_level(role);
  filter_init(&out->categories, out->global_level);
  out->format = LOG_FORMAT_TEXT;
  out->max_bytes = LOG_DEFAULT_MAX_BYTES;
  out->max_files = LOG_DEFAULT_MAX_FILES;
  out->stderr_copy = role_default_stderr(role);
  log_default_path(role, out->path, sizeof(out->path));

  if (config) {
    /* A supplied config states the stderr preference explicitly. */
    out->stderr_copy = config->stderr_copy;
    if (config->level && config->level[0]) {
      LogLevel level = log_level_from_string(config->level);
      if ((int)level == LOG_LEVEL_INVALID) {
        out->valid = false;
        if (error && error_size)
          snprintf(error, error_size, "invalid level '%s'", config->level);
      } else {
        out->global_level = (int)level;
      }
    }
    if (config->categories) {
      FilterTable parsed;
      filter_init(&parsed, out->global_level);
      if (!parse_filter(config->categories, &parsed)) {
        out->valid = false;
        if (error && error_size)
          snprintf(error, error_size, "invalid categories '%s'",
                   config->categories);
      } else {
        out->categories = parsed;
      }
    }
    if (config->file != NULL)
      snprintf(out->path, sizeof(out->path), "%s", config->file);
    if (config->format && config->format[0]) {
      if (text_equals(config->format, "json"))
        out->format = LOG_FORMAT_JSON;
      else if (text_equals(config->format, "text"))
        out->format = LOG_FORMAT_TEXT;
      else {
        out->valid = false;
        if (error && error_size)
          snprintf(error, error_size, "invalid format '%s'", config->format);
      }
    }
    if (config->max_bytes > 0)
      out->max_bytes = config->max_bytes;
    if (config->max_files > 0)
      out->max_files = config->max_files;
  }

  /* Environment overrides win over configuration. */
  const char *env_level = getenv("CDM_LOG_LEVEL");
  if (env_level && env_level[0]) {
    LogLevel level = log_level_from_string(env_level);
    if ((int)level == LOG_LEVEL_INVALID) {
      out->valid = false;
      if (error && error_size)
        snprintf(error, error_size, "invalid CDM_LOG_LEVEL '%s'", env_level);
    } else {
      out->global_level = (int)level;
    }
  }

  const char *env_categories = getenv("CDM_LOG");
  if (env_categories && env_categories[0]) {
    FilterTable parsed;
    filter_init(&parsed, out->global_level);
    if (!parse_filter(env_categories, &parsed)) {
      out->valid = false;
      if (error && error_size)
        snprintf(error, error_size, "invalid CDM_LOG '%s'", env_categories);
    } else {
      out->categories = parsed;
    }
  }

  const char *env_file = getenv("CDM_LOG_FILE");
  if (env_file)
    snprintf(out->path, sizeof(out->path), "%s", env_file);

  const char *env_format = getenv("CDM_LOG_FORMAT");
  if (env_format && env_format[0]) {
    if (text_equals(env_format, "json"))
      out->format = LOG_FORMAT_JSON;
    else if (text_equals(env_format, "text"))
      out->format = LOG_FORMAT_TEXT;
    else {
      out->valid = false;
      if (error && error_size)
        snprintf(error, error_size, "invalid CDM_LOG_FORMAT '%s'", env_format);
    }
  }

  const char *env_stderr = getenv("CDM_LOG_STDERR");
  if (env_stderr && strcmp(env_stderr, "1") == 0)
    out->stderr_copy = true;

  if (out->max_bytes == 0)
    out->max_bytes = LOG_DEFAULT_MAX_BYTES;
  if (out->max_files == 0)
    out->max_files = LOG_DEFAULT_MAX_FILES;

  out->categories.global_level = out->global_level;
}

/* File sink -------------------------------------------------------------- */

static void ensure_parent_directory(const char *path) {
  char directory[LOG_PATH_MAX];
  snprintf(directory, sizeof(directory), "%s", path);
  char *slash = strrchr(directory, '/');
#ifdef _WIN32
  char *backslash = strrchr(directory, '\\');
  if (backslash && (!slash || backslash > slash))
    slash = backslash;
#endif
  if (!slash || slash == directory)
    return;
  *slash = '\0';
  (void)cdm_path_create(directory);
}

static FILE *open_log_file(const char *path) {
  ensure_parent_directory(path);
#ifdef _WIN32
  FILE *file = file_fopen(path, "ab");
#else
  int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0)
    return NULL;
  FILE *file = fdopen(fd, "a");
  if (!file) {
    int saved = errno;
    close(fd);
    errno = saved;
    return NULL;
  }
  (void)fchmod(fd, 0600);
#endif
  if (file) {
#ifdef _WIN32
    /* Keep log records visible immediately with the Windows CRT. */
    setvbuf(file, NULL, _IONBF, 0);
#else
    setvbuf(file, NULL, _IOLBF, 0);
#endif
  }
  return file;
}

static unsigned long long file_size(FILE *file) {
#ifdef _WIN32
  struct _stat info;
  if (_fstat(_fileno(file), &info) == 0 && info.st_size > 0)
    return (unsigned long long)info.st_size;
#else
  struct stat info;
  if (fstat(fileno(file), &info) == 0 && info.st_size > 0)
    return (unsigned long long)info.st_size;
#endif
  return 0;
}

/**
 * Shift backups and reopen the active file. Must be called with the sink lock
 * held. A return value of false means the file could not be reopened or the
 * rename failed; the console sink remains available.
 */
static bool rotate_locked(void) {
  if (!g_file || !g_path[0])
    return true;

  (void)fflush(g_file);
  (void)fclose(g_file);
  g_file = NULL;

  unsigned target = g_max_files;
  char from[LOG_PATH_MAX + 16];
  char to[LOG_PATH_MAX + 16];
  bool rename_ok = true;

  if (target == 0) {
    (void)file_remove(g_path);
  } else {
    snprintf(to, sizeof(to), "%s.%u", g_path, target);
    (void)file_remove(to);
    for (unsigned i = target; i > 1; i--) {
      snprintf(from, sizeof(from), "%s.%u", g_path, i - 1);
      snprintf(to, sizeof(to), "%s.%u", g_path, i);
      (void)file_remove(to);
      if (file_rename(from, to) != 0 && errno != ENOENT)
        rename_ok = false;
    }
    snprintf(to, sizeof(to), "%s.1", g_path);
    (void)file_remove(to);
    if (file_rename(g_path, to) != 0 && errno != ENOENT)
      rename_ok = false;
  }

  g_file = open_log_file(g_path);
  g_bytes_written = g_file ? file_size(g_file) : 0;
  if (!g_file)
    g_console = true;

  if (target > 0 && g_file) {
    /* Files above the current limit can be left over from a larger setting. */
    for (unsigned n = target + 1; n <= target + 64; n++) {
      snprintf(to, sizeof(to), "%s.%u", g_path, n);
      if (file_remove(to) != 0)
        break;
    }
  }

  return rename_ok && g_file != NULL;
}

#ifndef _WIN32
/**
 * Reopen the active file without rotating it. Used by SIGHUP so logrotate can
 * move the file. On failure the existing handle stays open.
 */
static bool reopen_locked(void) {
  if (!g_path[0])
    return true;
  FILE *new_file = open_log_file(g_path);
  if (!new_file)
    return false;
  if (g_file) {
    (void)fflush(g_file);
    (void)fclose(g_file);
  }
  g_file = new_file;
  g_bytes_written = file_size(new_file);
  g_console = g_stderr_copy;
  return true;
}

#endif

/* Record rendering ------------------------------------------------------- */

static void lw_append(LineWriter *writer, const char *text, size_t length) {
  if (!text || length == 0 || writer->len >= writer->cap - 1)
    return;
  size_t available = writer->cap - 1 - writer->len;
  size_t copy = length < available ? length : available;
  memcpy(writer->data + writer->len, text, copy);
  writer->len += copy;
  writer->data[writer->len] = '\0';
  if (copy < length)
    writer->truncated = true;
}

static void lw_puts(LineWriter *writer, const char *text) {
  lw_append(writer, text, text ? strlen(text) : 0);
}

static void lw_printf(LineWriter *writer, const char *format, ...) {
  if (writer->len >= writer->cap - 1)
    return;
  va_list args;
  va_start(args, format);
  int written = vsnprintf(writer->data + writer->len,
                          writer->cap - writer->len, format, args);
  va_end(args);
  if (written < 0)
    return;
  size_t produced = (size_t)written;
  size_t available = writer->cap - 1 - writer->len;
  if (produced > available) {
    writer->len = writer->cap - 1;
    writer->data[writer->len] = '\0';
    writer->truncated = true;
  } else {
    writer->len += produced;
  }
}

static void append_text_value(LineWriter *writer, const char *text) {
  if (!text)
    return;
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    unsigned char c = *p;
    if (c < 0x20 || c == 0x7f) {
      lw_append(writer, " ", 1);
    } else {
      lw_append(writer, (const char *)p, 1);
    }
  }
}

static void append_json_string(LineWriter *writer, const char *text) {
  lw_append(writer, "\"", 1);
  if (text) {
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
      unsigned char c = *p;
      switch (c) {
      case '"':
        lw_append(writer, "\\\"", 2);
        break;
      case '\\':
        lw_append(writer, "\\\\", 2);
        break;
      case '\b':
        lw_append(writer, "\\b", 2);
        break;
      case '\f':
        lw_append(writer, "\\f", 2);
        break;
      case '\n':
        lw_append(writer, "\\n", 2);
        break;
      case '\r':
        lw_append(writer, "\\r", 2);
        break;
      case '\t':
        lw_append(writer, "\\t", 2);
        break;
      default:
        if (c < 0x20) {
          char escaped[8];
          snprintf(escaped, sizeof(escaped), "\\u%04x", (unsigned)c);
          lw_append(writer, escaped, strlen(escaped));
        } else {
          lw_append(writer, (const char *)p, 1);
        }
        break;
      }
    }
  }
  lw_append(writer, "\"", 1);
}

static const char *path_basename(const char *path) {
  if (!path)
    return "?";
  const char *base = path;
  for (const char *p = path; *p; p++) {
    if (*p == '/' || *p == '\\')
      base = p + 1;
  }
  return base;
}

#ifdef _WIN32
static bool local_time(const time_t *seconds, struct tm *out) {
  return localtime_s(out, seconds) == 0;
}
static bool utc_time(const time_t *seconds, struct tm *out) {
  return gmtime_s(out, seconds) == 0;
}
#else
static bool local_time(const time_t *seconds, struct tm *out) {
  return localtime_r(seconds, out) != NULL;
}
static bool utc_time(const time_t *seconds, struct tm *out) {
  return gmtime_r(seconds, out) != NULL;
}
#endif

static bool compute_offset(const struct tm *local_tm, time_t seconds,
                           int *offset) {
  (void)seconds;
#ifdef _WIN32
  long timezone_seconds = 0;
  _get_timezone(&timezone_seconds);
  int dst = local_tm->tm_isdst > 0 ? 3600 : 0;
  int value = (int)(-timezone_seconds + dst);
#else
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) ||       \
    defined(__DragonFly__) || defined(__NetBSD__) || defined(__OpenBSD__)
  int value = (int)local_tm->tm_gmtoff;
#else
  struct tm local_copy = *local_tm;
  struct tm utc_tm;
  if (!utc_time(&seconds, &utc_tm))
    return false;
  time_t local_epoch = mktime(&local_copy);
  if (local_epoch == (time_t)-1)
    return false;
  utc_tm.tm_isdst = 0;
  time_t utc_epoch = mktime(&utc_tm);
  if (utc_epoch == (time_t)-1)
    return false;
  int value = (int)difftime(local_epoch, utc_epoch);
#endif
#endif
  if (value < -12 * 3600 || value > 14 * 3600)
    return false;
  *offset = value;
  return true;
}

static void format_timestamp(char *out, size_t out_size) {
  struct timespec now;
  if (timespec_get(&now, TIME_UTC) != TIME_UTC) {
    snprintf(out, out_size, "1970-01-01T00:00:00.000Z");
    return;
  }
  time_t seconds = now.tv_sec;
  long milliseconds = now.tv_nsec / 1000000L;
  struct tm local_tm;
  int offset = 0;

  if (local_time(&seconds, &local_tm) &&
      compute_offset(&local_tm, seconds, &offset)) {
    int year = local_tm.tm_year + 1900;
    int month = local_tm.tm_mon + 1;
    int day = local_tm.tm_mday;
    int hour = local_tm.tm_hour;
    int minute = local_tm.tm_min;
    int second = local_tm.tm_sec;
    if (offset == 0) {
      snprintf(out, out_size, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ", year,
               month, day, hour, minute, second, milliseconds);
    } else {
      char sign = offset < 0 ? '-' : '+';
      int absolute = offset < 0 ? -offset : offset;
      snprintf(out, out_size,
               "%04d-%02d-%02dT%02d:%02d:%02d.%03ld%c%02d:%02d", year, month,
               day, hour, minute, second, milliseconds, sign, absolute / 3600,
               (absolute % 3600) / 60);
    }
    return;
  }

  struct tm utc_tm;
  if (utc_time(&seconds, &utc_tm)) {
    snprintf(out, out_size, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
             utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
             utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec, milliseconds);
    return;
  }
  snprintf(out, out_size, "1970-01-01T00:00:00.000Z");
}

static void render_text(LineWriter *writer, const char *timestamp,
                        LogLevel level, const char *category,
                        unsigned long long pid, unsigned long long tid,
                        const LogContextField *context, int context_count,
                        const char *message, const char *file, int line,
                        bool truncated) {
  (void)truncated;
  lw_printf(writer, "%s %-5s %s pid=%llu tid=%llu", timestamp,
            log_level_name(level), category ? category : "app", pid, tid);
  if (context_count > 0) {
    lw_puts(writer, " [");
    for (int i = 0; i < context_count; i++) {
      if (i > 0)
        lw_puts(writer, " ");
      lw_puts(writer, context[i].key);
      lw_puts(writer, "=");
      append_text_value(writer, context[i].value);
    }
    lw_puts(writer, "]");
  }
  lw_printf(writer, " %s:%d ", path_basename(file), line);
  append_text_value(writer, message);
  lw_puts(writer, "\n");
}

static void render_json(LineWriter *writer, const char *timestamp,
                        LogLevel level, const char *category,
                        unsigned long long pid, unsigned long long tid,
                        const LogContextField *context, int context_count,
                        const char *message, const char *file, int line,
                        bool truncated) {
  lw_puts(writer, "{\"ts\":");
  append_json_string(writer, timestamp);
  lw_puts(writer, ",\"level\":");
  append_json_string(writer, log_level_name(level));
  lw_puts(writer, ",\"cat\":");
  append_json_string(writer, category ? category : "app");
  lw_printf(writer, ",\"pid\":%llu,\"tid\":%llu", pid, tid);
  lw_puts(writer, ",\"ctx\":{");
  for (int i = 0; i < context_count; i++) {
    if (i > 0)
      lw_puts(writer, ",");
    append_json_string(writer, context[i].key);
    lw_puts(writer, ":");
    append_json_string(writer, context[i].value);
  }
  lw_puts(writer, "},\"src\":");
  char source[LOG_PATH_MAX + 32];
  snprintf(source, sizeof(source), "%s:%d", path_basename(file), line);
  append_json_string(writer, source);
  lw_puts(writer, ",\"msg\":");
  append_json_string(writer, message);
  if (truncated)
    lw_puts(writer, ",\"truncated\":true");
  lw_puts(writer, "}\n");
}

bool log_render_record(char *out, size_t out_size, const char *timestamp,
                       LogLevel level, const char *category,
                       unsigned long long pid, unsigned long long tid,
                       const char *context, const char *file, int line,
                       const char *message, bool json) {
  if (!out || out_size == 0)
    return false;
  out[0] = '\0';

  LogContextField field;
  const LogContextField *fields = NULL;
  int field_count = 0;
  if (context && context[0]) {
    const char *separator = strchr(context, '=');
    if (!separator || separator == context)
      return false;
    size_t key_length = (size_t)(separator - context);
    if (key_length >= sizeof(field.key))
      return false;
    memcpy(field.key, context, key_length);
    field.key[key_length] = '\0';
    snprintf(field.value, sizeof(field.value), "%s", separator + 1);
    fields = &field;
    field_count = 1;
  }

  LineWriter writer = {.data = out, .cap = out_size, .len = 0,
                       .truncated = false};
  if (json)
    render_json(&writer, timestamp, level, category, pid, tid, fields,
                field_count, message, file, line, false);
  else
    render_text(&writer, timestamp, level, category, pid, tid, fields,
                field_count, message, file, line, false);
  return !writer.truncated;
}

/* Public API ------------------------------------------------------------- */

bool log_init(const LogInitOptions *options) {
  ensure_initialised();
  const char *role =
      options && options->role && options->role[0] ? options->role : "app";

  ResolvedConfig resolved;
  char error[128] = {0};
  resolve_config(role, options ? options->config : NULL, &resolved, error,
                 sizeof(error));

  FILE *file = NULL;
  bool file_ok = true;
  if (resolved.path[0]) {
    file = open_log_file(resolved.path);
    if (!file)
      file_ok = false;
  }
#ifndef _WIN32
  if (file)
    install_reopen_handler();
#endif

  dm_mutex_lock(&g_sink_mutex);
  if (g_file) {
    (void)fflush(g_file);
    (void)fclose(g_file);
  }
  if (g_native) {
    cdm_log_sink_close();
    g_native = false;
  }
  g_file = file;
  snprintf(g_path, sizeof(g_path), "%s", file ? resolved.path : "");
  snprintf(g_role, sizeof(g_role), "%s", role);
  g_bytes_written = file ? file_size(file) : 0;
  g_max_bytes = resolved.max_bytes;
  g_max_files = resolved.max_files;
  g_format = resolved.format;
  g_stderr_copy = resolved.stderr_copy;
  g_console = (file == NULL) || resolved.stderr_copy;
  g_closed = false;
  g_initialized = true;
  g_records_written = 0;
  if (native_sink_requested() && cdm_log_sink_available())
    g_native = cdm_log_sink_open("cdm");
  filter_apply(&resolved.categories);
  dm_mutex_unlock(&g_sink_mutex);

  /* This warning must survive an "error"/"off" filter: the requested file
   * sink is missing, so stderr is the only place the user can see it. */
  if (!file_ok && resolved.path[0])
    fprintf(stderr, "cdm: could not open log file %s; using stderr\n",
            resolved.path);
  if (!resolved.valid)
    LOG_WARN("Invalid log configuration: %s", error);
  return resolved.valid && file_ok;
}

bool log_reconfigure(const LogConfig *config) {
  ensure_initialised();

  dm_mutex_lock(&g_sink_mutex);
  bool initialized = g_initialized;
  bool closed = g_closed;
  char role[sizeof(g_role)];
  snprintf(role, sizeof(role), "%s", g_role);
  dm_mutex_unlock(&g_sink_mutex);

  if (!initialized || closed)
    return initialized && !closed;

  ResolvedConfig resolved;
  char error[128] = {0};
  resolve_config(role, config, &resolved, error, sizeof(error));
  if (!resolved.valid) {
    LOG_WARN("Invalid log configuration: %s; keeping previous settings", error);
    return false;
  }

  dm_mutex_lock(&g_sink_mutex);
  if (g_closed) {
    dm_mutex_unlock(&g_sink_mutex);
    return false;
  }

  /* A reconfigure normally comes from settings, which do not carry the
   * process's console preference. Keep it unless the caller enables it. */
  if (!config || !config->stderr_copy)
    resolved.stderr_copy = g_stderr_copy;

  bool format_rejected = false;
  /* The startup reconfigure may still select the formatter. After the first
   * record, changing text/JSON mid-file is restart-only. */
  if (resolved.format != g_format && g_records_written > 0) {
    resolved.format = g_format;
    format_rejected = true;
  }

  filter_apply(&resolved.categories);
  g_max_bytes = resolved.max_bytes;
  g_max_files = resolved.max_files;
  if (!format_rejected)
    g_format = resolved.format;

  bool sink_ok = true;
  if (resolved.path[0] == '\0') {
    if (g_file) {
      (void)fflush(g_file);
      (void)fclose(g_file);
      g_file = NULL;
    }
    g_path[0] = '\0';
    g_bytes_written = 0;
    g_console = true;
  } else if (g_file && strcmp(resolved.path, g_path) == 0) {
    if (g_bytes_written > g_max_bytes) {
      char warning_path[LOG_PATH_MAX];
      snprintf(warning_path, sizeof(warning_path), "%s", g_path);
      bool rotated = rotate_locked();
      if (!rotated) {
        sink_ok = false;
        if (!g_rotation_warn_active) {
          g_rotation_warn_active = true;
          LOG_WARN("Could not rotate log file %s", warning_path);
          g_rotation_warn_active = false;
        }
      }
    }
  } else {
    FILE *new_file = open_log_file(resolved.path);
    if (!new_file) {
      sink_ok = false;
    } else {
      if (g_file) {
        (void)fflush(g_file);
        (void)fclose(g_file);
      }
      g_file = new_file;
      snprintf(g_path, sizeof(g_path), "%s", resolved.path);
      g_bytes_written = file_size(g_file);
    }
  }

  if (resolved.stderr_copy)
    g_stderr_copy = true;
  g_console = (g_file == NULL) || g_stderr_copy;
#ifndef _WIN32
  if (g_file)
    install_reopen_handler();
#endif
  dm_mutex_unlock(&g_sink_mutex);

  if (format_rejected)
    LOG_WARN("Changing log.format requires a restart; keeping the active "
             "format");
  if (!sink_ok)
    LOG_WARN("Could not open log file %s; keeping the previous sink",
             resolved.path);
  return sink_ok;
}

void log_close(void) {
  ensure_initialised();
  dm_mutex_lock(&g_sink_mutex);
  if (g_file) {
    (void)fflush(g_file);
    (void)fclose(g_file);
    g_file = NULL;
  }
  if (g_native) {
    cdm_log_sink_close();
    g_native = false;
  }
  g_closed = true;
  dm_mutex_unlock(&g_sink_mutex);
}

void log_context_set(const char *key, const char *value) {
  if (!key || !key[0])
    return;
  size_t key_length = strlen(key);
  if (key_length >= LOG_CONTEXT_KEY_MAX)
    key_length = LOG_CONTEXT_KEY_MAX - 1;

  for (int i = 0; i < g_context_count; i++) {
    if (strncmp(g_context[i].key, key, key_length) == 0 &&
        g_context[i].key[key_length] == '\0') {
      snprintf(g_context[i].value, sizeof(g_context[i].value), "%s",
               value ? value : "");
      return;
    }
  }
  if (g_context_count >= LOG_CONTEXT_SLOTS)
    return;
  LogContextField *field = &g_context[g_context_count++];
  memcpy(field->key, key, key_length);
  field->key[key_length] = '\0';
  snprintf(field->value, sizeof(field->value), "%s", value ? value : "");
}

void log_context_clear(void) {
  g_context_count = 0;
  memset(g_context, 0, sizeof(g_context));
}

void log_write(LogLevel level, const char *file, const char *category_override,
               const char *function, int line, const char *fmt, ...) {
  (void)function;
  if (!log_enabled(level, file, category_override))
    return;

  char message[LOG_MESSAGE_MAX + 16];
  message[0] = '\0';
  bool truncated = false;
  if (fmt) {
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(message, LOG_MESSAGE_MAX + 1, fmt, args);
    va_end(args);
    if (written < 0) {
      message[0] = '\0';
    } else if ((size_t)written > LOG_MESSAGE_MAX) {
      truncated = true;
      message[LOG_MESSAGE_MAX] = '\0';
    }
  }
  if (truncated)
    snprintf(message + LOG_MESSAGE_MAX, sizeof(message) - LOG_MESSAGE_MAX,
             "...[truncated]");

  for (char *p = message; *p; p++) {
    if (*p == '\r' || *p == '\n')
      *p = ' ';
  }

  char timestamp[40];
  format_timestamp(timestamp, sizeof(timestamp));
  const char *category = log_category(file, category_override);

  LineWriter writer = {.data = g_line, .cap = sizeof(g_line), .len = 0,
                       .truncated = false};
  g_line[0] = '\0';
  LogFormat format;
  dm_mutex_lock(&g_sink_mutex);
  format = g_format;
  dm_mutex_unlock(&g_sink_mutex);

  if (format == LOG_FORMAT_JSON)
    render_json(&writer, timestamp, level, category, dm_current_process_id(),
                dm_current_thread_id(), g_context, g_context_count, message,
                file, line, truncated);
  else
    render_text(&writer, timestamp, level, category, dm_current_process_id(),
                dm_current_thread_id(), g_context, g_context_count, message,
                file, line, truncated);
  if (writer.truncated)
    truncated = true;

  bool rotation_failed = false;
  char warning_path[LOG_PATH_MAX] = {0};

  dm_mutex_lock(&g_sink_mutex);
  if (g_closed) {
    dm_mutex_unlock(&g_sink_mutex);
    return;
  }

#ifndef _WIN32
  if (g_reopen_requested) {
    g_reopen_requested = 0;
    if (g_path[0])
      (void)reopen_locked();
  }
#endif

  if (g_file && g_max_bytes > 0 && g_bytes_written > 0 &&
      g_bytes_written + writer.len > g_max_bytes) {
    snprintf(warning_path, sizeof(warning_path), "%s", g_path);
    if (!rotate_locked())
      rotation_failed = true;
  }

  if (g_file) {
    size_t written = fwrite(writer.data, 1, writer.len, g_file);
    g_bytes_written += written;
    if (level <= LOG_WARN)
      (void)fflush(g_file);
  }
  if (g_console) {
    (void)fwrite(writer.data, 1, writer.len, stderr);
    if (level <= LOG_WARN)
      (void)fflush(stderr);
  }
  if (g_native)
    cdm_log_sink_write((CdmLogSinkLevel)level, writer.data);
  g_records_written++;
  dm_mutex_unlock(&g_sink_mutex);

  if (rotation_failed && !g_rotation_warn_active) {
    g_rotation_warn_active = true;
    LOG_WARN("Could not rotate log file %s", warning_path);
    g_rotation_warn_active = false;
  }
}
