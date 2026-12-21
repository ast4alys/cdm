#include "../src/utils/config.h"
#include "../src/platform/file_io.h"
#include "../src/platform/secrets.h"
#include "../src/vendor/cJSON.h"
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef CDM_TEST_SOURCE_DIR
#define CDM_TEST_SOURCE_DIR "."
#endif

static void isolated_home(char out[64]) {
  strcpy(out, "/tmp/cdm-config-XXXXXX");
  cr_assert_not_null(mkdtemp(out));
  cr_assert_eq(setenv("HOME", out, 1), 0);
  unsetenv("XDG_CONFIG_HOME");
  unsetenv("XDG_DATA_HOME");
  unsetenv("XDG_CACHE_HOME");
  unsetenv("XDG_STATE_HOME");
  unsetenv("CDM_CONFIG_HOME");
  unsetenv("CDM_DATA_HOME");
  unsetenv("CDM_PROXY_PASSWORD");
  unsetenv("CDM_SCANNER_ARGS");
  /* Criterion runs cases in parallel; the keyring account is global. Keep
   * routine tests on the plaintext fallback and test secrets explicitly. */
  cr_assert_eq(setenv("CDM_DISABLE_KEYRING", "1", 1), 0);
  config_init(NULL);
}

static void remove_home(const char *home) {
  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  unlink(path);
  snprintf(path, sizeof(path), "%s/.config/cdm", home);
  rmdir(path);
  snprintf(path, sizeof(path), "%s/.config", home);
  rmdir(path);
  snprintf(path, sizeof(path), "%s/Downloads", home);
  rmdir(path);
  rmdir(home);
}

static char *read_text_file(const char *path) {
  FILE *file = fopen(path, "r");
  if (!file)
    return NULL;
  cr_assert_eq(fseek(file, 0, SEEK_END), 0);
  long length = ftell(file);
  cr_assert_geq(length, 0);
  rewind(file);
  char *text = calloc((size_t)length + 1, 1);
  cr_assert_not_null(text);
  cr_assert_eq(fread(text, 1, (size_t)length, file), (size_t)length);
  fclose(file);
  return text;
}

static void ensure_config_dir(const char *home) {
  char directory[256];
  snprintf(directory, sizeof(directory), "%s/.config/cdm", home);
  cr_assert_eq(file_ensure_directory(directory), 0);
}

Test(config, proxy_modes_round_trip_without_losing_credentials) {
  char home[64];
  isolated_home(home);
  struct {
    ProxyMode mode;
    const char *url;
  } cases[] = {{PROXY_NONE, ""},
               {PROXY_HTTP, "http://127.0.0.1:3128"},
               {PROXY_SOCKS5, "socks5h://127.0.0.1:1080"}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    DownloadManagerConfig config;
    config_get(&config);
    config.proxy_mode = cases[i].mode;
    snprintf(config.proxy_url, sizeof(config.proxy_url), "%s", cases[i].url);
    snprintf(config.proxy_username, sizeof(config.proxy_username),
             "example-user");
    snprintf(config.proxy_password, sizeof(config.proxy_password),
             "example\"value\\end");
    cr_assert(config_save(&config));
    config_init(NULL);
    DownloadManagerConfig loaded;
    config_get(&loaded);
    cr_assert_eq(loaded.proxy_mode, cases[i].mode);
    cr_assert_str_eq(loaded.proxy_url, cases[i].url);
    cr_assert_str_eq(loaded.proxy_username, "example-user");
    cr_assert_str_eq(loaded.proxy_password, "example\"value\\end");
  }
  remove_home(home);
}

Test(config, post_actions_default_off_and_round_trip) {
  char home[64];
  isolated_home(home);
  cr_assert_not(config_post_action_enabled("shutdown"));
  cr_assert_not(config_post_action_enabled("sleep"));
  cr_assert_not(config_post_action_enabled("command"));
  cr_assert_not(config_post_action_enabled("unknown"));
  DownloadManagerConfig config;
  config_get(&config);
  config.allow_command = true;
  cr_assert(config_save(&config));
  config_init(NULL);
  cr_assert(config_post_action_enabled("command"));
  cr_assert_not(config_post_action_enabled("shutdown"));
  cr_assert_not(config_post_action_enabled("sleep"));
  remove_home(home);
}

Test(config, clipboard_monitor_defaults_off_and_round_trips) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_not(config.clipboard_monitor);
  config.clipboard_monitor = true;
  cr_assert(config_save(&config));
  config_init(NULL);
  config_get(&config);
  cr_assert(config.clipboard_monitor);
  remove_home(home);
}

Test(config, theme_defaults_to_system_and_round_trips) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_str_eq(config.ui_theme, "system");
  strcpy(config.ui_theme, "dark");
  cr_assert(config_save(&config));
  config_init(NULL);
  config_get(&config);
  cr_assert_str_eq(config.ui_theme, "dark");
  strcpy(config.ui_theme, "invalid");
  cr_assert_not(config_save(&config));
  char path[256];
  snprintf(path, sizeof(path), "%s/invalid-theme.toml", home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  fputs("[ui]\ntheme = \"solarized\"\n", file);
  fclose(file);
  config_init(path);
  config_get(&config);
  cr_assert_str_eq(config.ui_theme, "system");
  unlink(path);
  remove_home(home);
}

Test(config, scanner_defaults_disabled_and_round_trips) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_str_empty(config.scanner_command);
  cr_assert_str_empty(config.scanner_args);
  strcpy(config.scanner_command, "/bin/true");
  strcpy(config.scanner_args, "--quiet --check");
  cr_assert(config_save(&config));
  config_init(NULL);
  config_get(&config);
  cr_assert_str_eq(config.scanner_command, "/bin/true");
  cr_assert_str_eq(config.scanner_args, "--quiet --check");
  memset(config.scanner_command, 'x', sizeof(config.scanner_command));
  cr_assert_not(config_save(&config));
  remove_home(home);
}

Test(config, log_settings_round_trip_and_validate) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_str_eq(config.log_level, "info");
  cr_assert_str_empty(config.log_categories);
  cr_assert_str_eq(config.log_format, "text");
  cr_assert_eq(config.log_max_size_mb, 5);
  cr_assert_eq(config.log_max_files, 5);

  strcpy(config.log_level, "debug");
  strcpy(config.log_categories, "engine=debug,ipc=warn");
  strcpy(config.log_format, "json");
  config.log_max_size_mb = 8;
  config.log_max_files = 3;
  cr_assert(config_save(&config));
  config_init(NULL);
  config_get(&config);
  cr_assert_str_eq(config.log_level, "debug");
  cr_assert_str_eq(config.log_categories, "engine=debug,ipc=warn");
  cr_assert_str_eq(config.log_format, "json");
  cr_assert_eq(config.log_max_size_mb, 8);
  cr_assert_eq(config.log_max_files, 3);

  strcpy(config.log_level, "loud");
  cr_assert_not(config_save(&config));
  strcpy(config.log_level, "info");
  strcpy(config.log_categories, "engine=loud");
  cr_assert_not(config_save(&config));
  strcpy(config.log_categories, "");
  strcpy(config.log_format, "xml");
  cr_assert_not(config_save(&config));
  strcpy(config.log_format, "text");
  config.log_max_files = 0;
  cr_assert_not(config_save(&config));
  config.log_max_files = 5;

  char path[256];
  snprintf(path, sizeof(path), "%s/log.toml", home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  fputs("[log]\nlevel = \"debug\"\ncategories = \"engine=debug\"\n"
        "format = \"json\"\nmax_size_mb = 7\nmax_files = 2\n",
        file);
  fclose(file);
  config_init(path);
  config_get(&config);
  cr_assert_str_eq(config.log_level, "debug");
  cr_assert_str_eq(config.log_categories, "engine=debug");
  cr_assert_str_eq(config.log_format, "json");
  cr_assert_eq(config.log_max_size_mb, 7);
  cr_assert_eq(config.log_max_files, 2);

  file = fopen(path, "w");
  cr_assert_not_null(file);
  fputs("[log]\nlevel = \"loud\"\ncategories = \"engine=loud\"\n"
        "format = \"xml\"\nmax_size_mb = 0\nmax_files = 0\n",
        file);
  fclose(file);
  config_init(path);
  config_get(&config);
  cr_assert_str_eq(config.log_level, "info");
  cr_assert_str_empty(config.log_categories);
  cr_assert_str_eq(config.log_format, "text");
  cr_assert_eq(config.log_max_size_mb, 1);
  cr_assert_eq(config.log_max_files, 1);

  unlink(path);
  remove_home(home);
}

Test(config, invalid_mode_and_missing_proxy_host_fall_back_to_none) {
  char home[64];
  isolated_home(home);
  char path[256];
  snprintf(path, sizeof(path), "%s/proxy.toml", home);
  FILE *fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[proxy]\nmode = 99\nurl = \"http://127.0.0.1:3128\"\n", fp);
  fclose(fp);
  config_init(path);
  DownloadManagerConfig loaded;
  config_get(&loaded);
  cr_assert_eq(loaded.proxy_mode, PROXY_NONE);

  fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[proxy]\nmode = 1\nurl = \"http://\"\n", fp);
  fclose(fp);
  config_init(path);
  config_get(&loaded);
  cr_assert_eq(loaded.proxy_mode, PROXY_NONE);

  fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[proxy]\nmode = 1\nurl = \"\"\n", fp);
  fclose(fp);
  config_init(path);
  config_get(&loaded);
  cr_assert_eq(loaded.proxy_mode, PROXY_NONE);

  fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[proxy]\nmode = 1\nurl = \"127.0.0.1:3128\"\n", fp);
  fclose(fp);
  config_init(path);
  config_get(&loaded);
  cr_assert_eq(loaded.proxy_mode, PROXY_NONE);
  unlink(path);
  remove_home(home);
}

Test(config, network_controls_round_trip_and_clamp_on_load) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_connections_per_download, 8);
  cr_assert_str_eq(config.user_agent, "cdm/0.1");
  cr_assert_eq(config.connect_timeout_sec, 10);
  cr_assert_eq(config.transfer_timeout_sec, 30);
  config.max_connections_per_download = 12;
  snprintf(config.user_agent, sizeof(config.user_agent), "cdm-test/1.0");
  config.connect_timeout_sec = 45;
  config.transfer_timeout_sec = 240;
  cr_assert(config_save(&config));
  config_init(NULL);
  config_get(&config);
  cr_assert_eq(config.max_connections_per_download, 12);
  cr_assert_str_eq(config.user_agent, "cdm-test/1.0");
  cr_assert_eq(config.connect_timeout_sec, 45);
  cr_assert_eq(config.transfer_timeout_sec, 240);

  char path[256];
  snprintf(path, sizeof(path), "%s/network.toml", home);
  FILE *fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[downloads]\nmax_connections_per_download = -3\n"
        "user_agent = \"\"\n[timeouts]\nconnect_sec = 0\n"
        "transfer_sec = 99999\n", fp);
  cr_assert_eq(fclose(fp), 0);
  config_init(path);
  config_get(&config);
  cr_assert_eq(config.max_connections_per_download, 1);
  cr_assert_str_eq(config.user_agent, "cdm/0.1");
  cr_assert_eq(config.connect_timeout_sec, 1);
  cr_assert_eq(config.transfer_timeout_sec, 3600);

  fp = fopen(path, "w");
  cr_assert_not_null(fp);
  fputs("[downloads]\nmax_connections_per_download = 99\n"
        "[timeouts]\nconnect_sec = 999\ntransfer_sec = -2\n", fp);
  cr_assert_eq(fclose(fp), 0);
  config_init(path);
  config_get(&config);
  cr_assert_eq(config.max_connections_per_download, 16);
  cr_assert_eq(config.connect_timeout_sec, 600);
  cr_assert_eq(config.transfer_timeout_sec, 1);
  unlink(path);
  remove_home(home);
}

Test(config, json_apply_round_trips_and_bumps_version) {
  char home[64];
  isolated_home(home);

  uint64_t before = config_version();
  char request[2048];
  snprintf(request, sizeof(request),
           "{\"base_version\":%llu,\"config\":{"
           "\"downloads\":{\"max_concurrent\":7,"
           "\"default_directory\":\"%s/Downloads\","
           "\"max_connections_per_download\":4,"
           "\"user_agent\":\"cdm-json/2\"},"
           "\"retry\":{\"max_attempts\":9,\"base_delay_sec\":3,"
           "\"max_delay_sec\":30},"
           "\"throttle\":{\"max_speed_bytes_per_sec\":12345},"
           "\"timeouts\":{\"connect_sec\":20,\"transfer_sec\":90},"
           "\"ui\":{\"clipboard_monitor\":true}}}",
           (unsigned long long)before, home);

  char *response = NULL;
  char error[256] = {0};
  cr_assert(config_apply_json(request, &response, error, sizeof(error)), "%s",
            error);
  cr_assert_not_null(response);
  cr_assert(strstr(response, "\"ok\":true") != NULL);
  free(response);

  cr_assert_gt(config_version(), before);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 7);
  cr_assert_eq(config.max_connections_per_download, 4);
  cr_assert_str_eq(config.user_agent, "cdm-json/2");
  cr_assert_eq(config.retry_max_attempts, 9);
  cr_assert_eq(config.retry_base_delay_sec, 3);
  cr_assert_eq(config.retry_max_delay_sec, 30);
  cr_assert_eq(config.max_speed_bytes_per_sec, 12345);
  cr_assert_eq(config.connect_timeout_sec, 20);
  cr_assert_eq(config.transfer_timeout_sec, 90);
  cr_assert(config.clipboard_monitor);

  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  struct stat info;
  cr_assert_eq(stat(path, &info), 0);
  cr_assert_eq(info.st_mode & 0777, 0600);
  remove_home(home);
}

Test(config, json_apply_rejects_stale_base_version) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  config.max_concurrent_downloads = 5;
  cr_assert(config_save(&config));

  char *response = NULL;
  char error[256] = {0};
  cr_assert_not(config_apply_json(
      "{\"base_version\":0,\"config\":{\"downloads\":{\"max_concurrent\":1}}}",
      &response, error, sizeof(error)));
  cr_assert_not_null(response);
  cr_assert(strstr(response, "version_conflict") != NULL);
  free(response);

  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 5);
  remove_home(home);
}

Test(config, json_apply_rejects_wrong_types) {
  char home[64];
  isolated_home(home);
  char request[256];
  snprintf(request, sizeof(request),
           "{\"base_version\":%llu,\"config\":{\"downloads\":{"
           "\"max_concurrent\":\"many\"}}}",
           (unsigned long long)config_version());
  char *response = NULL;
  char error[256] = {0};
  cr_assert_not(config_apply_json(request, &response, error, sizeof(error)));
  cr_assert_not_null(response);
  cr_assert(strstr(response, "invalid_field") != NULL);
  cr_assert(strstr(response, "downloads.max_concurrent") != NULL);
  free(response);
  remove_home(home);
}

Test(config, json_describe_redacts_password_and_preserves_it_on_update) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  config.proxy_mode = PROXY_HTTP;
  snprintf(config.proxy_url, sizeof(config.proxy_url), "http://127.0.0.1:3128");
  snprintf(config.proxy_username, sizeof(config.proxy_username), "alice");
  snprintf(config.proxy_password, sizeof(config.proxy_password), "secret");
  cr_assert(config_save(&config));

  char *described = config_describe_json();
  cr_assert_not_null(described);
  cr_assert(strstr(described, "\"has_password\":true") != NULL);
  cr_assert(strstr(described, "\"password\"") == NULL);
  free(described);

  char request[512];
  snprintf(request, sizeof(request),
           "{\"base_version\":%llu,\"config\":{\"proxy\":{"
           "\"mode\":1,\"url\":\"http://127.0.0.1:3129\","
           "\"username\":\"bob\"}}}",
           (unsigned long long)config_version());
  char *response = NULL;
  char error[256] = {0};
  cr_assert(config_apply_json(request, &response, error, sizeof(error)), "%s",
            error);
  free(response);

  config_get(&config);
  cr_assert_str_eq(config.proxy_url, "http://127.0.0.1:3129");
  cr_assert_str_eq(config.proxy_username, "bob");
  cr_assert_str_eq(config.proxy_password, "secret");
  remove_home(home);
}

Test(config, json_apply_can_replace_password) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  config.proxy_mode = PROXY_HTTP;
  snprintf(config.proxy_url, sizeof(config.proxy_url), "http://127.0.0.1:3128");
  snprintf(config.proxy_password, sizeof(config.proxy_password), "old");
  cr_assert(config_save(&config));

  char request[512];
  snprintf(request, sizeof(request),
           "{\"base_version\":%llu,\"config\":{\"proxy\":{"
           "\"password\":\"new-secret\"}}}",
           (unsigned long long)config_version());
  char *response = NULL;
  char error[256] = {0};
  cr_assert(config_apply_json(request, &response, error, sizeof(error)), "%s",
            error);
  free(response);

  config_get(&config);
  cr_assert_str_eq(config.proxy_password, "new-secret");
  remove_home(home);
}

Test(config, config_version_is_written_and_current) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert(config_save(&config));
  cr_assert_eq(config_schema_version(), 3);

  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  char *text = read_text_file(path);
  cr_assert_not_null(text);
  cr_assert(strstr(text, "config_version = 3") != NULL, "%s", text);
  free(text);
  char error[256] = {0};
  cr_assert(config_check_file(path, error, sizeof(error)), "%s", error);
  remove_home(home);
}

Test(config, bandwidth_strings_validate_and_round_trip) {
  char home[64], path[256];
  isolated_home(home);
  ensure_config_dir(home);
  config_get_file_path(path, sizeof(path));

  FILE *cases = fopen(CDM_TEST_SOURCE_DIR "/fixtures/speed_limits.txt", "r");
  cr_assert_not_null(cases);
  char line[256];
  while (fgets(line, sizeof(line), cases)) {
    char *expected = strchr(line, '|');
    cr_assert_not_null(expected);
    *expected++ = '\0';
    char *canonical = strchr(expected, '|');
    cr_assert_not_null(canonical);
    *canonical++ = '\0';
    canonical[strcspn(canonical, "\r\n")] = '\0';

    FILE *file = fopen(path, "w");
    cr_assert_not_null(file);
    cr_assert_gt(fprintf(file, "config_version = 3\n[throttle]\n"
                               "max_speed = \"%s\"\n"
                               "max_speed_bytes_per_sec = 42\n",
                        line), 0);
    cr_assert_eq(fclose(file), 0);

    char error[256];
    if (strcmp(expected, "-") == 0) {
      cr_assert_not(config_check_file(path, error, sizeof(error)), "%s", line);
      cr_assert_not_null(strstr(error, "throttle.max_speed"), "%s", error);
      continue;
    }

    cr_assert(config_check_file(path, error, sizeof(error)), "%s: %s", line, error);
    config_init(NULL);
    DownloadManagerConfig config;
    config_get(&config);
    cr_assert_eq(config.max_speed_bytes_per_sec, strtoull(expected, NULL, 10),
                 "%s", line);
    cr_assert(config_save(&config));
    cr_assert_eq(config_get_max_speed_bytes_per_sec(), config.max_speed_bytes_per_sec);
    char setting[128];
    snprintf(setting, sizeof(setting), "max_speed = \"%s\"", canonical);
    char *saved = read_text_file(path);
    cr_assert_not_null(saved);
    cr_assert_not_null(strstr(saved, setting), "%s", saved);
    cr_assert_null(strstr(saved, "max_speed_bytes_per_sec"));
    free(saved);
  }
  fclose(cases);
  remove_home(home);
}

Test(config, legacy_bandwidth_limit_migrates_on_save) {
  char home[64], path[256];
  isolated_home(home);
  ensure_config_dir(home);
  config_get_file_path(path, sizeof(path));
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("config_version = 3\n[throttle]\n"
                     "max_speed_bytes_per_sec = 5242880\n"
                     "[extension]\nkeep = true\n", file), 0);
  cr_assert_eq(fclose(file), 0);

  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_speed_bytes_per_sec, 5242880);
  cr_assert(config_save(&config));
  cr_assert_eq(config_get_max_speed_bytes_per_sec(), 5242880);
  char *saved = read_text_file(path);
  cr_assert_not_null(saved);
  cr_assert_not_null(strstr(saved, "max_speed = \"5 MB/s\""), "%s", saved);
  cr_assert_null(strstr(saved, "max_speed_bytes_per_sec"));
  cr_assert_not_null(strstr(saved, "keep = true"));
  free(saved);
  remove_home(home);
}

Test(config, legacy_file_without_version_is_migrated) {
  char home[64];
  isolated_home(home);
  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  ensure_config_dir(home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("[downloads]\nmax_concurrent = 9\n", file), 0);
  cr_assert_eq(fclose(file), 0);

  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 9);

  char *text = read_text_file(path);
  cr_assert_not_null(text);
  cr_assert(strstr(text, "config_version = 3") != NULL,
            "legacy file was not migrated:\n%s", text);
  cr_assert(strstr(text, "max_concurrent = 9") != NULL, "%s", text);
  free(text);
  remove_home(home);
}

Test(config, newer_config_version_is_refused_without_clobbering) {
  char home[64];
  isolated_home(home);
  DownloadManagerConfig config;
  config_get(&config);
  config.max_concurrent_downloads = 5;
  cr_assert(config_save(&config));

  char path[256];
  snprintf(path, sizeof(path), "%s/newer.toml", home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("config_version = 99\n[downloads]\nmax_concurrent = 1\n",
                     file),
               0);
  cr_assert_eq(fclose(file), 0);

  char error[256] = {0};
  cr_assert_not(config_check_file(path, error, sizeof(error)));
  cr_assert(strstr(error, "newer") != NULL, "%s", error);
  cr_assert(strstr(error, "99") != NULL, "%s", error);

  config_init(path);
  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 5);
  unlink(path);
  remove_home(home);
}

Test(config, unknown_keys_and_sections_survive_save) {
  char home[64];
  isolated_home(home);
  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  ensure_config_dir(home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("config_version = 1\n[downloads]\nmax_concurrent = 4\n"
                     "future_key = 7\n[custom]\nkeep = \"yes\"\n",
                     file),
               0);
  cr_assert_eq(fclose(file), 0);

  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 4);
  config.max_concurrent_downloads = 6;
  cr_assert(config_save(&config));

  char *text = read_text_file(path);
  cr_assert_not_null(text);
  cr_assert(strstr(text, "max_concurrent = 6") != NULL, "%s", text);
  cr_assert(strstr(text, "future_key = 7") != NULL, "%s", text);
  cr_assert(strstr(text, "[custom]") != NULL, "%s", text);
  cr_assert(strstr(text, "keep = \"yes\"") != NULL, "%s", text);
  cr_assert(strstr(text, "config_version = 3") != NULL, "%s", text);
  free(text);
  remove_home(home);
}

Test(config, keyring_marker_resolves_environment_fallback) {
  char home[64];
  isolated_home(home);
  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  ensure_config_dir(home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("config_version = 1\n[proxy]\nmode = 1\n"
                     "url = \"http://127.0.0.1:3128\"\n"
                     "password = \"@keyring\"\n",
                     file),
               0);
  cr_assert_eq(fclose(file), 0);
  cr_assert_eq(setenv("CDM_PROXY_PASSWORD", "from-environment", 1), 0);

  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_str_eq(config.proxy_password, "from-environment");
  cr_assert(config.proxy_password_managed);
  cr_assert(config.proxy_password_from_env);

  char *described = config_describe_json();
  cr_assert_not_null(described);
  cr_assert(strstr(described, "\"has_password\":true") != NULL);
  cr_assert(strstr(described, "from-environment") == NULL);
  free(described);

  config.max_concurrent_downloads = 4;
  cr_assert(config_save(&config));
  char *text = read_text_file(path);
  cr_assert_not_null(text);
  cr_assert(strstr(text, "password = \"@keyring\"") != NULL, "%s", text);
  cr_assert(strstr(text, "from-environment") == NULL, "%s", text);
  free(text);
  unsetenv("CDM_PROXY_PASSWORD");
  remove_home(home);
}

Test(config, keyring_marker_is_preserved_when_secret_is_unavailable) {
  char home[64];
  isolated_home(home);
  char path[256];
  snprintf(path, sizeof(path), "%s/.config/cdm/config.toml", home);
  ensure_config_dir(home);
  FILE *file = fopen(path, "w");
  cr_assert_not_null(file);
  cr_assert_gt(fputs("config_version = 1\n[proxy]\nmode = 1\n"
                     "url = \"http://127.0.0.1:3128\"\n"
                     "password = \"@keyring\"\n",
                     file),
               0);
  cr_assert_eq(fclose(file), 0);

  config_init(NULL);
  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_str_empty(config.proxy_password);
  cr_assert(config.proxy_password_managed);

  char *described = config_describe_json();
  cr_assert_not_null(described);
  cr_assert(strstr(described, "\"has_password\":false") != NULL);
  free(described);

  config.max_concurrent_downloads = 2;
  cr_assert(config_save(&config));
  char *text = read_text_file(path);
  cr_assert_not_null(text);
  cr_assert(strstr(text, "password = \"@keyring\"") != NULL, "%s", text);
  free(text);
  remove_home(home);
}

Test(config, disabled_keyring_reports_failure_and_env_fallback) {
  char home[64];
  isolated_home(home);
  cr_assert_not(cdm_secret_available());
  char value[32];
  cr_assert_eq(cdm_secret_load(CDM_SECRET_PROXY_PASSWORD, value, sizeof(value)),
               -1);
  cr_assert_eq(cdm_secret_store(CDM_SECRET_PROXY_PASSWORD, "ignored"), -1);
  cr_assert_eq(setenv("CDM_PROXY_PASSWORD", "env-only", 1), 0);
  cr_assert_str_eq(cdm_secret_env_fallback(CDM_SECRET_PROXY_PASSWORD),
                   "env-only");
  cr_assert_null(cdm_secret_env_fallback("unknown-account"));
  unsetenv("CDM_PROXY_PASSWORD");
  remove_home(home);
}

Test(config, keyring_round_trip_when_backend_is_available) {
  char home[64];
  isolated_home(home);
  unsetenv("CDM_DISABLE_KEYRING");
  if (!cdm_secret_available())
    cr_skip_test("no reachable OS keyring");
  char account[64];
  snprintf(account, sizeof(account), "test-%ld", (long)getpid());
  cr_assert_eq(cdm_secret_store(account, "temporary-secret"), 0);
  char value[64];
  cr_assert_eq(cdm_secret_load(account, value, sizeof(value)), 0);
  cr_assert_str_eq(value, "temporary-secret");
  cr_assert_eq(cdm_secret_erase(account), 0);
  cr_assert_eq(cdm_secret_load(account, value, sizeof(value)), 1);
  setenv("CDM_DISABLE_KEYRING", "1", 1);
  remove_home(home);
}

Test(config, golden_fixture_matches_shared_json) {
  char home[64];
  isolated_home(home);

  char fixture[512];
  snprintf(fixture, sizeof(fixture), "%s/fixtures/config_golden.toml",
           CDM_TEST_SOURCE_DIR);
  config_init(fixture);

  DownloadManagerConfig config;
  config_get(&config);
  cr_assert_eq(config.max_concurrent_downloads, 6);
  cr_assert_eq(config.max_connections_per_download, 4);
  cr_assert_str_eq(config.user_agent, "cdm-schema-test/1.0");
  cr_assert_eq(config.retry_max_attempts, 7);
  cr_assert_eq(config.retry_base_delay_sec, 3);
  cr_assert_eq(config.retry_max_delay_sec, 42);
  cr_assert_eq(config.max_speed_bytes_per_sec, 1048576);
  cr_assert_eq(config.connect_timeout_sec, 15);
  cr_assert_eq(config.transfer_timeout_sec, 120);
  cr_assert(config.allow_shutdown);
  cr_assert_not(config.allow_sleep);
  cr_assert(config.allow_command);
  cr_assert(config.clipboard_monitor);
  cr_assert_str_eq(config.ui_theme, "light");
  cr_assert_eq(config.proxy_mode, PROXY_HTTP);
  cr_assert_str_eq(config.proxy_url, "http://127.0.0.1:3128");
  cr_assert_str_eq(config.proxy_username, "fixture-user");
  cr_assert_str_eq(config.proxy_password, "fixture-secret");
  cr_assert_str_eq(config.scanner_command, "/bin/true");
  cr_assert_str_eq(config.scanner_args, "--scan");

  char *described = config_describe_json();
  cr_assert_not_null(described);
  cJSON *actual_root = cJSON_Parse(described);
  free(described);
  cr_assert_not_null(actual_root);
  cJSON *actual = cJSON_GetObjectItemCaseSensitive(actual_root, "config");
  cr_assert_not_null(actual);
  /* default_directory is computed from $HOME on both sides, so the shared
   * golden JSON deliberately omits it. */
  cJSON *downloads = cJSON_GetObjectItemCaseSensitive(actual, "downloads");
  cr_assert_not_null(downloads);
  cJSON_DeleteItemFromObjectCaseSensitive(downloads, "default_directory");

  char golden_path[512];
  snprintf(golden_path, sizeof(golden_path), "%s/fixtures/config_golden.json",
           CDM_TEST_SOURCE_DIR);
  char *golden_text = read_text_file(golden_path);
  cr_assert_not_null(golden_text);
  cJSON *golden = cJSON_Parse(golden_text);
  free(golden_text);
  cr_assert_not_null(golden);
  cr_assert(cJSON_Compare(actual, golden, 1),
            "daemon JSON does not match tests/fixtures/config_golden.json");
  cJSON_Delete(golden);
  cJSON_Delete(actual_root);
  remove_home(home);
}
