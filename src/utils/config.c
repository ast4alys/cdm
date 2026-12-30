// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "config.h"
#include "cdm_version.h"
#include "../platform/file_io.h"
#include "../platform/paths.h"
#include "../platform/secrets.h"
#include "../platform/thread.h"
#include "../vendor/cJSON.h"
#include "../vendor/tomlc17.h"
#include "config_schema.h"
#include "config_toml.h"
#include "log.h"
#include "../update/version.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* Marker written to config.toml when the proxy password lives in the
 * keyring. Keep it in sync with docs/config.md. */
#define CDM_PROXY_PASSWORD_KEYRING "@keyring"

/* Generated defaults, ranges, and allowed values live in config_schema.h. */
static const char *const k_ui_theme_choices[] =
    CDM_CONFIG_UI_THEME_CHOICES;
static const char *const k_log_level_choices[] =
    CDM_CONFIG_LOG_LEVEL_CHOICES;
static const char *const k_log_format_choices[] =
    CDM_CONFIG_LOG_FORMAT_CHOICES;
static const char *const k_update_mode_choices[] =
    CDM_CONFIG_UPDATE_MODE_CHOICES;
static const char *const k_update_channel_choices[] =
    CDM_CONFIG_UPDATE_CHANNEL_CHOICES;

static const struct {
  const char *name;
  const char *extensions_key;
  const char *mime_key;
  const char *folder_key;
  ConfigCategoryRule defaults;
} category_rules[CDM_CATEGORY_RULE_COUNT] = {
    {"Videos", "videos_extensions", "videos_mime", "videos_folder",
     {CDM_CONFIG_CATEGORIES_VIDEOS_EXTENSIONS_DEFAULT,
      CDM_CONFIG_CATEGORIES_VIDEOS_MIME_DEFAULT, CDM_CONFIG_CATEGORIES_VIDEOS_FOLDER_DEFAULT}},
    {"Audio", "audio_extensions", "audio_mime", "audio_folder",
     {CDM_CONFIG_CATEGORIES_AUDIO_EXTENSIONS_DEFAULT,
      CDM_CONFIG_CATEGORIES_AUDIO_MIME_DEFAULT, CDM_CONFIG_CATEGORIES_AUDIO_FOLDER_DEFAULT}},
    {"Compressed", "compressed_extensions", "compressed_mime", "compressed_folder",
     {CDM_CONFIG_CATEGORIES_COMPRESSED_EXTENSIONS_DEFAULT,
      CDM_CONFIG_CATEGORIES_COMPRESSED_MIME_DEFAULT, CDM_CONFIG_CATEGORIES_COMPRESSED_FOLDER_DEFAULT}},
    {"Documents", "documents_extensions", "documents_mime", "documents_folder",
     {CDM_CONFIG_CATEGORIES_DOCUMENTS_EXTENSIONS_DEFAULT,
      CDM_CONFIG_CATEGORIES_DOCUMENTS_MIME_DEFAULT, CDM_CONFIG_CATEGORIES_DOCUMENTS_FOLDER_DEFAULT}},
    {"Programs", "programs_extensions", "programs_mime", "programs_folder",
     {CDM_CONFIG_CATEGORIES_PROGRAMS_EXTENSIONS_DEFAULT,
      CDM_CONFIG_CATEGORIES_PROGRAMS_MIME_DEFAULT, CDM_CONFIG_CATEGORIES_PROGRAMS_FOLDER_DEFAULT}},
    {"General / Other", "general_extensions", "general_mime", "general_folder",
     {"",
      "", CDM_CONFIG_CATEGORIES_GENERAL_FOLDER_DEFAULT}},
};

static ConfigCategories g_categories;
static bool g_categories_loaded;

const char *config_category_name(size_t index) {
  return category_rules[index].name;
}

static ConfigCategories default_categories(void) {
  ConfigCategories config = {.auto_route = CDM_CONFIG_CATEGORIES_AUTO_ROUTE_DEFAULT};
  for (size_t i = 0; i < CDM_CATEGORY_RULE_COUNT; i++)
    config.rules[i] = category_rules[i].defaults;
  return config;
}

/* Limit configured subfolders to one portable path component. */
static bool category_folder_valid(const char *folder) {
  size_t len = strlen(folder);
  if (!len)
    return true;
  return folder[0] != ' ' && folder[len - 1] != ' ' &&
         folder[len - 1] != '.' && !strpbrk(folder, "/\\:<>|\"?*");
}

/* Global state (initialised once) */
static int g_max_concurrent = CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_DEFAULT;
static char g_default_dir[1024] = {0};
static int g_retry_max_attempts = CDM_CONFIG_RETRY_MAX_ATTEMPTS_DEFAULT;
static int g_retry_base_delay_sec = CDM_CONFIG_RETRY_BASE_DELAY_SEC_DEFAULT;
static int g_retry_max_delay_sec = CDM_CONFIG_RETRY_MAX_DELAY_SEC_DEFAULT;
static uint64_t g_max_speed_bps =
    CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_DEFAULT;
static ProxyMode g_proxy_mode = PROXY_NONE;
static char g_proxy_url[512];
static char g_proxy_username[128];
static char g_proxy_password[256];
static bool g_proxy_password_managed;
static bool g_proxy_password_from_env;
static int g_max_connections =
    CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_DEFAULT;
static char g_user_agent[256] = CDM_CONFIG_DOWNLOADS_USER_AGENT_DEFAULT;
/* Config reload writes, engine workers read, under g_network_mutex. */
static int g_connect_timeout_sec = CDM_CONFIG_TIMEOUTS_CONNECT_SEC_DEFAULT;
static int g_transfer_timeout_sec = CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_DEFAULT;
/* Daemon scheduler and GUI config writes each run on their process main thread. */
static bool g_allow_shutdown;
static bool g_allow_sleep;
static bool g_allow_command;
/* Daemon-owned; read by the clipboard monitor under the config lock. */
static bool g_clipboard_monitor;
/* Shared config snapshots and reload protect this setting with g_network_mutex. */
static char g_ui_theme[8] = "system";
/* Config reload writes and engine workers read under g_network_mutex. */
static char g_scanner_command[1024];
static char g_scanner_args[2048];
/* Logging settings are applied to the logger after the snapshot swap. */
static char g_log_level[16] = CDM_CONFIG_LOG_LEVEL_DEFAULT;
static char g_log_categories[1024] = CDM_CONFIG_LOG_CATEGORIES_DEFAULT;
static char g_log_format[8] = CDM_CONFIG_LOG_FORMAT_DEFAULT;
static int g_log_max_size_mb = CDM_CONFIG_LOG_MAX_SIZE_MB_DEFAULT;
static int g_log_max_files = CDM_CONFIG_LOG_MAX_FILES_DEFAULT;
/* Update settings are read by the CLI and later the daemon update thread. */
static char g_update_mode[16] = CDM_CONFIG_UPDATE_MODE_DEFAULT;
static char g_update_channel[16] = CDM_CHANNEL;
static int g_update_check_interval_hours =
    CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_DEFAULT;
static char g_update_base_url[512] = CDM_CONFIG_UPDATE_BASE_URL_DEFAULT;
static char g_update_pinned_version[64] =
    CDM_CONFIG_UPDATE_PINNED_VERSION_DEFAULT;
static dm_mutex_t g_network_mutex;
static once_flag g_network_once = ONCE_FLAG_INIT;
/* Bumped whenever a configuration is applied; guarded by g_network_mutex. */
static uint64_t g_config_version = 0;
/* Config path used by the last init/save; guarded by g_network_mutex. */
static char g_config_path[1024] = {0};
/* Last parse/read failure, or empty when the active file is healthy. */
static char g_config_load_error[256] = {0};

static void init_network_mutex(void) { dm_mutex_init(&g_network_mutex); }
static void ensure_network_mutex(void) {
  call_once(&g_network_once, init_network_mutex);
}

static bool write_config_atomic(const DownloadManagerConfig *config,
                                const char *path);
static cJSON *config_json_object(const DownloadManagerConfig *config,
                                 bool include_password);

/* Whether any config has been applied; guarded by g_network_mutex. */
static bool g_config_initialized = false;

/* Bounded string copy: always NUL-terminates and never writes past dst_size. */
static void copy_string(char *dst, size_t dst_size, const char *src) {
  if (dst == NULL || dst_size == 0)
    return;
  snprintf(dst, dst_size, "%s", src != NULL ? src : "");
}

static bool string_fits(const char *value, size_t capacity,
                        size_t max_length) {
  const char *end = memchr(value, '\0', capacity);
  return end != NULL && (size_t)(end - value) <= max_length;
}

static void default_download_dir(char *out, size_t out_size) {
#ifdef _WIN32
  cdm_path_windows_download_dir(out, out_size);
#else
  const char *home = getenv("HOME");
  snprintf(out, out_size, "%s/Downloads", home ? home : ".");
#endif
  file_ensure_directory(out);
}

static void defaults_for(DownloadManagerConfig *config, char *dir,
                         size_t dir_size) {
  memset(config, 0, sizeof(*config));
  config->categories = default_categories();
  default_download_dir(dir, dir_size);
  config->default_download_dir = dir;
  config->max_concurrent_downloads =
      CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_DEFAULT;
  config->retry_max_attempts = CDM_CONFIG_RETRY_MAX_ATTEMPTS_DEFAULT;
  config->retry_base_delay_sec = CDM_CONFIG_RETRY_BASE_DELAY_SEC_DEFAULT;
  config->retry_max_delay_sec = CDM_CONFIG_RETRY_MAX_DELAY_SEC_DEFAULT;
  config->max_speed_bytes_per_sec =
      CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_DEFAULT;
  config->max_connections_per_download =
      CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_DEFAULT;
  snprintf(config->user_agent, sizeof(config->user_agent), "%s",
           CDM_CONFIG_DOWNLOADS_USER_AGENT_DEFAULT);
  config->connect_timeout_sec = CDM_CONFIG_TIMEOUTS_CONNECT_SEC_DEFAULT;
  config->transfer_timeout_sec = CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_DEFAULT;
  snprintf(config->ui_theme, sizeof(config->ui_theme), "%s",
           CDM_CONFIG_UI_THEME_DEFAULT);
  snprintf(config->log_level, sizeof(config->log_level), "%s",
           CDM_CONFIG_LOG_LEVEL_DEFAULT);
  snprintf(config->log_categories, sizeof(config->log_categories), "%s",
           CDM_CONFIG_LOG_CATEGORIES_DEFAULT);
  snprintf(config->log_format, sizeof(config->log_format), "%s",
           CDM_CONFIG_LOG_FORMAT_DEFAULT);
  config->log_max_size_mb = CDM_CONFIG_LOG_MAX_SIZE_MB_DEFAULT;
  config->log_max_files = CDM_CONFIG_LOG_MAX_FILES_DEFAULT;
  snprintf(config->update_mode, sizeof(config->update_mode), "%s",
           CDM_CONFIG_UPDATE_MODE_DEFAULT);
  snprintf(config->update_channel, sizeof(config->update_channel), "%s",
           CDM_CHANNEL);
  config->update_check_interval_hours =
      CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_DEFAULT;
  snprintf(config->update_base_url, sizeof(config->update_base_url), "%s",
           CDM_CONFIG_UPDATE_BASE_URL_DEFAULT);
  snprintf(config->update_pinned_version,
           sizeof(config->update_pinned_version), "%s",
           CDM_CONFIG_UPDATE_PINNED_VERSION_DEFAULT);
}

static void get_config_path(char *out, size_t out_size) {
  cdm_path_config_file(out, out_size);
}

#ifndef CDM_WINDOWS_LIFECYCLE
static void get_legacy_config_path(char *out, size_t out_size) {
  cdm_path_legacy_config_file(out, out_size);
}
#endif

/* Helpers */

static void read_int(toml_datum_t tab, const char *key, int *out) {
  if (tab.type != TOML_TABLE)
    return;
  toml_datum_t d = toml_get(tab, key);
  if (d.type == TOML_INT64)
    *out = (int)d.u.int64;
}

static void read_u64(toml_datum_t tab, const char *key, uint64_t *out) {
  if (tab.type != TOML_TABLE)
    return;
  toml_datum_t d = toml_get(tab, key);
  if (d.type == TOML_INT64)
    *out = (uint64_t)d.u.int64;
}

/* KB/s and MB/s follow the 1024-based speed display in the GUI.
 * Keep the TOML and Rust input implementations in sync through the shared
 * tests/fixtures/speed_limits.txt cases. */
static const struct {
  const char *name;
  uint64_t multiplier;
} speed_units[] = {{"b/s", 1},
                   {"kb/s", 1024},
                   {"mb/s", 1024 * 1024},
                   {"gb/s", 1024 * 1024 * 1024},
                   {"kib/s", 1024},
                   {"mib/s", 1024 * 1024},
                   {"mbps", 1000000 / 8}};

static bool speed_token_is(const char *start, const char *end,
                           const char *lowercase) {
  if ((size_t)(end - start) != strlen(lowercase))
    return false;
  while (start < end) {
    char ch = *start++;
    if (ch >= 'A' && ch <= 'Z')
      ch += 'a' - 'A';
    if (ch != *lowercase++)
      return false;
  }
  return true;
}

static bool speed_space(char ch) {
  return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

static bool speed_digit(char ch) { return ch >= '0' && ch <= '9'; }

static bool parse_speed_limit(const char *start, size_t length, uint64_t *out) {
  const char *end = start + length;
  const uint64_t cap = CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_MAX;
  while (start < end && speed_space(*start))
    ++start;
  while (end > start && speed_space(end[-1]))
    --end;
  if (speed_token_is(start, end, "unlimited")) {
    *out = 0;
    return true;
  }

  const char *cursor = start;
  uint64_t whole = 0;
  while (cursor < end && speed_digit(*cursor)) {
    whole = whole * 10 + (unsigned)(*cursor++ - '0');
    if (whole > cap)
      return false;
  }
  bool has_whole = cursor > start;
  const char *fraction = cursor;
  const char *fraction_end = cursor;
  if (cursor < end && *cursor == '.') {
    fraction = ++cursor;
    while (cursor < end && speed_digit(*cursor))
      ++cursor;
    fraction_end = cursor;
    if (fraction == fraction_end)
      return false;
  } else if (!has_whole) {
    return false;
  }

  while (cursor < end && speed_space(*cursor))
    ++cursor;
  uint64_t multiplier = 1; /* A unitless integer is a legacy byte rate. */
  if (cursor == end) {
    if (fraction != fraction_end)
      return false;
  } else {
    multiplier = 0;
    for (size_t i = 0; i < sizeof(speed_units) / sizeof(speed_units[0]); ++i)
      if (speed_token_is(cursor, end, speed_units[i].name)) {
        multiplier = speed_units[i].multiplier;
        break;
      }
    if (multiplier == 0)
      return false;
  }

  /* Multiply decimal digits from right to left. The carry is the whole-byte
   * part of the fraction, and the discarded digits flag sub-byte precision. */
  uint64_t carry = 0;
  bool remainder = false;
  while (fraction_end > fraction) {
    uint64_t product = (unsigned)(*--fraction_end - '0') * multiplier + carry;
    remainder |= product % 10 != 0;
    carry = product / 10;
  }
  uint64_t bytes = whole * multiplier + carry;
  if (bytes > cap || (remainder && (bytes == 0 || bytes == cap)))
    return false;
  *out = bytes;
  return true;
}

static void format_speed_limit(uint64_t bytes, char *out, size_t size) {
  static const char *const names[] = {"B/s", "KB/s", "MB/s", "GB/s"};
  uint64_t scaled = bytes * 100;
  if (bytes == 0) {
    snprintf(out, size, "0");
    return;
  }
  size_t unit = 0;
  uint64_t amount = scaled;
  uint64_t multiplier = 1024;
  for (size_t i = 1; i < sizeof(names) / sizeof(names[0]) && bytes >= multiplier;
       ++i, multiplier *= 1024) {
    if (scaled % multiplier == 0) {
      unit = i;
      amount = scaled / multiplier;
    }
  }
  unsigned long long whole = amount / 100;
  unsigned fraction = (unsigned)(amount % 100);
  if (fraction == 0)
    snprintf(out, size, "%llu %s", whole, names[unit]);
  else if (fraction % 10 == 0)
    snprintf(out, size, "%llu.%u %s", whole, fraction / 10, names[unit]);
  else
    snprintf(out, size, "%llu.%02u %s", whole, fraction, names[unit]);
}

static void read_bool(toml_datum_t tab, const char *key, bool *out) {
  if (tab.type != TOML_TABLE)
    return;
  toml_datum_t value = toml_get(tab, key);
  if (value.type == TOML_BOOLEAN)
    *out = value.u.boolean;
}

static void read_string(toml_datum_t tab, const char *key, char *out,
                        size_t out_size) {
  if (tab.type != TOML_TABLE)
    return;
  toml_datum_t d = toml_get(tab, key);
  if (d.type == TOML_STRING) {
    copy_string(out, out_size, d.u.str.ptr);
    /* tomlc17 owns the string memory; freed via toml_free() */
  }
}

static bool value_in_choices(const char *value, const char *const *choices,
                             size_t count) {
  for (size_t i = 0; i < count; i++)
    if (strcmp(value, choices[i]) == 0)
      return true;
  return false;
}

static bool proxy_url_valid(const char *url) {
  if (!url || !isalpha((unsigned char)url[0]))
    return false;
  const char *separator = strstr(url, "://");
  if (!separator || separator == url)
    return false;
  for (const char *p = url; p < separator; p++)
    if (!isalnum((unsigned char)*p) && *p != '+' && *p != '-' && *p != '.')
      return false;
  const char *host = separator + 3;
  if (!*host || *host == ':' || *host == '/' || *host == '?' || *host == '#')
    return false;
  for (const char *p = host; *p; p++) {
    if (isspace((unsigned char)*p) || (unsigned char)*p < 32 || *p == '@')
      return false;
    if (*p == '/' || *p == '?' || *p == '#')
      break;
  }
  return true;
}

static bool default_dir_is_usable(const char *path) {
  if (!path || path[0] == '\0')
    return false;

#ifdef _WIN32
  return cdm_path_windows_download_dir_allowed(path);
#else
  const char *home = getenv("HOME");
  if (!home || home[0] == '\0')
    return false;

  size_t home_len = strlen(home);
  if (strncmp(path, home, home_len) != 0)
    return false;
  if (path[home_len] != '\0' && path[home_len] != '/')
    return false;

  if (file_ensure_directory(path) != 0)
    return false;

  char *resolved = realpath(path, NULL);
  if (!resolved)
    return false;
  free(resolved);
  return true;
#endif
}

/* Public API */

static void clamp_config(DownloadManagerConfig *config) {
  if (config->max_concurrent_downloads < CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MIN)
    config->max_concurrent_downloads =
        CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MIN;
  if (config->max_concurrent_downloads > CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MAX)
    config->max_concurrent_downloads =
        CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MAX;
  if (config->retry_max_attempts < CDM_CONFIG_RETRY_MAX_ATTEMPTS_MIN)
    config->retry_max_attempts = CDM_CONFIG_RETRY_MAX_ATTEMPTS_MIN;
  if (config->retry_max_attempts > CDM_CONFIG_RETRY_MAX_ATTEMPTS_MAX)
    config->retry_max_attempts = CDM_CONFIG_RETRY_MAX_ATTEMPTS_MAX;
  if (config->retry_base_delay_sec < CDM_CONFIG_RETRY_BASE_DELAY_SEC_MIN)
    config->retry_base_delay_sec = CDM_CONFIG_RETRY_BASE_DELAY_SEC_MIN;
  if (config->retry_base_delay_sec > CDM_CONFIG_RETRY_BASE_DELAY_SEC_MAX)
    config->retry_base_delay_sec = CDM_CONFIG_RETRY_BASE_DELAY_SEC_MAX;
  if (config->retry_max_delay_sec < config->retry_base_delay_sec)
    config->retry_max_delay_sec = config->retry_base_delay_sec;
  if (config->retry_max_delay_sec > CDM_CONFIG_RETRY_MAX_DELAY_SEC_MAX)
    config->retry_max_delay_sec = CDM_CONFIG_RETRY_MAX_DELAY_SEC_MAX;
  if (config->max_connections_per_download <
      CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MIN)
    config->max_connections_per_download =
        CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MIN;
  if (config->max_connections_per_download >
      CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MAX)
    config->max_connections_per_download =
        CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MAX;
  if (config->max_speed_bytes_per_sec >
      (uint64_t)CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_MAX)
    config->max_speed_bytes_per_sec =
        (uint64_t)CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_MAX;
  if (!config->user_agent[0])
    copy_string(config->user_agent, sizeof(config->user_agent),
                CDM_CONFIG_DOWNLOADS_USER_AGENT_DEFAULT);
  if (config->connect_timeout_sec < CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MIN)
    config->connect_timeout_sec = CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MIN;
  if (config->connect_timeout_sec > CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MAX)
    config->connect_timeout_sec = CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MAX;
  if (config->transfer_timeout_sec < CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MIN)
    config->transfer_timeout_sec = CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MIN;
  if (config->transfer_timeout_sec > CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MAX)
    config->transfer_timeout_sec = CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MAX;
  if (config->log_max_size_mb < CDM_CONFIG_LOG_MAX_SIZE_MB_MIN)
    config->log_max_size_mb = CDM_CONFIG_LOG_MAX_SIZE_MB_MIN;
  if (config->log_max_size_mb > CDM_CONFIG_LOG_MAX_SIZE_MB_MAX)
    config->log_max_size_mb = CDM_CONFIG_LOG_MAX_SIZE_MB_MAX;
  if (config->log_max_files < CDM_CONFIG_LOG_MAX_FILES_MIN)
    config->log_max_files = CDM_CONFIG_LOG_MAX_FILES_MIN;
  if (config->log_max_files > CDM_CONFIG_LOG_MAX_FILES_MAX)
    config->log_max_files = CDM_CONFIG_LOG_MAX_FILES_MAX;
  if (config->update_check_interval_hours <
      CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MIN)
    config->update_check_interval_hours =
        CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MIN;
  if (config->update_check_interval_hours >
      CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MAX)
    config->update_check_interval_hours =
        CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MAX;
}

/**
 * Publish a complete configuration under one lock and bump the version.
 * Readers always observe one consistent snapshot, never a half-applied file.
 */
static void apply_config(const char *path,
                         const DownloadManagerConfig *config) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  g_categories = config->categories;
  g_categories_loaded = true;
  g_max_concurrent = config->max_concurrent_downloads;
  copy_string(g_default_dir, sizeof(g_default_dir),
              config->default_download_dir);
  g_retry_max_attempts = config->retry_max_attempts;
  g_retry_base_delay_sec = config->retry_base_delay_sec;
  g_retry_max_delay_sec = config->retry_max_delay_sec;
  g_max_speed_bps = config->max_speed_bytes_per_sec;
  g_allow_shutdown = config->allow_shutdown;
  g_allow_sleep = config->allow_sleep;
  g_allow_command = config->allow_command;
  g_clipboard_monitor = config->clipboard_monitor;
  copy_string(g_ui_theme, sizeof(g_ui_theme), config->ui_theme);
  copy_string(g_scanner_command, sizeof(g_scanner_command),
              config->scanner_command);
  copy_string(g_scanner_args, sizeof(g_scanner_args), config->scanner_args);
  copy_string(g_log_level, sizeof(g_log_level), config->log_level);
  copy_string(g_log_categories, sizeof(g_log_categories),
              config->log_categories);
  copy_string(g_log_format, sizeof(g_log_format), config->log_format);
  g_log_max_size_mb = config->log_max_size_mb;
  g_log_max_files = config->log_max_files;
  copy_string(g_update_mode, sizeof(g_update_mode), config->update_mode);
  copy_string(g_update_channel, sizeof(g_update_channel),
              config->update_channel);
  g_update_check_interval_hours = config->update_check_interval_hours;
  copy_string(g_update_base_url, sizeof(g_update_base_url),
              config->update_base_url);
  copy_string(g_update_pinned_version, sizeof(g_update_pinned_version),
              config->update_pinned_version);
  g_proxy_mode = config->proxy_mode;
  copy_string(g_proxy_url, sizeof(g_proxy_url), config->proxy_url);
  copy_string(g_proxy_username, sizeof(g_proxy_username),
              config->proxy_username);
  copy_string(g_proxy_password, sizeof(g_proxy_password),
              config->proxy_password);
  g_proxy_password_managed = config->proxy_password_managed;
  g_proxy_password_from_env = config->proxy_password_from_env;
  g_max_connections = config->max_connections_per_download;
  copy_string(g_user_agent, sizeof(g_user_agent), config->user_agent);
  g_connect_timeout_sec = config->connect_timeout_sec;
  g_transfer_timeout_sec = config->transfer_timeout_sec;
  if (path)
    copy_string(g_config_path, sizeof(g_config_path), path);
  g_config_version++;
  g_config_initialized = true;
  dm_mutex_unlock(&g_network_mutex);

  LogConfig log_config = {
      .level = config->log_level,
      .categories = config->log_categories,
      .file = NULL,
      .format = config->log_format,
      .max_bytes = (unsigned long long)config->log_max_size_mb * 1024ULL * 1024ULL,
      .max_files = (unsigned)config->log_max_files,
      .stderr_copy = false,
  };
  (void)log_reconfigure(&log_config);
}

typedef enum {
  CONFIG_READ_OK,
  CONFIG_READ_MISSING,
  CONFIG_READ_INVALID,
} ConfigReadResult;

/**
 * Parse a TOML file into `loaded` without touching the live snapshot.
 * `loaded` starts from compiled defaults and is clamped after parsing.
 */
static ConfigReadResult config_read_file(const char *path,
                                         DownloadManagerConfig *loaded,
                                         char *directory,
                                         size_t directory_size, char *error,
                                         size_t error_size,
                                         int *file_version) {
  defaults_for(loaded, directory, directory_size);
  if (error && error_size)
    error[0] = '\0';
  if (file_version)
    *file_version = 0;

  FILE *fp = file_fopen(path, "r");
  if (!fp) {
#ifdef _WIN32
    if (errno != ENOENT) {
      if (error && error_size)
        snprintf(error, error_size, "Could not open config: %s", strerror(errno));
      return CONFIG_READ_INVALID;
    }
#endif
    return CONFIG_READ_MISSING;
  }

  toml_result_t result = toml_parse_file(fp);
  fclose(fp);
  if (!result.ok) {
    if (error && error_size)
      snprintf(error, error_size, "%s", result.errmsg);
    return CONFIG_READ_INVALID;
  }

  toml_datum_t root = result.toptab;

  /* A missing marker is legacy (version 0); a newer marker is refused rather
   * than loaded with guessed semantics. */
  int version = 0;
  toml_datum_t version_datum = toml_get(root, "config_version");
  if (version_datum.type == TOML_INT64) {
    if (version_datum.u.int64 < 0 || version_datum.u.int64 > INT_MAX) {
      if (error && error_size)
        snprintf(error, error_size, "config_version is out of range");
      toml_free(result);
      return CONFIG_READ_INVALID;
    }
    version = (int)version_datum.u.int64;
  } else if (version_datum.type != TOML_UNKNOWN) {
    if (error && error_size)
      snprintf(error, error_size, "config_version must be an integer");
    toml_free(result);
    return CONFIG_READ_INVALID;
  }
  if (version > CDM_CONFIG_SCHEMA_VERSION) {
    if (error && error_size)
      snprintf(error, error_size,
               "config_version %d is newer than supported version %d", version,
               CDM_CONFIG_SCHEMA_VERSION);
    toml_free(result);
    return CONFIG_READ_INVALID;
  }

  toml_datum_t categories = toml_get(root, "categories");
  read_bool(categories, "auto_route", &loaded->categories.auto_route);
  for (size_t i = 0; i < CDM_CATEGORY_RULE_COUNT; i++) {
    ConfigCategoryRule *rule = &loaded->categories.rules[i];
    if (i + 1 < CDM_CATEGORY_RULE_COUNT) {
      read_string(categories, category_rules[i].extensions_key, rule->extensions, sizeof(rule->extensions));
      read_string(categories, category_rules[i].mime_key, rule->mime, sizeof(rule->mime));
    }
    read_string(categories, category_rules[i].folder_key, rule->folder, sizeof(rule->folder));
    if (!category_folder_valid(rule->folder))
      copy_string(rule->folder, sizeof(rule->folder), category_rules[i].defaults.folder);
  }

  toml_datum_t downloads = toml_get(root, "downloads");
  read_int(downloads, "max_concurrent", &loaded->max_concurrent_downloads);
  read_int(downloads, "max_connections_per_download",
           &loaded->max_connections_per_download);
  read_string(downloads, "user_agent", loaded->user_agent,
              sizeof(loaded->user_agent));
  char configured_default_dir[1024] = {0};
  read_string(downloads, "default_directory", configured_default_dir,
              sizeof(configured_default_dir));
  if (configured_default_dir[0] != '\0' &&
      default_dir_is_usable(configured_default_dir)) {
    copy_string(directory, directory_size, configured_default_dir);
  } else if (configured_default_dir[0] != '\0') {
    LOG_WARN("Ignoring invalid default_directory '%s'; using '%s'",
             configured_default_dir, directory);
  }

  toml_datum_t retry = toml_get(root, "retry");
  read_int(retry, "max_attempts", &loaded->retry_max_attempts);
  read_int(retry, "base_delay_sec", &loaded->retry_base_delay_sec);
  read_int(retry, "max_delay_sec", &loaded->retry_max_delay_sec);

  toml_datum_t throttle = toml_get(root, "throttle");
  toml_datum_t max_speed = toml_get(throttle, "max_speed");
  if (max_speed.type == TOML_UNKNOWN) {
    read_u64(throttle, "max_speed_bytes_per_sec",
             &loaded->max_speed_bytes_per_sec);
  } else if (max_speed.type != TOML_STRING ||
             !parse_speed_limit(max_speed.u.str.ptr, (size_t)max_speed.u.str.len,
                                &loaded->max_speed_bytes_per_sec)) {
    if (error && error_size)
      snprintf(error, error_size,
               "throttle.max_speed must be a string with a valid speed from "
               "1 B/s to %d B/s, or \"0\" for unlimited",
               CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_MAX);
    toml_free(result);
    return CONFIG_READ_INVALID;
  }

  toml_datum_t actions = toml_get(root, "post_actions");
  read_bool(actions, "allow_shutdown", &loaded->allow_shutdown);
  read_bool(actions, "allow_sleep", &loaded->allow_sleep);
  read_bool(actions, "allow_command", &loaded->allow_command);

  toml_datum_t ui = toml_get(root, "ui");
  read_bool(ui, "clipboard_monitor", &loaded->clipboard_monitor);
  char ui_theme[8] = {0};
  read_string(ui, "theme", ui_theme, sizeof(ui_theme));
  if (value_in_choices(ui_theme, k_ui_theme_choices,
                       sizeof(k_ui_theme_choices) /
                           sizeof(k_ui_theme_choices[0])))
    copy_string(loaded->ui_theme, sizeof(loaded->ui_theme), ui_theme);

  toml_datum_t security = toml_get(root, "security");
  read_string(security, "scanner_command", loaded->scanner_command,
              sizeof(loaded->scanner_command));
  read_string(security, "scanner_args", loaded->scanner_args,
              sizeof(loaded->scanner_args));

  toml_datum_t timeouts = toml_get(root, "timeouts");
  read_int(timeouts, "connect_sec", &loaded->connect_timeout_sec);
  read_int(timeouts, "transfer_sec", &loaded->transfer_timeout_sec);

  toml_datum_t log_table = toml_get(root, "log");
  char log_level[sizeof(loaded->log_level)] = {0};
  read_string(log_table, "level", log_level, sizeof(log_level));
  if (log_level[0] &&
      value_in_choices(log_level, k_log_level_choices,
                       sizeof(k_log_level_choices) /
                           sizeof(k_log_level_choices[0]))) {
    copy_string(loaded->log_level, sizeof(loaded->log_level), log_level);
  } else if (log_level[0]) {
    LOG_WARN("Invalid log level '%s'; using '%s'", log_level,
             loaded->log_level);
  }
  char log_categories[sizeof(loaded->log_categories)] = {0};
  read_string(log_table, "categories", log_categories,
              sizeof(log_categories));
  if (log_filter_valid(log_categories)) {
    copy_string(loaded->log_categories, sizeof(loaded->log_categories),
                log_categories);
  } else {
    LOG_WARN("Invalid log.categories; ignoring the filter");
  }
  char log_format[sizeof(loaded->log_format)] = {0};
  read_string(log_table, "format", log_format, sizeof(log_format));
  if (log_format[0] &&
      value_in_choices(log_format, k_log_format_choices,
                       sizeof(k_log_format_choices) /
                           sizeof(k_log_format_choices[0]))) {
    copy_string(loaded->log_format, sizeof(loaded->log_format), log_format);
  } else if (log_format[0]) {
    LOG_WARN("Invalid log format '%s'; using '%s'", log_format,
             loaded->log_format);
  }
  read_int(log_table, "max_size_mb", &loaded->log_max_size_mb);
  read_int(log_table, "max_files", &loaded->log_max_files);

  toml_datum_t update = toml_get(root, "update");
  char update_mode[sizeof(loaded->update_mode)] = {0};
  read_string(update, "mode", update_mode, sizeof(update_mode));
  if (update_mode[0] &&
      value_in_choices(update_mode, k_update_mode_choices,
                       sizeof(k_update_mode_choices) /
                           sizeof(k_update_mode_choices[0]))) {
    copy_string(loaded->update_mode, sizeof(loaded->update_mode), update_mode);
  } else if (update_mode[0]) {
    LOG_WARN("Invalid update mode '%s'; using '%s'", update_mode,
             loaded->update_mode);
  }
  char update_channel[sizeof(loaded->update_channel)] = {0};
  read_string(update, "channel", update_channel, sizeof(update_channel));
  if (update_channel[0] &&
      value_in_choices(update_channel, k_update_channel_choices,
                       sizeof(k_update_channel_choices) /
                           sizeof(k_update_channel_choices[0]))) {
    copy_string(loaded->update_channel, sizeof(loaded->update_channel),
                update_channel);
  } else if (update_channel[0]) {
    LOG_WARN("Invalid update channel '%s'; using '%s'", update_channel,
             loaded->update_channel);
  }
  read_int(update, "check_interval_hours",
           &loaded->update_check_interval_hours);
  read_string(update, "base_url", loaded->update_base_url,
              sizeof(loaded->update_base_url));
  read_string(update, "pinned_version", loaded->update_pinned_version,
              sizeof(loaded->update_pinned_version));
  if (loaded->update_pinned_version[0] &&
      !cdm_semver_valid(loaded->update_pinned_version)) {
    LOG_WARN("Invalid update.pinned_version '%s'; ignoring the pin",
             loaded->update_pinned_version);
    loaded->update_pinned_version[0] = '\0';
  }

  toml_datum_t proxy = toml_get(root, "proxy");
  ProxyMode proxy_mode = PROXY_NONE;
  char proxy_url[sizeof(loaded->proxy_url)] = {0};
  char proxy_username[sizeof(loaded->proxy_username)] = {0};
  char proxy_password[sizeof(loaded->proxy_password)] = {0};
  bool password_managed = false;
  bool password_from_env = false;
  if (proxy.type == TOML_TABLE) {
    toml_datum_t mode = toml_get(proxy, "mode");
    if (mode.type == TOML_INT64) {
      if (mode.u.int64 >= CDM_CONFIG_PROXY_MODE_MIN &&
          mode.u.int64 <= CDM_CONFIG_PROXY_MODE_MAX)
        proxy_mode = (ProxyMode)mode.u.int64;
      else
        LOG_WARN("Invalid proxy mode; using no proxy");
    }
    read_string(proxy, "url", proxy_url, sizeof(proxy_url));
    read_string(proxy, "username", proxy_username, sizeof(proxy_username));
    read_string(proxy, "password", proxy_password, sizeof(proxy_password));
    if (strcmp(proxy_password, CDM_PROXY_PASSWORD_KEYRING) == 0) {
      password_managed = true;
      proxy_password[0] = '\0';
      int secret =
          cdm_secret_load(CDM_SECRET_PROXY_PASSWORD, proxy_password,
                          sizeof(proxy_password));
      if (secret != 0) {
        const char *fallback = cdm_secret_env_fallback(
            CDM_SECRET_PROXY_PASSWORD);
        if (fallback && fallback[0]) {
          copy_string(proxy_password, sizeof(proxy_password), fallback);
          password_from_env = true;
        }
      }
    }
    if (proxy_mode != PROXY_NONE && !proxy_url_valid(proxy_url)) {
      LOG_WARN("Proxy URL needs a scheme and host; using no proxy");
      proxy_mode = PROXY_NONE;
    }
  }
  loaded->proxy_mode = proxy_mode;
  copy_string(loaded->proxy_url, sizeof(loaded->proxy_url), proxy_url);
  copy_string(loaded->proxy_username, sizeof(loaded->proxy_username),
              proxy_username);
  copy_string(loaded->proxy_password, sizeof(loaded->proxy_password),
              proxy_password);
  loaded->proxy_password_managed = password_managed;
  loaded->proxy_password_from_env = password_from_env;
  loaded->proxy_password_changed = false;
  loaded->proxy_password_cleared = false;

  toml_free(result);
  clamp_config(loaded);
  if (file_version)
    *file_version = version;
  return CONFIG_READ_OK;
}

static void set_load_error(const char *error) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  snprintf(g_config_load_error, sizeof(g_config_load_error), "%s",
           error ? error : "");
  dm_mutex_unlock(&g_network_mutex);
}

void config_init(const char *path) {
  char resolved_path[1024];
#ifndef CDM_WINDOWS_LIFECYCLE
  const bool explicit_path = path != NULL;
#endif
  if (!path) {
    get_config_path(resolved_path, sizeof(resolved_path));
    path = resolved_path;
  }

  char directory[1024];
  DownloadManagerConfig loaded;
  char error[256] = {0};
  int file_version = 0;
  ConfigReadResult result =
      config_read_file(path, &loaded, directory, sizeof(directory), error,
                       sizeof(error), &file_version);
#ifndef CDM_WINDOWS_LIFECYCLE
  bool migrated = false;
  if (result == CONFIG_READ_MISSING && !explicit_path) {
    char legacy[1024];
    get_legacy_config_path(legacy, sizeof(legacy));
    if (access(legacy, F_OK) == 0) {
      result = config_read_file(legacy, &loaded, directory, sizeof(directory),
                                error, sizeof(error), &file_version);
      migrated = result == CONFIG_READ_OK;
    }
  }

#endif

  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  const bool initialized = g_config_initialized;
  dm_mutex_unlock(&g_network_mutex);

  if (result == CONFIG_READ_OK) {
    set_load_error("");
    apply_config(path, &loaded);
    LOG_INFO("Loaded config from %s", path);
#ifndef CDM_WINDOWS_LIFECYCLE
    /* The writer migrates the parsed document and adds the version marker. */
    if (!explicit_path &&
        (migrated || file_version < CDM_CONFIG_SCHEMA_VERSION) &&
        write_config_atomic(&loaded, path))
      LOG_INFO("Migrated settings to %s (config_version %d)", path,
               CDM_CONFIG_SCHEMA_VERSION);
#endif
    return;
  }

  if (result == CONFIG_READ_INVALID && initialized) {
    set_load_error(error);
    LOG_WARN("Config file %s failed to parse (%s); keeping the last applied "
             "configuration",
             path, error);
    return;
  }

  if (result == CONFIG_READ_INVALID)
    LOG_WARN("Config file %s failed to parse (%s), using defaults", path,
             error);
  else
    LOG_INFO("No config file at %s, using defaults", path);
  set_load_error(result == CONFIG_READ_INVALID ? error : "");
  apply_config(path, &loaded);
}

bool config_check_file(const char *path, char *error, size_t error_size) {
  char resolved[1024];
  if (!path) {
    get_config_path(resolved, sizeof(resolved));
    path = resolved;
  }
  char directory[1024];
  DownloadManagerConfig loaded;
  char message[256] = {0};
  int file_version = 0;
  ConfigReadResult result =
      config_read_file(path, &loaded, directory, sizeof(directory), message,
                       sizeof(message), &file_version);
  if (result == CONFIG_READ_INVALID) {
    if (error && error_size)
      snprintf(error, error_size, "%s", message);
    return false;
  }
  if (error && error_size)
    error[0] = '\0';
  return true;
}

void config_last_error(char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  snprintf(out, out_size, "%s", g_config_load_error);
  dm_mutex_unlock(&g_network_mutex);
}

uint64_t config_version(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  uint64_t version = g_config_version;
  dm_mutex_unlock(&g_network_mutex);
  return version;
}

int config_schema_version(void) { return CDM_CONFIG_SCHEMA_VERSION; }

void config_get_file_path(char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  if (g_config_path[0] != '\0')
    copy_string(out, out_size, g_config_path);
  else
    get_config_path(out, out_size);
  dm_mutex_unlock(&g_network_mutex);
}

int config_get_max_concurrent_downloads(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  int value = g_max_concurrent;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

const char *config_get_default_download_dir(void) {
  /* Returned pointer remains valid until the next successful config apply. */
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  const char *value = g_default_dir;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

int config_get_retry_max_attempts(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  int value = g_retry_max_attempts;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

int config_get_retry_base_delay_sec(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  int value = g_retry_base_delay_sec;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

int config_get_retry_max_delay_sec(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  int value = g_retry_max_delay_sec;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

uint64_t config_get_max_speed_bytes_per_sec(void) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  uint64_t value = g_max_speed_bps;
  dm_mutex_unlock(&g_network_mutex);
  return value;
}

bool config_post_action_enabled(const char *action) {
  if (!action)
    return false;
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  bool enabled = strcmp(action, "shutdown") == 0   ? g_allow_shutdown
                 : strcmp(action, "sleep") == 0    ? g_allow_sleep
                 : strcmp(action, "command") == 0  ? g_allow_command
                                                   : false;
  dm_mutex_unlock(&g_network_mutex);
  return enabled;
}

void config_get_categories(ConfigCategories *out) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  *out = g_categories_loaded ? g_categories : default_categories();
  dm_mutex_unlock(&g_network_mutex);
}

void config_get(DownloadManagerConfig *out) {
  if (!out)
    return;
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  out->categories = g_categories_loaded ? g_categories : default_categories();
  out->max_concurrent_downloads = g_max_concurrent;
  out->default_download_dir = g_default_dir;
  out->retry_max_attempts = g_retry_max_attempts;
  out->retry_base_delay_sec = g_retry_base_delay_sec;
  out->retry_max_delay_sec = g_retry_max_delay_sec;
  out->max_speed_bytes_per_sec = g_max_speed_bps;
  out->allow_shutdown = g_allow_shutdown;
  out->allow_sleep = g_allow_sleep;
  out->allow_command = g_allow_command;
  out->clipboard_monitor = g_clipboard_monitor;
  copy_string(out->ui_theme, sizeof(out->ui_theme), g_ui_theme);
  copy_string(out->scanner_command, sizeof(out->scanner_command),
              g_scanner_command);
  copy_string(out->scanner_args, sizeof(out->scanner_args), g_scanner_args);
  out->proxy_mode = g_proxy_mode;
  copy_string(out->proxy_url, sizeof(out->proxy_url), g_proxy_url);
  copy_string(out->proxy_username, sizeof(out->proxy_username),
              g_proxy_username);
  copy_string(out->proxy_password, sizeof(out->proxy_password),
              g_proxy_password);
  out->proxy_password_managed = g_proxy_password_managed;
  out->proxy_password_from_env = g_proxy_password_from_env;
  out->proxy_password_changed = false;
  out->proxy_password_cleared = false;
  out->max_connections_per_download = g_max_connections;
  copy_string(out->user_agent, sizeof(out->user_agent), g_user_agent);
  out->connect_timeout_sec = g_connect_timeout_sec;
  out->transfer_timeout_sec = g_transfer_timeout_sec;
  copy_string(out->log_level, sizeof(out->log_level), g_log_level);
  copy_string(out->log_categories, sizeof(out->log_categories),
              g_log_categories);
  copy_string(out->log_format, sizeof(out->log_format), g_log_format);
  out->log_max_size_mb = g_log_max_size_mb;
  out->log_max_files = g_log_max_files;
  copy_string(out->update_mode, sizeof(out->update_mode), g_update_mode);
  copy_string(out->update_channel, sizeof(out->update_channel),
              g_update_channel);
  out->update_check_interval_hours = g_update_check_interval_hours;
  copy_string(out->update_base_url, sizeof(out->update_base_url),
              g_update_base_url);
  copy_string(out->update_pinned_version, sizeof(out->update_pinned_version),
              g_update_pinned_version);
  dm_mutex_unlock(&g_network_mutex);
}

/**
 * Copy a fully owned snapshot, including the default directory string. The
 * caller-owned buffer keeps `default_download_dir` valid after the lock is
 * released, which `config_get()` cannot guarantee because it points at the
 * shared buffer.
 */
static void config_snapshot(DownloadManagerConfig *out, char *directory,
                            size_t directory_size) {
  ensure_network_mutex();
  dm_mutex_lock(&g_network_mutex);
  copy_string(directory, directory_size, g_default_dir);
  out->default_download_dir = directory;
  out->categories = g_categories_loaded ? g_categories : default_categories();
  out->max_concurrent_downloads = g_max_concurrent;
  out->retry_max_attempts = g_retry_max_attempts;
  out->retry_base_delay_sec = g_retry_base_delay_sec;
  out->retry_max_delay_sec = g_retry_max_delay_sec;
  out->max_speed_bytes_per_sec = g_max_speed_bps;
  out->allow_shutdown = g_allow_shutdown;
  out->allow_sleep = g_allow_sleep;
  out->allow_command = g_allow_command;
  out->clipboard_monitor = g_clipboard_monitor;
  copy_string(out->ui_theme, sizeof(out->ui_theme), g_ui_theme);
  copy_string(out->scanner_command, sizeof(out->scanner_command),
              g_scanner_command);
  copy_string(out->scanner_args, sizeof(out->scanner_args), g_scanner_args);
  out->proxy_mode = g_proxy_mode;
  copy_string(out->proxy_url, sizeof(out->proxy_url), g_proxy_url);
  copy_string(out->proxy_username, sizeof(out->proxy_username),
              g_proxy_username);
  copy_string(out->proxy_password, sizeof(out->proxy_password),
              g_proxy_password);
  out->proxy_password_managed = g_proxy_password_managed;
  out->proxy_password_from_env = g_proxy_password_from_env;
  out->proxy_password_changed = false;
  out->proxy_password_cleared = false;
  out->max_connections_per_download = g_max_connections;
  copy_string(out->user_agent, sizeof(out->user_agent), g_user_agent);
  out->connect_timeout_sec = g_connect_timeout_sec;
  out->transfer_timeout_sec = g_transfer_timeout_sec;
  copy_string(out->log_level, sizeof(out->log_level), g_log_level);
  copy_string(out->log_categories, sizeof(out->log_categories),
              g_log_categories);
  copy_string(out->log_format, sizeof(out->log_format), g_log_format);
  out->log_max_size_mb = g_log_max_size_mb;
  out->log_max_files = g_log_max_files;
  copy_string(out->update_mode, sizeof(out->update_mode), g_update_mode);
  copy_string(out->update_channel, sizeof(out->update_channel),
              g_update_channel);
  out->update_check_interval_hours = g_update_check_interval_hours;
  copy_string(out->update_base_url, sizeof(out->update_base_url),
              g_update_base_url);
  copy_string(out->update_pinned_version, sizeof(out->update_pinned_version),
              g_update_pinned_version);
  dm_mutex_unlock(&g_network_mutex);
}

bool config_validate(const DownloadManagerConfig *config) {
  if (!config || !config->default_download_dir)
    return false;
  for (size_t i = 0; i < CDM_CATEGORY_RULE_COUNT; i++) {
    const ConfigCategoryRule *rule = &config->categories.rules[i];
    if (!memchr(rule->folder, 0, sizeof(rule->folder)) ||
        !memchr(rule->extensions, 0, sizeof(rule->extensions)) ||
        !memchr(rule->mime, 0, sizeof(rule->mime)) ||
        !category_folder_valid(rule->folder))
      return false;
  }
  return !(config->max_concurrent_downloads <
               CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MIN ||
           config->max_concurrent_downloads >
               CDM_CONFIG_DOWNLOADS_MAX_CONCURRENT_MAX ||
           config->retry_max_attempts < CDM_CONFIG_RETRY_MAX_ATTEMPTS_MIN ||
           config->retry_max_attempts > CDM_CONFIG_RETRY_MAX_ATTEMPTS_MAX ||
           config->retry_base_delay_sec <
               CDM_CONFIG_RETRY_BASE_DELAY_SEC_MIN ||
           config->retry_base_delay_sec >
               CDM_CONFIG_RETRY_BASE_DELAY_SEC_MAX ||
           config->retry_max_delay_sec < config->retry_base_delay_sec ||
           config->retry_max_delay_sec > CDM_CONFIG_RETRY_MAX_DELAY_SEC_MAX ||
           config->max_speed_bytes_per_sec >
               (uint64_t)CDM_CONFIG_THROTTLE_MAX_SPEED_BYTES_PER_SEC_MAX ||
           config->default_download_dir[0] == '\0' ||
           !default_dir_is_usable(config->default_download_dir) ||
           config->proxy_mode < (ProxyMode)CDM_CONFIG_PROXY_MODE_MIN ||
           config->proxy_mode > (ProxyMode)CDM_CONFIG_PROXY_MODE_MAX ||
           !string_fits(config->proxy_url, sizeof(config->proxy_url),
                        CDM_CONFIG_PROXY_URL_MAX_LEN) ||
           !string_fits(config->proxy_username,
                        sizeof(config->proxy_username),
                        CDM_CONFIG_PROXY_USERNAME_MAX_LEN) ||
           !string_fits(config->proxy_password,
                        sizeof(config->proxy_password),
                        CDM_CONFIG_PROXY_PASSWORD_MAX_LEN) ||
           (config->proxy_mode != PROXY_NONE &&
            !proxy_url_valid(config->proxy_url)) ||
           config->max_connections_per_download <
               CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MIN ||
           config->max_connections_per_download >
               CDM_CONFIG_DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD_MAX ||
           !string_fits(config->user_agent, sizeof(config->user_agent),
                        CDM_CONFIG_DOWNLOADS_USER_AGENT_MAX_LEN) ||
           !config->user_agent[0] ||
           !string_fits(config->ui_theme, sizeof(config->ui_theme),
                        CDM_CONFIG_UI_THEME_MAX_LEN) ||
           !value_in_choices(config->ui_theme, k_ui_theme_choices,
                             sizeof(k_ui_theme_choices) /
                                 sizeof(k_ui_theme_choices[0])) ||
           !string_fits(config->scanner_command,
                        sizeof(config->scanner_command),
                        CDM_CONFIG_SECURITY_SCANNER_COMMAND_MAX_LEN) ||
           !string_fits(config->scanner_args,
                        sizeof(config->scanner_args),
                        CDM_CONFIG_SECURITY_SCANNER_ARGS_MAX_LEN) ||
           !string_fits(config->log_level, sizeof(config->log_level),
                        CDM_CONFIG_LOG_LEVEL_MAX_LEN) ||
           !value_in_choices(config->log_level, k_log_level_choices,
                             sizeof(k_log_level_choices) /
                                 sizeof(k_log_level_choices[0])) ||
           !string_fits(config->log_categories,
                        sizeof(config->log_categories),
                        CDM_CONFIG_LOG_CATEGORIES_MAX_LEN) ||
           !log_filter_valid(config->log_categories) ||
           !string_fits(config->log_format, sizeof(config->log_format),
                        CDM_CONFIG_LOG_FORMAT_MAX_LEN) ||
           !value_in_choices(config->log_format, k_log_format_choices,
                             sizeof(k_log_format_choices) /
                                 sizeof(k_log_format_choices[0])) ||
           config->log_max_size_mb < CDM_CONFIG_LOG_MAX_SIZE_MB_MIN ||
           config->log_max_size_mb > CDM_CONFIG_LOG_MAX_SIZE_MB_MAX ||
           config->log_max_files < CDM_CONFIG_LOG_MAX_FILES_MIN ||
           config->log_max_files > CDM_CONFIG_LOG_MAX_FILES_MAX ||
           !string_fits(config->update_mode, sizeof(config->update_mode),
                        CDM_CONFIG_UPDATE_MODE_MAX_LEN) ||
           !value_in_choices(config->update_mode, k_update_mode_choices,
                             sizeof(k_update_mode_choices) /
                                 sizeof(k_update_mode_choices[0])) ||
           !string_fits(config->update_channel,
                        sizeof(config->update_channel),
                        CDM_CONFIG_UPDATE_CHANNEL_MAX_LEN) ||
           !value_in_choices(config->update_channel, k_update_channel_choices,
                             sizeof(k_update_channel_choices) /
                                 sizeof(k_update_channel_choices[0])) ||
           config->update_check_interval_hours <
               CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MIN ||
           config->update_check_interval_hours >
               CDM_CONFIG_UPDATE_CHECK_INTERVAL_HOURS_MAX ||
           !string_fits(config->update_base_url,
                        sizeof(config->update_base_url),
                        CDM_CONFIG_UPDATE_BASE_URL_MAX_LEN) ||
           !string_fits(config->update_pinned_version,
                        sizeof(config->update_pinned_version),
                        CDM_CONFIG_UPDATE_PINNED_VERSION_MAX_LEN) ||
           (config->update_pinned_version[0] != '\0' &&
            !cdm_semver_valid(config->update_pinned_version)) ||
           config->connect_timeout_sec < CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MIN ||
           config->connect_timeout_sec > CDM_CONFIG_TIMEOUTS_CONNECT_SEC_MAX ||
           config->transfer_timeout_sec <
               CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MIN ||
           config->transfer_timeout_sec >
               CDM_CONFIG_TIMEOUTS_TRANSFER_SEC_MAX);
}

/**
 * Migration hook. Each entry upgrades a document from `from` to `from + 1`.
 * Documents are the cJSON form used by the atomic writer, so a migration can
 * rename keys or move sections without touching the live snapshot.
 */
typedef void (*ConfigMigrationFn)(cJSON *document);

static void config_migrate_to_v1(cJSON *document) {
  /* Version 1 introduced the marker itself; no keys moved. */
  if (!cJSON_GetObjectItemCaseSensitive(document, "config_version"))
    cJSON_AddNumberToObject(document, "config_version", 1);
}

static void config_migrate_to_v2(cJSON *document) {
  /* Version 2 adds [log]; merge_known() fills the new keys. */
  (void)document;
}

static void config_migrate_to_v3(cJSON *document) {
  /* Version 3 adds [update]; merge_known() fills the new keys. */
  (void)document;
}

static const struct {
  int from;
  ConfigMigrationFn apply;
} k_config_migrations[] = {
    {0, config_migrate_to_v1},
    {1, config_migrate_to_v2},
    {2, config_migrate_to_v3},
};

/** Read the document's `config_version`; a missing marker is legacy (0). */
static int document_version(const cJSON *document) {
  cJSON *version = cJSON_GetObjectItemCaseSensitive(document, "config_version");
  if (!cJSON_IsNumber(version) || version->valuedouble < 0)
    return 0;
  if (version->valuedouble > INT_MAX)
    return INT_MAX;
  return (int)version->valuedouble;
}

static void migrate_document(cJSON *document, int from_version) {
  for (size_t i = 0; i < sizeof(k_config_migrations) /
                             sizeof(k_config_migrations[0]);
       i++) {
    if (k_config_migrations[i].from >= from_version)
      k_config_migrations[i].apply(document);
  }
  cJSON *version = cJSON_GetObjectItemCaseSensitive(document, "config_version");
  if (version)
    cJSON_ReplaceItemInObjectCaseSensitive(
        document, "config_version",
        cJSON_CreateNumber(CDM_CONFIG_SCHEMA_VERSION));
  else
    cJSON_AddNumberToObject(document, "config_version",
                            CDM_CONFIG_SCHEMA_VERSION);
}

/**
 * Read the current file as JSON so unknown keys and sections survive a save.
 * A missing or unparseable file starts from an empty document.
 */
static cJSON *read_existing_document(const char *path) {
  FILE *fp = file_fopen(path, "r");
  if (!fp)
    return errno == ENOENT ? cJSON_CreateObject() : NULL;
  toml_result_t result = toml_parse_file(fp);
  fclose(fp);
  if (!result.ok)
    return cJSON_CreateObject();
  cJSON *document = config_toml_to_json(result.toptab);
  toml_free(result);
  return document ? document : cJSON_CreateObject();
}

/** Deep-merge the known configuration over the existing document. */
static void merge_known(cJSON *document, const cJSON *known) {
  const cJSON *item = NULL;
  cJSON_ArrayForEach(item, known) {
    if (cJSON_IsObject(item)) {
      cJSON *target = cJSON_GetObjectItemCaseSensitive(document, item->string);
      if (!cJSON_IsObject(target)) {
        if (target)
          cJSON_DeleteItemFromObjectCaseSensitive(document, item->string);
        target = cJSON_CreateObject();
        cJSON_AddItemToObject(document, item->string, target);
      }
      merge_known(target, item);
      continue;
    }
    cJSON *existing = cJSON_GetObjectItemCaseSensitive(document, item->string);
    cJSON *copy = cJSON_Duplicate(item, 1);
    if (!copy)
      continue;
    if (existing)
      cJSON_ReplaceItemInObjectCaseSensitive(document, item->string, copy);
    else
      cJSON_AddItemToObject(document, item->string, copy);
  }
}

/**
 * Keep the proxy password out of config.toml when the keyring is usable.
 *
 * A stored secret is written as `password = "@keyring"`. If the keyring is
 * unavailable, the plaintext value is kept so the daemon does not silently
 * lose a password on a headless system; the file remains 0600. A value that
 * came from CDM_PROXY_PASSWORD is never persisted.
 */
typedef struct {
  const DownloadManagerConfig *config;
  cJSON *document;
  char previous_password[256];
  bool had_password;
  bool keyring_changed;
} ConfigWrite;

static bool persist_proxy_password(cJSON *known, ConfigWrite *write) {
  const DownloadManagerConfig *config = write->config;
  cJSON *proxy = cJSON_GetObjectItemCaseSensitive(known, "proxy");
  if (!cJSON_IsObject(proxy))
    return false;

  const char *stored = "";
  if (!config->proxy_password_cleared && config->proxy_password[0] != '\0') {
    if (config->proxy_password_from_env) {
      /* An environment override must never migrate into the file. */
      stored = config->proxy_password_managed ? CDM_PROXY_PASSWORD_KEYRING : "";
    } else if (config->proxy_password_managed &&
               !config->proxy_password_changed) {
      /* Already keyring-backed; avoid a needless keyring round trip. */
      stored = CDM_PROXY_PASSWORD_KEYRING;
    } else {
      int previous = cdm_secret_load(CDM_SECRET_PROXY_PASSWORD,
                                     write->previous_password,
                                     sizeof(write->previous_password));
      write->had_password = previous == 0;
      write->keyring_changed = previous >= 0 &&
          cdm_secret_store(CDM_SECRET_PROXY_PASSWORD, config->proxy_password) == 0;
      stored = write->keyring_changed ? CDM_PROXY_PASSWORD_KEYRING
                                      : config->proxy_password;
    }
  } else if (!config->proxy_password_cleared && config->proxy_password_managed) {
    stored = CDM_PROXY_PASSWORD_KEYRING;
  }

  cJSON *value = cJSON_CreateString(stored);
  if (!value)
    return false;
  if (cJSON_GetObjectItemCaseSensitive(proxy, "password"))
    return cJSON_ReplaceItemInObjectCaseSensitive(proxy, "password", value) !=
           0;
  return cJSON_AddItemToObject(proxy, "password", value) != 0;
}

static bool write_config_document(FILE *file, void *context) {
  ConfigWrite *write = context;
  cJSON *known = config_json_object(write->config, true);
  if (!known)
    return false;

  cJSON *throttle = cJSON_GetObjectItemCaseSensitive(known, "throttle");
  char max_speed[32];
  format_speed_limit(write->config->max_speed_bytes_per_sec, max_speed,
                     sizeof(max_speed));
  cJSON_DeleteItemFromObjectCaseSensitive(throttle, "max_speed_bytes_per_sec");
  bool ok = cJSON_AddStringToObject(throttle, "max_speed", max_speed) &&
            persist_proxy_password(known, write);
  if (ok) {
    cJSON_DeleteItemFromObjectCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(write->document, "throttle"),
        "max_speed_bytes_per_sec");
    merge_known(write->document, known);
    ok = config_json_write_toml(file, write->document);
  }
  cJSON_Delete(known);
  return ok;
}

/** Publish config.toml through a flushed, same-directory temporary file. */
static bool write_config_atomic(const DownloadManagerConfig *config,
                                const char *path) {
  char directory[1024];
  snprintf(directory, sizeof(directory), "%s", path);
  char *slash = strrchr(directory, '/');
#ifdef _WIN32
  char *backslash = strrchr(directory, '\\');
  if (backslash && (!slash || backslash > slash))
    slash = backslash;
  if (slash == directory + 2 && directory[1] == ':')
    ++slash; /* Keep the separator in a drive root. */
#endif
  if (!slash)
    return false;
  *slash = '\0';
  if (cdm_path_create(directory) != 0)
    return false;

  cJSON *document = read_existing_document(path);
  if (!document)
    return false;
  int from_version = document_version(document);
  bool ok = from_version <= CDM_CONFIG_SCHEMA_VERSION;
  ConfigWrite write = {.config = config, .document = document};
  if (ok) {
    migrate_document(document, from_version);
    ok = file_write_replace_stream(path, write_config_document, &write);
  }
  cJSON_Delete(document);
  if (ok && config->proxy_password_cleared)
    (void)cdm_secret_erase(CDM_SECRET_PROXY_PASSWORD);
  if (!ok && write.keyring_changed) {
    int restored = write.had_password
                       ? cdm_secret_store(CDM_SECRET_PROXY_PASSWORD,
                                          write.previous_password)
                       : cdm_secret_erase(CDM_SECRET_PROXY_PASSWORD);
    if (restored != 0)
      LOG_ERROR("Could not restore the proxy credential after a failed save");
  }
  volatile char *previous = write.previous_password;
  for (size_t i = 0; i < sizeof(write.previous_password); ++i)
    previous[i] = 0;
  return ok;
}

bool config_save(const DownloadManagerConfig *config) {
  if (!config_validate(config))
    return false;
  char path[1024];
  get_config_path(path, sizeof(path));
  if (!write_config_atomic(config, path))
    return false;
  config_init(NULL);
  return true;
}

/* JSON representation ---------------------------------------------------- */

static cJSON *config_json_object(const DownloadManagerConfig *config,
                                 bool include_password) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;

  cJSON_AddNumberToObject(root, "config_version", CDM_CONFIG_SCHEMA_VERSION);

  cJSON *downloads = cJSON_AddObjectToObject(root, "downloads");
  cJSON_AddNumberToObject(downloads, "max_concurrent",
                          config->max_concurrent_downloads);
  cJSON_AddStringToObject(downloads, "default_directory",
                          config->default_download_dir);
  cJSON_AddNumberToObject(downloads, "max_connections_per_download",
                          config->max_connections_per_download);
  cJSON_AddStringToObject(downloads, "user_agent", config->user_agent);

  cJSON *categories = cJSON_AddObjectToObject(root, "categories");
  cJSON_AddBoolToObject(categories, "auto_route", config->categories.auto_route);
  for (size_t i = 0; i < CDM_CATEGORY_RULE_COUNT; i++) {
    const ConfigCategoryRule *rule = &config->categories.rules[i];
    if (i + 1 < CDM_CATEGORY_RULE_COUNT) {
      cJSON_AddStringToObject(categories, category_rules[i].extensions_key, rule->extensions);
      cJSON_AddStringToObject(categories, category_rules[i].mime_key, rule->mime);
    }
    cJSON_AddStringToObject(categories, category_rules[i].folder_key, rule->folder);
  }

  cJSON *retry = cJSON_AddObjectToObject(root, "retry");
  cJSON_AddNumberToObject(retry, "max_attempts", config->retry_max_attempts);
  cJSON_AddNumberToObject(retry, "base_delay_sec",
                          config->retry_base_delay_sec);
  cJSON_AddNumberToObject(retry, "max_delay_sec",
                          config->retry_max_delay_sec);

  cJSON *throttle = cJSON_AddObjectToObject(root, "throttle");
  cJSON_AddNumberToObject(throttle, "max_speed_bytes_per_sec",
                          (double)config->max_speed_bytes_per_sec);

  cJSON *timeouts = cJSON_AddObjectToObject(root, "timeouts");
  cJSON_AddNumberToObject(timeouts, "connect_sec", config->connect_timeout_sec);
  cJSON_AddNumberToObject(timeouts, "transfer_sec",
                          config->transfer_timeout_sec);

  cJSON *actions = cJSON_AddObjectToObject(root, "post_actions");
  cJSON_AddBoolToObject(actions, "allow_shutdown", config->allow_shutdown);
  cJSON_AddBoolToObject(actions, "allow_sleep", config->allow_sleep);
  cJSON_AddBoolToObject(actions, "allow_command", config->allow_command);

  cJSON *ui = cJSON_AddObjectToObject(root, "ui");
  cJSON_AddBoolToObject(ui, "clipboard_monitor", config->clipboard_monitor);
  cJSON_AddStringToObject(ui, "theme", config->ui_theme);

  cJSON *security = cJSON_AddObjectToObject(root, "security");
  cJSON_AddStringToObject(security, "scanner_command",
                          config->scanner_command);
  cJSON_AddStringToObject(security, "scanner_args", config->scanner_args);

  cJSON *log = cJSON_AddObjectToObject(root, "log");
  cJSON_AddStringToObject(log, "level", config->log_level);
  cJSON_AddStringToObject(log, "categories", config->log_categories);
  cJSON_AddStringToObject(log, "format", config->log_format);
  cJSON_AddNumberToObject(log, "max_size_mb", config->log_max_size_mb);
  cJSON_AddNumberToObject(log, "max_files", config->log_max_files);

  cJSON *update = cJSON_AddObjectToObject(root, "update");
  cJSON_AddStringToObject(update, "mode", config->update_mode);
  cJSON_AddStringToObject(update, "channel", config->update_channel);
  cJSON_AddNumberToObject(update, "check_interval_hours",
                          config->update_check_interval_hours);
  cJSON_AddStringToObject(update, "base_url", config->update_base_url);
  cJSON_AddStringToObject(update, "pinned_version",
                          config->update_pinned_version);

  cJSON *proxy = cJSON_AddObjectToObject(root, "proxy");
  cJSON_AddNumberToObject(proxy, "mode", (int)config->proxy_mode);
  cJSON_AddStringToObject(proxy, "url", config->proxy_url);
  cJSON_AddStringToObject(proxy, "username", config->proxy_username);
  cJSON_AddBoolToObject(proxy, "has_password", config->proxy_password[0] != 0);
  if (include_password)
    cJSON_AddStringToObject(proxy, "password", config->proxy_password);

  return root;
}

char *config_describe_json(void) {
  DownloadManagerConfig config;
  char directory[1024];
  config_snapshot(&config, directory, sizeof(directory));
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;
  cJSON_AddBoolToObject(root, "ok", true);
  cJSON_AddNumberToObject(root, "version", (double)config_version());
  cJSON_AddItemToObject(root, "config",
                        config_json_object(&config, false));
  char *text = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return text;
}

char *config_json_error(const char *code, const char *message) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;
  cJSON_AddBoolToObject(root, "ok", false);
  cJSON_AddNumberToObject(root, "version", (double)config_version());
  if (code)
    cJSON_AddStringToObject(root, "code", code);
  cJSON_AddStringToObject(root, "error", message ? message : "Invalid request");
  char *text = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return text;
}

static cJSON *json_group(cJSON *root, const char *name, bool *ok, char *error,
                         size_t error_size) {
  cJSON *group = cJSON_GetObjectItemCaseSensitive(root, name);
  if (!group)
    return NULL;
  if (!cJSON_IsObject(group)) {
    *ok = false;
    snprintf(error, error_size, "%s must be an object", name);
    return NULL;
  }
  return group;
}

static void json_read_int(cJSON *group, const char *group_name, const char *key,
                          int *out, bool *ok, char *error,
                          size_t error_size) {
  if (!group || !*ok)
    return;
  cJSON *item = cJSON_GetObjectItemCaseSensitive(group, key);
  if (!item)
    return;
  if (!cJSON_IsNumber(item)) {
    *ok = false;
    snprintf(error, error_size, "%s.%s must be a number", group_name, key);
    return;
  }
  double value = item->valuedouble;
  if (value < -2147483648.0 || value > 2147483647.0 ||
      value != (double)(int)value) {
    *ok = false;
    snprintf(error, error_size, "%s.%s must be a whole number", group_name,
             key);
    return;
  }
  *out = (int)value;
}

static void json_read_u64(cJSON *group, const char *group_name, const char *key,
                          uint64_t *out, bool *ok, char *error,
                          size_t error_size) {
  if (!group || !*ok)
    return;
  cJSON *item = cJSON_GetObjectItemCaseSensitive(group, key);
  if (!item)
    return;
  if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
      item->valuedouble > 9007199254740991.0 ||
      item->valuedouble != (double)(uint64_t)item->valuedouble) {
    *ok = false;
    snprintf(error, error_size, "%s.%s must be a non-negative whole number",
             group_name, key);
    return;
  }
  *out = (uint64_t)item->valuedouble;
}

static void json_read_bool(cJSON *group, const char *group_name,
                           const char *key, bool *out, bool *ok, char *error,
                           size_t error_size) {
  if (!group || !*ok)
    return;
  cJSON *item = cJSON_GetObjectItemCaseSensitive(group, key);
  if (!item)
    return;
  if (!cJSON_IsBool(item)) {
    *ok = false;
    snprintf(error, error_size, "%s.%s must be true or false", group_name,
             key);
    return;
  }
  *out = cJSON_IsTrue(item);
}

static void json_read_string(cJSON *group, const char *group_name,
                             const char *key, char *out, size_t out_size,
                             bool *ok, char *error, size_t error_size) {
  if (!group || !*ok)
    return;
  cJSON *item = cJSON_GetObjectItemCaseSensitive(group, key);
  if (!item)
    return;
  if (!cJSON_IsString(item) || !item->valuestring) {
    *ok = false;
    snprintf(error, error_size, "%s.%s must be a string", group_name, key);
    return;
  }
  size_t length = strlen(item->valuestring);
  if (length >= out_size) {
    *ok = false;
    snprintf(error, error_size, "%s.%s is too long", group_name, key);
    return;
  }
  memcpy(out, item->valuestring, length + 1);
}

static bool overlay_config_json(cJSON *root, DownloadManagerConfig *next,
                                char *directory, size_t directory_size,
                                char *error, size_t error_size) {
  bool ok = true;
  cJSON *group;

  group = json_group(root, "downloads", &ok, error, error_size);
  json_read_int(group, "downloads", "max_concurrent",
                &next->max_concurrent_downloads, &ok, error, error_size);
  json_read_string(group, "downloads", "default_directory", directory,
                   directory_size, &ok, error, error_size);
  json_read_int(group, "downloads", "max_connections_per_download",
                &next->max_connections_per_download, &ok, error, error_size);
  json_read_string(group, "downloads", "user_agent", next->user_agent,
                   sizeof(next->user_agent), &ok, error, error_size);

  group = json_group(root, "categories", &ok, error, error_size);
  json_read_bool(group, "categories", "auto_route", &next->categories.auto_route, &ok, error, error_size);
  for (size_t i = 0; i < CDM_CATEGORY_RULE_COUNT; i++) {
    ConfigCategoryRule *rule = &next->categories.rules[i];
    if (i + 1 < CDM_CATEGORY_RULE_COUNT) {
      json_read_string(group, "categories", category_rules[i].extensions_key, rule->extensions,
                       sizeof(rule->extensions), &ok, error, error_size);
      json_read_string(group, "categories", category_rules[i].mime_key, rule->mime,
                       sizeof(rule->mime), &ok, error, error_size);
    }
    json_read_string(group, "categories", category_rules[i].folder_key, rule->folder,
                     sizeof(rule->folder), &ok, error, error_size);
    if (ok && !category_folder_valid(rule->folder)) {
      snprintf(error, error_size, "categories.%s must be a subfolder name", category_rules[i].folder_key);
      ok = false;
    }
  }

  group = json_group(root, "retry", &ok, error, error_size);
  json_read_int(group, "retry", "max_attempts", &next->retry_max_attempts, &ok,
                error, error_size);
  json_read_int(group, "retry", "base_delay_sec",
                &next->retry_base_delay_sec, &ok, error, error_size);
  json_read_int(group, "retry", "max_delay_sec", &next->retry_max_delay_sec,
                &ok, error, error_size);

  group = json_group(root, "throttle", &ok, error, error_size);
  json_read_u64(group, "throttle", "max_speed_bytes_per_sec",
                &next->max_speed_bytes_per_sec, &ok, error, error_size);

  group = json_group(root, "timeouts", &ok, error, error_size);
  json_read_int(group, "timeouts", "connect_sec", &next->connect_timeout_sec,
                &ok, error, error_size);
  json_read_int(group, "timeouts", "transfer_sec",
                &next->transfer_timeout_sec, &ok, error, error_size);

  group = json_group(root, "post_actions", &ok, error, error_size);
  json_read_bool(group, "post_actions", "allow_shutdown",
                 &next->allow_shutdown, &ok, error, error_size);
  json_read_bool(group, "post_actions", "allow_sleep", &next->allow_sleep,
                 &ok, error, error_size);
  json_read_bool(group, "post_actions", "allow_command",
                 &next->allow_command, &ok, error, error_size);

  group = json_group(root, "ui", &ok, error, error_size);
  json_read_bool(group, "ui", "clipboard_monitor", &next->clipboard_monitor,
                 &ok, error, error_size);
  json_read_string(group, "ui", "theme", next->ui_theme,
                   sizeof(next->ui_theme), &ok, error, error_size);

  group = json_group(root, "security", &ok, error, error_size);
  json_read_string(group, "security", "scanner_command",
                   next->scanner_command, sizeof(next->scanner_command), &ok,
                   error, error_size);
  json_read_string(group, "security", "scanner_args", next->scanner_args,
                   sizeof(next->scanner_args), &ok, error, error_size);

  group = json_group(root, "log", &ok, error, error_size);
  json_read_string(group, "log", "level", next->log_level,
                   sizeof(next->log_level), &ok, error, error_size);
  json_read_string(group, "log", "categories", next->log_categories,
                   sizeof(next->log_categories), &ok, error, error_size);
  json_read_string(group, "log", "format", next->log_format,
                   sizeof(next->log_format), &ok, error, error_size);
  json_read_int(group, "log", "max_size_mb", &next->log_max_size_mb, &ok,
                error, error_size);
  json_read_int(group, "log", "max_files", &next->log_max_files, &ok, error,
                error_size);

  group = json_group(root, "update", &ok, error, error_size);
  json_read_string(group, "update", "mode", next->update_mode,
                   sizeof(next->update_mode), &ok, error, error_size);
  json_read_string(group, "update", "channel", next->update_channel,
                   sizeof(next->update_channel), &ok, error, error_size);
  json_read_int(group, "update", "check_interval_hours",
                &next->update_check_interval_hours, &ok, error, error_size);
  json_read_string(group, "update", "base_url", next->update_base_url,
                   sizeof(next->update_base_url), &ok, error, error_size);
  json_read_string(group, "update", "pinned_version",
                   next->update_pinned_version,
                   sizeof(next->update_pinned_version), &ok, error,
                   error_size);

  group = json_group(root, "proxy", &ok, error, error_size);
  int mode = (int)next->proxy_mode;
  json_read_int(group, "proxy", "mode", &mode, &ok, error, error_size);
  next->proxy_mode = (ProxyMode)mode;
  json_read_string(group, "proxy", "url", next->proxy_url,
                   sizeof(next->proxy_url), &ok, error, error_size);
  json_read_string(group, "proxy", "username", next->proxy_username,
                   sizeof(next->proxy_username), &ok, error, error_size);
  /* An omitted password keeps the stored one; it never travels in GET. */
  cJSON *password =
      group ? cJSON_GetObjectItemCaseSensitive(group, "password") : NULL;
  json_read_string(group, "proxy", "password", next->proxy_password,
                   sizeof(next->proxy_password), &ok, error, error_size);
  if (cJSON_IsString(password) && password->valuestring && ok) {
    next->proxy_password_managed =
        next->proxy_password[0] != '\0' && cdm_secret_available();
    next->proxy_password_from_env = false;
    next->proxy_password_changed = true;
    next->proxy_password_cleared = next->proxy_password[0] == '\0';
  }

  next->default_download_dir = directory;
  return ok;
}

bool config_apply_json(const char *request, char **response_json, char *error,
                       size_t error_size) {
  if (response_json)
    *response_json = NULL;
  if (error && error_size)
    error[0] = '\0';

  if (!request || request[0] == '\0') {
    if (error && error_size)
      snprintf(error, error_size, "Empty request");
    if (response_json)
      *response_json = config_json_error("invalid_request", "Empty request");
    return false;
  }

  cJSON *root = cJSON_Parse(request);
  if (!root) {
    if (error && error_size)
      snprintf(error, error_size, "Invalid JSON");
    if (response_json)
      *response_json = config_json_error("invalid_json", "Invalid JSON");
    return false;
  }

  cJSON *base = cJSON_GetObjectItemCaseSensitive(root, "base_version");
  cJSON *config = cJSON_GetObjectItemCaseSensitive(root, "config");
  bool ok = true;
  if (!cJSON_IsNumber(base) || base->valuedouble < 0) {
    ok = false;
    snprintf(error, error_size, "base_version is required");
  } else if (!cJSON_IsObject(config)) {
    ok = false;
    snprintf(error, error_size, "config must be an object");
  } else if ((uint64_t)base->valuedouble != config_version()) {
    ok = false;
    snprintf(error, error_size,
             "Settings changed elsewhere (base version %llu, current %llu)",
             (unsigned long long)base->valuedouble,
             (unsigned long long)config_version());
    cJSON_Delete(root);
    if (response_json)
      *response_json = config_json_error("version_conflict", error);
    return false;
  }
  if (!ok) {
    cJSON_Delete(root);
    if (response_json)
      *response_json = config_json_error("invalid_request", error);
    return false;
  }

  DownloadManagerConfig next;
  char directory[1024];
  config_snapshot(&next, directory, sizeof(directory));
  ok = overlay_config_json(config, &next, directory, sizeof(directory), error,
                           error_size);
  cJSON_Delete(root);

  if (!ok) {
    if (response_json)
      *response_json = config_json_error("invalid_field", error);
    return false;
  }
  if (!config_validate(&next)) {
    if (error && error_size)
      snprintf(error, error_size, "Configuration values are out of range");
    if (response_json)
      *response_json = config_json_error(
          "invalid_field", "Configuration values are out of range");
    return false;
  }
  if (!config_save(&next)) {
    if (error && error_size)
      snprintf(error, error_size, "Could not write config.toml");
    if (response_json)
      *response_json =
          config_json_error("write_failed", "Could not write config.toml");
    return false;
  }

  if (response_json)
    *response_json = config_describe_json();
  return true;
}
