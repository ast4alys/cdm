// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UTILS_CONFIG_H
#define UTILS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Load configuration from a TOML file.
 *
 * If `path` is NULL the default location is used (XDG_CONFIG_HOME/cdm on
 * Linux, Library/Application Support/cdm on macOS, %APPDATA%\cdm on Windows).
 * A missing file uses compiled defaults. A parse error keeps the last applied
 * configuration when one exists; a file with a newer `config_version` is
 * refused rather than loaded with guessed semantics.
 */
void config_init(const char *path);

int config_get_max_concurrent_downloads(void);     // default 3
const char *config_get_default_download_dir(void); // default $HOME/Downloads
int config_get_retry_max_attempts(void);           // default 5
int config_get_retry_base_delay_sec(void);         // default 2
int config_get_retry_max_delay_sec(void);          // default 60
uint64_t config_get_max_speed_bytes_per_sec(void); // default 0 (unlimited)

typedef enum { PROXY_NONE = 0, PROXY_HTTP = 1, PROXY_SOCKS5 = 2 } ProxyMode;

#define CDM_CATEGORY_RULE_COUNT 6

typedef struct {
  char extensions[512];
  char mime[512];
  char folder[128];
} ConfigCategoryRule;

typedef struct {
  bool auto_route;
  ConfigCategoryRule rules[CDM_CATEGORY_RULE_COUNT];
} ConfigCategories;

const char *config_category_name(size_t index);
void config_get_categories(ConfigCategories *out);

typedef struct {
  ConfigCategories categories;
  int max_concurrent_downloads;
  const char *default_download_dir;
  int retry_max_attempts;
  int retry_base_delay_sec;
  int retry_max_delay_sec;
  uint64_t max_speed_bytes_per_sec;
  ProxyMode proxy_mode;
  char proxy_url[512];
  char proxy_username[128];
  char proxy_password[256];
  /* Persistence metadata for the proxy password. `managed` means the file
   * holds the `@keyring` marker instead of the secret itself. `from_env`
   * means the value came from CDM_PROXY_PASSWORD and should not be written
   * back. `changed` means a client supplied this value in the current update.
   * `cleared` asks the writer to erase the keyring entry. */
  bool proxy_password_managed;
  bool proxy_password_from_env;
  bool proxy_password_changed;
  bool proxy_password_cleared;
  int max_connections_per_download; // 1..16, default 8
  char user_agent[256]; // default cdm/0.1
  int connect_timeout_sec; // 1..600, default 10
  int transfer_timeout_sec; // 1..3600, default 30
  bool allow_shutdown;
  bool allow_sleep;
  bool allow_command;
  bool clipboard_monitor; // [ui], default false; GUI main thread owns it
  char ui_theme[8]; // [ui] system|light|dark; default system
  char scanner_command[1024]; // [security], empty disables scanning
  char scanner_args[2048]; // [security], optional arguments; may be sensitive
  char log_level[16];      // [log] error|warn|info|debug|off
  char log_categories[1024]; // [log] "engine=debug,ipc=warn"
  char log_format[8];      // [log] text|json
  int log_max_size_mb;     // [log] 1..100, default 5
  int log_max_files;       // [log] 1..20, default 5
  char update_mode[16];    // [update] notify|download|auto|off
  char update_channel[16]; // [update] stable|rc
  int update_check_interval_hours; // [update] 1..168, default 24
  char update_base_url[512];       // [update] empty uses the built-in feed
  char update_pinned_version[64];  // [update] SemVer or empty
} DownloadManagerConfig;

bool config_post_action_enabled(const char *action);

void config_get(DownloadManagerConfig *out);
bool config_validate(const DownloadManagerConfig *config);
bool config_save(const DownloadManagerConfig *config);

/** Absolute path of the active config.toml (default location or last init). */
void config_get_file_path(char *out, size_t out_size);

/**
 * Monotonic version of the in-memory configuration. It starts at zero and is
 * bumped every time a file or JSON update is applied. Clients use it for
 * optimistic concurrency when saving settings.
 */
uint64_t config_version(void);

/**
 * On-disk schema version written as `config_version`. A missing marker is
 * legacy version 0 and is migrated on the next daemon save.
 */
int config_schema_version(void);

/**
 * Redacted JSON view of the current configuration:
 *   {"ok":true,"version":N,"config":{...}}
 * The proxy password is never included; `proxy.has_password` is reported
 * instead. The returned string is malloc-allocated and must be freed by the
 * caller with free().
 */
char *config_describe_json(void);

/**
 * Apply a JSON update of the form
 *   {"base_version":N,"config":{...}}
 *
 * `base_version` must match [`config_version`], otherwise the update is
 * rejected so two clients cannot silently overwrite each other. Missing
 * config groups/fields keep their current values, which lets clients send
 * only the fields they edit. On success the config is written atomically and
 * applied to the daemon. Always returns a malloc-allocated JSON response
 * (`{"ok":...,"version":N,...}`) that must be freed with free().
 *
 * @return true when the update was accepted and persisted.
 */
bool config_apply_json(const char *request, char **response_json,
                       char *error, size_t error_size);

/** Render an error/success response object; used by the IPC layer. */
char *config_json_error(const char *code, const char *message);

/**
 * Parse and validate `path` (or the active config file when NULL) without
 * applying or rewriting it. Returns false and fills `error` when the file is
 * unreadable, malformed, or has a newer `config_version`.
 */
bool config_check_file(const char *path, char *error, size_t error_size);

/** Last parse/read failure for the active file, or empty when it is healthy. */
void config_last_error(char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* UTILS_CONFIG_H */
