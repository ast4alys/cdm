// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "cli.h"

#include "../persistence/export.h"
#include "../platform/file_io.h"
#include "../platform/install_source.h"
#include "../platform/ipc_socket.h"
#include "../platform/log_sink.h"
#include "../platform/paths.h"
#include "../platform/thread.h"
#include "../platform/update.h"
#include "../update/apply.h"
#include "../update/checker.h"
#include "../update/helper.h"
#include "../update/manifest.h"
#include "../update/policy.h"
#include "../update/service.h"
#include "../update/state.h"
#include "../update/version.h"
#include "../utils/config.h"
#include "../utils/i18n.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "../vendor/cJSON.h"
#include "cdm_version.h"
#include "platform/ipc_protocol.h"

#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#define fileno _fileno
#define strtok_r strtok_s
#else
#include <unistd.h>
#endif

/* Helpers */

/**
 * Parse --cookie, --referrer, --sha256, --limit, --header from
 * argv[i..argc-1] and fill *opts_out.
 *
 * @return true if any option was present (so opts_out is meaningful)
 */
static bool parse_u64(const char *text, uint64_t *out) {
  if (!text || text[0] == '\0' || text[0] == '-')
    return false;
  errno = 0;
  char *end = NULL;
  unsigned long long value = strtoull(text, &end, 10);
  if (errno == ERANGE || end == text || *end != '\0')
    return false;
  *out = (uint64_t)value;
  return true;
}

static bool parse_id(const char *text, uint32_t *out) {
  uint64_t value = 0;
  if (!parse_u64(text, &value) || value == 0 || value > UINT32_MAX)
    return false;
  *out = (uint32_t)value;
  return true;
}

static bool parse_add_options(int argc, char **argv, int first_opt_index,
                              char *headers_buf, size_t headers_capacity,
                              IpcDownloadOptions *opts_out, bool *valid_out) {
  const char *cookie = NULL;
  const char *referrer = NULL;
  const char *sha256 = NULL;
  uint64_t speed_limit = 0;
  bool has_options = false;
  bool valid = (argc - first_opt_index) % 2 == 0;

  for (int i = first_opt_index; i + 1 < argc; i += 2) {
    if (strcmp(argv[i], "--cookie") == 0) {
      cookie = argv[i + 1];
      has_options = true;
    } else if (strcmp(argv[i], "--referrer") == 0) {
      referrer = argv[i + 1];
      has_options = true;
    } else if (strcmp(argv[i], "--sha256") == 0) {
      sha256 = argv[i + 1];
      has_options = true;
    } else if (strcmp(argv[i], "--limit") == 0) {
      if (!parse_u64(argv[i + 1], &speed_limit)) {
        LOG_WARN("Invalid speed limit: %s", argv[i + 1]);
        valid = false;
      }
      has_options = true;
    } else if (strcmp(argv[i], "--header") == 0) {
      size_t current_len = strlen(headers_buf);
      size_t value_len = strlen(argv[i + 1]);
      size_t separator_len = headers_buf[0] ? 1 : 0;
      if (current_len + separator_len + value_len >= headers_capacity) {
        LOG_WARN("Header is too long");
        valid = false;
      } else {
        if (separator_len)
          headers_buf[current_len++] = '\n';
        memcpy(headers_buf + current_len, argv[i + 1], value_len + 1);
      }
      has_options = true;
    } else {
      LOG_WARN("Unknown flag: %s", argv[i]);
      valid = false;
    }
  }

  *opts_out = (IpcDownloadOptions){
      .cookie = cookie,
      .referrer = referrer,
      .extra_headers = headers_buf[0] ? headers_buf : NULL,
      .expected_sha256 = sha256,
      .speed_limit_bps = speed_limit,
  };

  *valid_out = valid;
  return has_options;
}

static void print_list_row(const IpcDownloadRecord *row) {
  const char *filename = strrchr(row->dest_path, '/');
  filename = filename ? filename + 1 : row->dest_path;
  char percent[16], size[32];
  if (row->progress < 0)
    snprintf(percent, sizeof(percent), "?");
  else
    snprintf(percent, sizeof(percent), "%.0f%%", row->progress * 100.0f);
  if (row->total_size)
    snprintf(size, sizeof(size), "%llu",
             (unsigned long long)row->total_size);
  else
    snprintf(size, sizeof(size), "?");
  printf("%u\t%s\t%s\t%s\t", row->id, row->status, percent, size);
  for (const char *p = filename; *p; p++)
    putchar(*p == '\t' || *p == '\n' || *p == '\r' ? ' ' : *p);
  putchar('\n');
}

static int run_list(IpcConnection sock, uint16_t daemon_version, int argc, char **argv) {
  uint32_t offset = 0, limit = 100;
  char status[16] = {0};
  if ((argc - 2) % 2 != 0) {
    fprintf(stderr, "%s\n", tr("cli.usage.list"));
    return 1;
  }
  for (int i = 2; i < argc; i += 2) {
    uint64_t value;
    if (strcmp(argv[i], "--offset") == 0) {
      if (!parse_u64(argv[i + 1], &value) || value > UINT32_MAX) {
        fprintf(stderr, "%s %s\n", tr("cli.error.invalid_offset"), argv[i + 1]);
        return 1;
      }
      offset = (uint32_t)value;
    } else if (strcmp(argv[i], "--limit") == 0) {
      if (!parse_u64(argv[i + 1], &value) || value == 0 ||
          value > IPC_LIST_PAGE_MAX) {
        fprintf(stderr, "%s%d\n", tr("cli.error.invalid_limit"), IPC_LIST_PAGE_MAX);
        return 1;
      }
      limit = (uint32_t)value;
    } else if (strcmp(argv[i], "--status") == 0) {
      size_t length = strlen(argv[i + 1]);
      if (length == 0 || length >= sizeof(status)) {
        fprintf(stderr, "%s\n", tr("cli.error.invalid_status"));
        return 1;
      }
      for (size_t j = 0; j < length; j++)
        status[j] = (char)toupper((unsigned char)argv[i + 1][j]);
      if (strcmp(status, "QUEUED") && strcmp(status, "ACTIVE") &&
          strcmp(status, "PAUSED") && strcmp(status, "DONE") &&
          strcmp(status, "ERROR") && strcmp(status, "CANCELED")) {
        fprintf(stderr, "%s: %s\n", tr("cli.error.invalid_status"), argv[i + 1]);
        return 1;
      }
    } else {
      fprintf(stderr, "%s %s\n", tr("cli.error.unknown_list_flag"), argv[i]);
      return 1;
    }
  }

  if (daemon_version < 2) {
    fprintf(stderr, "%s\n", tr("cli.error.list_size_unsupported"));
    return 1;
  }
  IpcDownloadRecord *rows = calloc(IPC_LIST_PAGE_MAX, sizeof(*rows));
  if (!rows)
    return 1;
  uint32_t raw_offset = status[0] ? 0 : offset;
  uint64_t matched = 0;
  uint32_t printed = 0;
  bool header_printed = false;
  int result = 0;
  while (printed < limit) {
    uint32_t total = 0;
    uint32_t request_limit = status[0] ? IPC_LIST_PAGE_MAX : limit;
    int count = ipc_send_list_page_with_size(sock, raw_offset, request_limit,
                                              rows, IPC_LIST_PAGE_MAX, &total);
    if (count < 0) {
      fprintf(stderr, "%s\n", tr("cli.error.list_ipc"));
      result = 1;
      break;
    }
    if (!header_printed) {
      puts(tr("cli.list.header"));
      header_printed = true;
    }
    for (int i = 0; i < count && printed < limit; i++) {
      if (status[0] && strcmp(rows[i].status, status) != 0)
        continue;
      if (status[0] && matched++ < offset)
        continue;
      print_list_row(&rows[i]);
      printed++;
    }
    uint64_t next_offset = (uint64_t)raw_offset + (uint32_t)count;
    if (count == 0 || next_offset >= total || !status[0])
      break;
    raw_offset = (uint32_t)next_offset;
  }
  free(rows);
  return result;
}

#ifndef CDM_WINDOWS_LIFECYCLE
static int run_export(IpcConnection sock, uint16_t daemon_version, int argc,
                      char **argv) {
  const char *destination = NULL;
  bool history = false, secrets = false;
  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--out") == 0 && i + 1 < argc && !destination)
      destination = argv[++i];
    else if (strcmp(argv[i], "--include-history") == 0 && !history)
      history = true;
    else if (strcmp(argv[i], "--include-secrets") == 0 && !secrets)
      secrets = true;
    else {
      fprintf(stderr, "%s\n", tr("cli.usage.export"));
      return 1;
    }
  }
  if (!destination || !destination[0]) {
    fprintf(stderr, "%s\n", tr("cli.usage.export"));
    return 1;
  }
  if (secrets)
    fprintf(stderr, "%s\n", tr("cli.warn.export_secrets"));
  if (history)
    fprintf(stderr, "%s\n", tr("cli.warn.export_history"));
  if (export_json_file(sock, daemon_version, destination, history, secrets) != 0) {
    fprintf(stderr, "%s\n", tr("cli.error.export"));
    return 1;
  }
  printf("%s %s\n", tr("cli.exported"), destination);
  return 0;
}

static int run_import(IpcConnection sock, uint16_t daemon_version, int argc,
                      char **argv) {
  const char *source = NULL;
  bool replace = false, mode_set = false, yes = false;
  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--in") == 0 && i + 1 < argc && !source)
      source = argv[++i];
    else if (strcmp(argv[i], "--merge") == 0 && !mode_set)
      mode_set = true;
    else if (strcmp(argv[i], "--replace") == 0 && !mode_set) {
      mode_set = true;
      replace = true;
    } else if (strcmp(argv[i], "--yes") == 0 && !yes)
      yes = true;
    else {
      fprintf(stderr, "%s\n", tr("cli.usage.import"));
      return 1;
    }
  }
  if (!source || !source[0] || (yes && !replace)) {
    fprintf(stderr, "%s\n", tr("cli.usage.import"));
    return 1;
  }
  if (daemon_version < 12) {
    fprintf(stderr, "%s\n", tr("cli.error.import_version"));
    return 1;
  }
  if (replace && !yes) {
    if (!file_stdin_is_terminal()) {
      fprintf(stderr, "%s\n", tr("cli.error.import_yes"));
      return 1;
    }
    char answer[16];
    fputs(tr("cli.import.confirm"), stderr);
    if (!fgets(answer, sizeof(answer), stdin) ||
        (strcmp(answer, "y\n") != 0 && strcmp(answer, "yes\n") != 0))
      return 1;
  }
  /* TODO(platform): choose the native path canonicalization/console prompt. */
  char resolved[4096];
  if (!file_resolve_existing(source, resolved, sizeof(resolved))) {
    fprintf(stderr, "%s %s\n", tr("cli.error.import_file"), strerror(errno));
    return 1;
  }
  IpcResult result = IPC_RESULT_ERROR;
  if (ipc_send_import_json_v1(sock, resolved, replace, &result) != 0 ||
      result != IPC_RESULT_OK) {
    fprintf(stderr, "%s (%s)\n", tr("cli.error.import"),
            result == IPC_RESULT_REJECTED ? tr("cli.error.import_rejected")
                                          : tr("cli.error.import_daemon"));
    return 1;
  }
  puts(tr(replace ? "cli.import.replaced" : "cli.import.merged"));
  return 0;
}

#endif
static int submit_add(IpcConnection sock, uint16_t daemon_version, const char *url,
                      const char *dest_dir, const IpcDownloadOptions *opts) {
  IpcDownloadOptions selected_opts = opts ? *opts : (IpcDownloadOptions){0};
  selected_opts.auto_directory = !dest_dir || !dest_dir[0];
  char filename[512];
  char full_path[IPC_MAX_PATH_LEN];
  char unique_path[IPC_MAX_PATH_LEN];
  if (!dest_dir || !dest_dir[0])
    dest_dir = config_get_default_download_dir();
  path_filename_from_url(url, filename, sizeof(filename));
  bool prepared = path_join(dest_dir, filename, full_path, sizeof(full_path));
  if (prepared && selected_opts.auto_directory && daemon_version >= 6)
    memcpy(unique_path, full_path, strlen(full_path) + 1);
  else if (prepared)
    prepared = path_make_unique(full_path, unique_path, sizeof(unique_path));
  if (!prepared) {
    fprintf(stderr, "%s\n", tr("cli.error.destination"));
    return 1;
  }
  IpcAddResponse add = {0};
  if (daemon_version >= 6) {
    if (ipc_send_add_download_v3(sock, url, unique_path, &selected_opts,
                                 true, &add) != 0)
      add.result = IPC_RESULT_ERROR;
  } else if (daemon_version >= 3) {
    if (ipc_send_add_download_v2(sock, url, unique_path, opts, true, &add) != 0)
      add.result = IPC_RESULT_ERROR;
  } else {
    add.id = ipc_send_add_download_auto(sock, url, unique_path, opts);
    add.result = add.id ? IPC_RESULT_OK : IPC_RESULT_ERROR;
  }
  if (!add.id) {
    fprintf(stderr, "%s\n", tr("cli.error.add_rejected"));
    return 1;
  }
  if (add.result == IPC_RESULT_REJECTED)
    printf("%s %u)\n", tr("cli.add.duplicate"), add.id);
  else
    printf("%s %u%s %s%s\n", tr("cli.add.created"), add.id,
           tr("cli.add.initial_path"), unique_path,
           tr("cli.add.final_note"));
  return 0;
}

static bool batch_url_valid(const char *url) {
  const char *host = NULL;
  if (strncmp(url, "https://", 8) == 0)
    host = url + 8;
  else if (strncmp(url, "http://", 7) == 0)
    host = url + 7;
  if (!host || !*host || *host == '/' || *host == '?' || *host == '#')
    return false;
  for (const unsigned char *p = (const unsigned char *)url; *p; ++p)
    if (isspace(*p) || iscntrl(*p))
      return false;
  return true;
}

static int run_batch_add(IpcConnection sock, uint16_t daemon_version, const char *file,
                         const char *dest_dir) {
  FILE *fp = fopen(file, "r");
  if (!fp) {
    fprintf(stderr, "%s %s\n", tr("cli.error.url_file"), strerror(errno));
    return 2;
  }
  char line[4096];
  unsigned long line_number = 0;
  int result = 0;
  while (fgets(line, sizeof(line), fp)) {
    line_number++;
    size_t length = strlen(line);
    bool complete = length && line[length - 1] == '\n';
    if (!complete && !feof(fp)) {
      int ch;
      while ((ch = fgetc(fp)) != '\n' && ch != EOF) {}
      fprintf(stderr, "%s %lu: %s\n", tr("cli.batch.line"), line_number,
              tr("cli.error.url_long"));
      result = 1;
      continue;
    }
    while (length && (line[length - 1] == '\n' ||
                      line[length - 1] == '\r' ||
                      isspace((unsigned char)line[length - 1])))
      line[--length] = '\0';
    char *url = line;
    while (isspace((unsigned char)*url))
      url++;
    if (!*url || *url == '#')
      continue;
    printf("%s %lu: ", tr("cli.batch.line"), line_number);
    if (!batch_url_valid(url) ||
        submit_add(sock, daemon_version, url, dest_dir, NULL) != 0) {
      puts(tr("cli.batch.failed"));
      result = 1;
    }
  }
  if (ferror(fp)) {
    fprintf(stderr, "%s %s\n", tr("cli.error.url_file"), strerror(errno));
    result = 2;
  }
  fclose(fp);
  return result;
}
/* Configuration commands ------------------------------------------------- */

#define CONFIG_JSON_MAX 65536

/** Send a config request and read the daemon's length-prefixed JSON reply. */
static char *config_exchange(IpcConnection sock, MsgType type, const char *payload) {
  uint32_t length = payload ? (uint32_t)strlen(payload) : 0;
  MsgHeader header = {.length = length, .type = type};
  if (ipc_write_exact(sock, &header, sizeof(header)) != 0)
    return NULL;
  if (length > 0 && ipc_write_exact(sock, payload, length) != 0)
    return NULL;

  uint32_t reply_length = 0;
  if (ipc_read_exact(sock, &reply_length, sizeof(reply_length)) != 0 ||
      reply_length == 0 || reply_length > CONFIG_JSON_MAX)
    return NULL;
  char *reply = malloc((size_t)reply_length + 1);
  if (!reply)
    return NULL;
  if (ipc_read_exact(sock, reply, reply_length) != 0) {
    free(reply);
    return NULL;
  }
  reply[reply_length] = '\0';
  return reply;
}

/** Fetch the full config response object, or NULL on transport/parse error. */
static cJSON *config_fetch(IpcConnection sock) {
  char *reply = config_exchange(sock, MSG_CONFIG_GET_V1, NULL);
  if (!reply)
    return NULL;
  cJSON *root = cJSON_Parse(reply);
  free(reply);
  return root;
}

/** Look up a dotted `group.key` path inside a JSON object. */
static cJSON *config_lookup(cJSON *root, const char *path) {
  if (!root || !path)
    return NULL;
  char buffer[256];
  snprintf(buffer, sizeof(buffer), "%s", path);
  cJSON *node = root;
  char *save = NULL;
  for (char *part = strtok_r(buffer, ".", &save); part;
       part = strtok_r(NULL, ".", &save)) {
    if (!cJSON_IsObject(node))
      return NULL;
    node = cJSON_GetObjectItemCaseSensitive(node, part);
    if (!node)
      return NULL;
  }
  return node;
}

static void config_print_value(const cJSON *node) {
  if (cJSON_IsString(node) && node->valuestring)
    printf("%s\n", node->valuestring);
  else if (cJSON_IsBool(node))
    puts(cJSON_IsTrue(node) ? "true" : "false");
  else if (cJSON_IsNumber(node)) {
    double value = node->valuedouble;
    if (value == (double)(long long)value)
      printf("%lld\n", (long long)value);
    else
      printf("%g\n", value);
  } else {
    char *text = cJSON_PrintUnformatted(node);
    if (text) {
      puts(text);
      free(text);
    }
  }
}

/**
 * Replace `path` in `config` with `text`, keeping the existing scalar type.
 * Only paths that already exist are accepted, except `proxy.password`, which
 * is intentionally absent from GET replies.
 */
static bool config_assign(cJSON *config, const char *path, const char *text,
                          char *error, size_t error_size) {
  char buffer[256];
  snprintf(buffer, sizeof(buffer), "%s", path);
  char *save = NULL;
  char *part = strtok_r(buffer, ".", &save);
  if (!part) {
    snprintf(error, error_size, "Setting name is empty");
    return false;
  }
  cJSON *parent = config;
  char *leaf = part;
  while ((part = strtok_r(NULL, ".", &save))) {
    if (!cJSON_IsObject(parent)) {
      snprintf(error, error_size, "%s is not a settings group", leaf);
      return false;
    }
    parent = cJSON_GetObjectItemCaseSensitive(parent, leaf);
    if (!parent) {
      snprintf(error, error_size, "Unknown setting '%s'", path);
      return false;
    }
    leaf = part;
  }

  cJSON *current = cJSON_GetObjectItemCaseSensitive(parent, leaf);
  if (!current) {
    if (strcmp(path, "proxy.password") != 0) {
      snprintf(error, error_size, "Unknown setting '%s'", path);
      return false;
    }
    cJSON_AddStringToObject(parent, leaf, text);
    return true;
  }

  if (cJSON_IsBool(current)) {
    bool value;
    if (strcmp(text, "true") == 0 || strcmp(text, "1") == 0 ||
        strcmp(text, "yes") == 0)
      value = true;
    else if (strcmp(text, "false") == 0 || strcmp(text, "0") == 0 ||
             strcmp(text, "no") == 0)
      value = false;
    else {
      snprintf(error, error_size, "%s must be true or false", path);
      return false;
    }
    cJSON_ReplaceItemInObjectCaseSensitive(parent, leaf,
                                           cJSON_CreateBool(value));
    return true;
  }
  if (cJSON_IsNumber(current)) {
    errno = 0;
    char *end = NULL;
    long long value = strtoll(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0') {
      snprintf(error, error_size, "%s must be a whole number", path);
      return false;
    }
    cJSON_ReplaceItemInObjectCaseSensitive(parent, leaf,
                                           cJSON_CreateNumber((double)value));
    return true;
  }
  if (cJSON_IsString(current)) {
    cJSON_ReplaceItemInObjectCaseSensitive(parent, leaf,
                                           cJSON_CreateString(text));
    return true;
  }
  snprintf(error, error_size, "%s cannot be edited", path);
  return false;
}

static bool config_write_json_file(const char *destination, cJSON *root) {
  if (!*destination || strlen(destination) > 4000)
    return false;
  char *text = cJSON_Print(root);
  if (!text)
    return false;
  size_t length = strlen(text);
  char *line = malloc(length + 1);
  if (line) {
    memcpy(line, text, length);
    line[length] = '\n';
  }
  cJSON_free(text);
  bool ok = line && file_write_replace(destination, line, length + 1);
  free(line);
  return ok;
}

#define CONFIG_IMPORT_MAX (1024 * 1024)

static void config_usage(void);

static char *config_read_json_file(const char *source, char *error,
                                   size_t error_size) {
  errno = 0;
  char *buffer = file_read_bounded(source, CONFIG_IMPORT_MAX);
  if (!buffer)
    snprintf(error, error_size, "%s", errno == ENOMEM ? "Out of memory"
                                                      : "Could not read settings file");
  return buffer;
}

/** Reject unknown groups/keys before handing the patch to the daemon. */
static bool config_keys_known(const cJSON *reference, const cJSON *candidate,
                              const char *prefix, char *error,
                              size_t error_size) {
  if (!cJSON_IsObject(candidate)) {
    snprintf(error, error_size, "Setting group '%s' must be an object",
             prefix[0] ? prefix : "settings");
    return false;
  }
  for (const cJSON *item = candidate->child; item; item = item->next) {
    if (!item->string || !item->string[0]) {
      snprintf(error, error_size, "Settings contain an unnamed value");
      return false;
    }
    char path[256];
    int written = prefix[0]
                      ? snprintf(path, sizeof(path), "%s.%s", prefix,
                                 item->string)
                      : snprintf(path, sizeof(path), "%s", item->string);
    if (written < 0 || (size_t)written >= sizeof(path)) {
      snprintf(error, error_size, "Setting name is too long");
      return false;
    }
    const cJSON *existing =
        cJSON_GetObjectItemCaseSensitive(reference, item->string);
    if (!existing) {
      /* The password is intentionally absent from GET replies. */
      if (strcmp(path, "proxy.password") == 0)
        continue;
      snprintf(error, error_size, "Unknown setting '%s'", path);
      return false;
    }
    if (cJSON_IsObject(existing)) {
      if (!config_keys_known(existing, item, path, error, error_size))
        return false;
    } else if (cJSON_IsObject(item) || cJSON_IsArray(item) ||
               cJSON_IsNull(item)) {
      snprintf(error, error_size, "Invalid value for '%s'", path);
      return false;
    }
  }
  return true;
}

static int config_export(IpcConnection sock, int argc, char **argv) {
  const char *destination = NULL;
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "--out") == 0 && i + 1 < argc && !destination)
      destination = argv[++i];
    else if (argv[i][0] != '-' && !destination)
      destination = argv[i];
    else {
      config_usage();
      return 1;
    }
  }
  if (!destination || !destination[0]) {
    config_usage();
    return 1;
  }

  cJSON *reply = config_fetch(sock);
  cJSON *settings =
      reply ? cJSON_GetObjectItemCaseSensitive(reply, "config") : NULL;
  if (!cJSON_IsObject(settings)) {
    LOG_DEBUG("Config export: daemon reply has no config object");
    fprintf(stderr, "Could not read settings from the daemon.\n");
    cJSON_Delete(reply);
    return 1;
  }

  cJSON *document = cJSON_CreateObject();
  cJSON *copy = cJSON_Duplicate(settings, 1);
  if (copy) {
    /* Scanner arguments are marked secret in config/schema.toml. They stay
     * in the daemon/GET view for local editing, but ordinary exports omit
     * them; `cdm export --include-secrets` is the explicit archive path. */
    cJSON *security = cJSON_GetObjectItemCaseSensitive(copy, "security");
    if (security)
      cJSON_DeleteItemFromObjectCaseSensitive(security, "scanner_args");
  }
  bool ok = document && cJSON_AddNumberToObject(document, "version", 1) &&
            copy && cJSON_AddItemToObject(document, "settings", copy);
  ok = ok && config_write_json_file(destination, document);
  cJSON_Delete(document);
  cJSON_Delete(reply);
  if (!ok) {
    LOG_DEBUG("Config export failed for %s", destination);
    fputs("Could not export settings (output path or write error).\n", stderr);
    return 1;
  }
  printf("Exported settings to %s\n", destination);
  return 0;
}

static int config_import(IpcConnection sock, int argc, char **argv) {
  const char *source = NULL;
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "--in") == 0 && i + 1 < argc && !source)
      source = argv[++i];
    else if (argv[i][0] != '-' && !source)
      source = argv[i];
    else {
      config_usage();
      return 1;
    }
  }
  if (!source || !source[0]) {
    config_usage();
    return 1;
  }

  char error[256] = {0};
  char *text = config_read_json_file(source, error, sizeof(error));
  if (!text) {
    fprintf(stderr, "%s\n", error);
    return 1;
  }
  cJSON *document = cJSON_Parse(text);
  free(text);
  if (!document) {
    LOG_DEBUG("Config import: invalid JSON in %s", source);
    fputs("Settings file is not valid JSON.\n", stderr);
    return 1;
  }

  bool has_version = false, has_settings = false;
  for (const cJSON *item = document->child; item; item = item->next) {
    const char *name = item->string;
    if (name && strcmp(name, "version") == 0) {
      if (!cJSON_IsNumber(item) || item->valuedouble != 1) {
        fputs("Settings file has an unsupported version.\n", stderr);
        cJSON_Delete(document);
        return 1;
      }
      has_version = true;
    } else if (name && strcmp(name, "settings") == 0) {
      if (!cJSON_IsObject(item)) {
        fputs("Settings file has no settings object.\n", stderr);
        cJSON_Delete(document);
        return 1;
      }
      has_settings = true;
    } else {
      fprintf(stderr, "Unknown top-level key in settings file: %s\n",
              name ? name : "(unnamed)");
      cJSON_Delete(document);
      return 1;
    }
  }
  if (!has_version || !has_settings) {
    fputs("Settings file needs version and settings.\n", stderr);
    cJSON_Delete(document);
    return 1;
  }

  cJSON *reply = config_fetch(sock);
  cJSON *current =
      reply ? cJSON_GetObjectItemCaseSensitive(reply, "config") : NULL;
  cJSON *version = reply ? cJSON_GetObjectItemCaseSensitive(reply, "version")
                         : NULL;
  if (!cJSON_IsObject(current) || !cJSON_IsNumber(version)) {
    LOG_DEBUG("Config import: daemon reply has no config/version");
    fputs("Could not read settings from the daemon.\n", stderr);
    cJSON_Delete(document);
    cJSON_Delete(reply);
    return 1;
  }
  cJSON *settings = cJSON_GetObjectItemCaseSensitive(document, "settings");
  if (!config_keys_known(current, settings, "", error, sizeof(error))) {
    fprintf(stderr, "%s\n", error);
    cJSON_Delete(document);
    cJSON_Delete(reply);
    return 1;
  }

  cJSON *request = cJSON_CreateObject();
  bool ok = request &&
            cJSON_AddNumberToObject(request, "base_version",
                                    version->valuedouble) &&
            cJSON_AddItemToObject(request, "config",
                                  cJSON_Duplicate(settings, 1));
  char *body = ok ? cJSON_PrintUnformatted(request) : NULL;
  cJSON_Delete(request);
  cJSON_Delete(document);
  cJSON_Delete(reply);
  if (!body) {
    LOG_DEBUG("Config import: could not encode the settings update");
    fputs("Could not encode the settings update.\n", stderr);
    return 1;
  }

  char *answer = config_exchange(sock, MSG_CONFIG_SET_V1, body);
  free(body);
  if (!answer) {
    LOG_DEBUG("Config import: daemon did not answer the settings update");
    fputs("The daemon did not answer the settings update.\n", stderr);
    return 1;
  }
  cJSON *response = cJSON_Parse(answer);
  free(answer);
  if (!response) {
    LOG_DEBUG("Config import: daemon returned malformed settings JSON");
    fputs("The daemon returned malformed settings JSON.\n", stderr);
    return 1;
  }
  cJSON *accepted = cJSON_GetObjectItemCaseSensitive(response, "ok");
  cJSON *saved = cJSON_GetObjectItemCaseSensitive(response, "version");
  if (cJSON_IsTrue(accepted)) {
    printf("Imported settings (version %lld).\n",
           cJSON_IsNumber(saved) ? (long long)saved->valuedouble : 0);
    cJSON_Delete(response);
    return 0;
  }
  cJSON *message = cJSON_GetObjectItemCaseSensitive(response, "error");
  fprintf(stderr, "%s\n",
          cJSON_IsString(message) ? message->valuestring
                                  : "The daemon rejected the settings.");
  cJSON_Delete(response);
  return 1;
}

static void config_usage(void) {
  puts("Usage: cdm config <command>");
  puts("  path                           Print the active config.toml path");
  puts("  get [section.key]              Show the daemon's live configuration");
  puts("  set <section.key> <value> ...  Validate, save, and apply settings");
  puts("  check                          Verify the daemon's configuration loads");
  puts("  export FILE                    Write versioned, redacted settings JSON");
  puts("  import FILE                    Validate and apply a settings JSON file");
}

static int run_config(IpcConnection sock, int argc, char **argv) {
  const char *sub = argc >= 3 ? argv[2] : "";
  if (strcmp(sub, "path") == 0) {
    char path[1024];
    config_get_file_path(path, sizeof(path));
    puts(path);
    return 0;
  }

  if (strcmp(sub, "get") == 0) {
    cJSON *root = config_fetch(sock);
    if (!root) {
      fputs("Could not read settings from the daemon.\n", stderr);
      return 1;
    }
    if (argc >= 4) {
      cJSON *node = config_lookup(root, argv[3]);
      if (!node) {
        /* Accept both `version` (envelope) and `downloads.max_concurrent`
         * (relative to the config object). */
        node = config_lookup(
            cJSON_GetObjectItemCaseSensitive(root, "config"), argv[3]);
      }
      if (!node) {
        fprintf(stderr, "Unknown setting '%s'\n", argv[3]);
        cJSON_Delete(root);
        return 1;
      }
      config_print_value(node);
    } else {
      cJSON *config = cJSON_GetObjectItemCaseSensitive(root, "config");
      char *text = cJSON_Print(config ? config : root);
      if (text) {
        puts(text);
        free(text);
      }
    }
    cJSON_Delete(root);
    return 0;
  }

  if (strcmp(sub, "check") == 0) {
    cJSON *root = config_fetch(sock);
    if (!root) {
      fputs("Could not read settings from the daemon.\n", stderr);
      return 1;
    }
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(root, "ok");
    cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (cJSON_IsTrue(ok))
      printf("Configuration is valid (version %lld).\n",
             cJSON_IsNumber(version) ? (long long)version->valuedouble : 0);
    else {
      cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "error");
      fprintf(stderr, "Configuration is invalid: %s\n",
              cJSON_IsString(message) ? message->valuestring : "unknown error");
      cJSON_Delete(root);
      return 1;
    }
    cJSON_Delete(root);
    return 0;
  }

  if (strcmp(sub, "set") == 0) {
    if (argc < 5 || (argc - 3) % 2 != 0) {
      fputs("Usage: cdm config set <section.key> <value> "
            "[<section.key> <value> ...]\n",
            stderr);
      return 1;
    }
    cJSON *root = config_fetch(sock);
    if (!root) {
      fputs("Could not read settings from the daemon.\n", stderr);
      return 1;
    }
    cJSON *config = cJSON_GetObjectItemCaseSensitive(root, "config");
    cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (!cJSON_IsObject(config) || !cJSON_IsNumber(version)) {
      fputs("Daemon returned an unexpected settings reply.\n", stderr);
      cJSON_Delete(root);
      return 1;
    }

    char error[256] = {0};
    for (int i = 3; i + 1 < argc; i += 2) {
      if (!config_assign(config, argv[i], argv[i + 1], error,
                         sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        cJSON_Delete(root);
        return 1;
      }
    }

    cJSON *request = cJSON_CreateObject();
    cJSON_AddNumberToObject(request, "base_version", version->valuedouble);
    cJSON_AddItemToObject(request, "config", cJSON_Duplicate(config, 1));
    char *body = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    cJSON_Delete(root);
    if (!body) {
      fputs("Could not encode the settings update.\n", stderr);
      return 1;
    }

    char *reply = config_exchange(sock, MSG_CONFIG_SET_V1, body);
    free(body);
    if (!reply) {
      fputs("The daemon did not answer the settings update.\n", stderr);
      return 1;
    }
    cJSON *response = cJSON_Parse(reply);
    free(reply);
    if (!response) {
      fputs("The daemon returned malformed settings JSON.\n", stderr);
      return 1;
    }
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(response, "ok");
    cJSON *saved = cJSON_GetObjectItemCaseSensitive(response, "version");
    if (cJSON_IsTrue(ok)) {
      printf("Saved settings (version %lld).\n",
             cJSON_IsNumber(saved) ? (long long)saved->valuedouble : 0);
      cJSON_Delete(response);
      return 0;
    }
    cJSON *message = cJSON_GetObjectItemCaseSensitive(response, "error");
    fprintf(stderr, "%s\n",
            cJSON_IsString(message) ? message->valuestring
                                    : "The daemon rejected the update.");
    cJSON_Delete(response);
    return 1;
  }

  if (strcmp(sub, "export") == 0)
    return config_export(sock, argc, argv);

  if (strcmp(sub, "import") == 0)
    return config_import(sock, argc, argv);

  config_usage();
  return 1;
}

/* Log discovery and tailing ---------------------------------------------- */

static int print_log_paths(void) {
  static const char *const roles[] = {"daemon", "gui", "native-host",
                                      "browser-popup", "cli"};
  for (size_t i = 0; i < sizeof(roles) / sizeof(roles[0]); i++) {
    char path[1024];
    log_default_path(roles[i], path, sizeof(path));
    if (!path[0])
      printf("%s\t(stderr)\t-\n", roles[i]);
    else
      printf("%s\t%s\t%s\n", roles[i], path,
             file_path_exists(path) ? "present" : "missing");
  }
  const char *override = getenv("CDM_LOG_FILE");
  if (override && override[0])
    printf("override\t%s\t%s\n", override,
           file_path_exists(override) ? "present" : "missing");
  return 0;
}

static bool parse_tail_count(const char *text, int *out) {
  if (!text || text[0] == '\0' || text[0] == '-')
    return false;
  errno = 0;
  char *end = NULL;
  long value = strtol(text, &end, 10);
  if (errno == ERANGE || end == text || *end != '\0' || value <= 0 ||
      value > 100000)
    return false;
  *out = (int)value;
  return true;
}

/** Find the byte offset where the last `count` lines begin. */
static long tail_start_offset(FILE *file, long size, int count) {
  if (size <= 0)
    return 0;

  int threshold = count;
  if (fseek(file, size - 1, SEEK_SET) == 0 && fgetc(file) == '\n')
    threshold++;

  long position = size;
  int newlines = 0;
  char buffer[4096];
  while (position > 0) {
    long chunk = position < (long)sizeof(buffer) ? position
                                                 : (long)sizeof(buffer);
    position -= chunk;
    if (fseek(file, position, SEEK_SET) != 0)
      return 0;
    size_t got = fread(buffer, 1, (size_t)chunk, file);
    for (size_t i = got; i > 0; i--) {
      if (buffer[i - 1] == '\n') {
        newlines++;
        if (newlines == threshold)
          return position + (long)i;
      }
    }
  }
  return 0;
}

static bool copy_from(FILE *file, long start) {
  if (fseek(file, start, SEEK_SET) != 0)
    return false;
  char buffer[8192];
  size_t got;
  while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
    if (fwrite(buffer, 1, got, stdout) != got)
      return false;
  }
  fflush(stdout);
  return true;
}

static int tail_file(const char *path, int count, bool follow) {
  FILE *file = file_fopen(path, "rb");
  if (!file) {
    fprintf(stderr, "cdm log: no log file at %s\n", path);
    return 1;
  }

  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    fprintf(stderr, "cdm log: could not read %s\n", path);
    return 1;
  }
  long size = ftell(file);
  if (size < 0)
    size = 0;
  long start = tail_start_offset(file, size, count);
  if (!copy_from(file, start)) {
    fclose(file);
    fprintf(stderr, "cdm log: could not read %s\n", path);
    return 1;
  }
  if (!follow) {
    fclose(file);
    return 0;
  }

  struct stat info;
  if (fstat(fileno(file), &info) != 0) {
    fclose(file);
    fprintf(stderr, "cdm log: could not stat %s\n", path);
    return 1;
  }
  long position = ftell(file);
  if (position < 0)
    position = size;

  for (;;) {
    if (!file) {
      file = file_fopen(path, "rb");
      if (!file) {
        dm_thread_sleep_ms(250);
        continue;
      }
      position = 0;
      if (fstat(fileno(file), &info) != 0) {
        fclose(file);
        file = NULL;
        continue;
      }
      continue;
    }

    dm_thread_sleep_ms(250);
    struct stat current;
    if (stat(path, &current) != 0) {
      fclose(file);
      file = NULL;
      continue;
    }
    if (current.st_ino != info.st_ino || current.st_size < position) {
      fclose(file);
      file = NULL;
      continue;
    }
    if (current.st_size > position) {
      if (!copy_from(file, position))
        break;
      position = ftell(file);
      if (position < 0)
        position = current.st_size;
      info = current;
    }
  }

  if (file)
    fclose(file);
  return 0;
}

static const char *platform_name(void) {
#if defined(__linux__)
  return "linux";
#elif defined(__APPLE__)
  return "macos";
#elif defined(_WIN32)
  return "windows";
#elif defined(__FreeBSD__)
  return "freebsd";
#else
  return "unknown";
#endif
}

static const char *arch_name(void) {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#else
  return "unknown";
#endif
}

/* Update commands -------------------------------------------------------- */

#ifndef CDM_WINDOWS_LIFECYCLE
static void format_epoch(int64_t epoch, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  if (epoch <= 0) {
    snprintf(out, out_size, "never");
    return;
  }
  time_t stamp = (time_t)epoch;
  struct tm broken;
  if (dm_local_time(stamp, &broken)) {
    strftime(out, out_size, "%Y-%m-%d %H:%M:%S", &broken);
    return;
  }
  snprintf(out, out_size, "%lld", (long long)epoch);
}

static void update_state_path(char *out, size_t out_size) {
  cdm_update_state_default_path(out, out_size);
}

static const char *update_json_string(const cJSON *root, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
  return cJSON_IsString(item) ? item->valuestring : "";
}

static bool update_json_bool(const cJSON *root, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
  return cJSON_IsTrue(item);
}

static long long update_json_int(const cJSON *root, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
  return cJSON_IsNumber(item) ? (long long)item->valuedouble : 0;
}

/** Connect to a v19 daemon, or return -1 so the local path can run. */
static IpcConnection connect_update_daemon(uint16_t *version) {
  if (!version)
    return IPC_INVALID_CONNECTION;
  *version = 1;
  IpcConnection sock = ipc_client_connect_compatible(15000, version);
  if (!ipc_connection_valid(sock))
    return IPC_INVALID_CONNECTION;
  if (*version < 19) {
    ipc_client_disconnect(sock);
    return IPC_INVALID_CONNECTION;
  }
  return sock;
}

static void print_daemon_update_status(const cJSON *root) {
  const char *source = update_json_string(root, "install_source");
  bool managed = update_json_bool(root, "managed");
  const char *command = update_json_string(root, "update_command");
  char last_check[64];
  format_epoch(update_json_int(root, "last_check"), last_check,
               sizeof(last_check));
  const char *latest = update_json_string(root, "latest_version");

  printf("cdm %s\n", update_json_string(root, "current_version"));
  printf("install source: %s (%s)\n",
         source[0] ? source : "unknown",
         managed ? "package-managed" : "self-managed");
  if (command[0])
    printf("update command: %s\n", command);
  printf("channel: %s\n", update_json_string(root, "channel"));
  printf("mode: %s\n", update_json_string(root, "mode"));
  printf("last check: %s\n", last_check);
  if (latest[0])
    printf("latest known: %s\n", latest);
  else
    puts("latest known: none");
  if (update_json_bool(root, "kill_switch"))
    puts("release feed: updates for this release are paused");
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  printf("state: %s (%s)\n", state_path,
         file_path_exists(state_path) ? "present" : "missing");
  if (strcmp(update_json_string(root, "mode"), "off") == 0)
    puts("automatic checks are disabled");
}

static int print_daemon_update_check(const cJSON *root) {
  if (!update_json_bool(root, "ok")) {
    const char *error = update_json_string(root, "error");
    const char *code = update_json_string(root, "code");
    fprintf(stderr, "Update check failed: %s\n",
            error[0] ? error : (code[0] ? code : "unknown error"));
    return 1;
  }
  const char *decision = update_json_string(root, "decision");
  const char *message = update_json_string(root, "message");
  const char *current = update_json_string(root, "current_version");
  const char *latest = update_json_string(root, "latest_version");
  if (strcmp(decision, "update") == 0) {
    printf("A newer release %s is available (current %s).\n", latest, current);
    if (update_json_bool(root, "managed")) {
      printf("cdm is installed by %s; use your package manager:\n",
             update_json_string(root, "install_source"));
      printf("  %s\n", update_json_string(root, "update_command"));
    } else {
      printf("Release notes: %s\n", update_json_string(root, "notes_url"));
      printf("Download: %s\n", update_json_string(root, "asset_url"));
    }
    return 0;
  }
  if (strcmp(decision, "up_to_date") == 0) {
    printf("cdm %s is up to date.\n", current);
    return 0;
  }
  if (strcmp(decision, "disabled") == 0) {
    puts("Updates are disabled (update.mode = \"off\").");
    return 0;
  }
  if (strcmp(decision, "interval_pending") == 0) {
    printf("Update check skipped: %s.\n", message);
    return 0;
  }
  if (strcmp(decision, "killed") == 0) {
    printf("Release %s is paused by the update feed: %s.\n", latest, message);
    return 0;
  }
  if (strcmp(decision, "channel_mismatch") == 0 ||
      strcmp(decision, "invalid") == 0) {
    fprintf(stderr, "Update metadata is invalid: %s.\n", message);
    return 1;
  }
  printf("cdm %s: %s\n", current, message);
  return 0;
}

/** Run status/check through a live v19 daemon. Returns -1 to fall back. */
static int run_update_via_daemon(MsgType type, const char *payload) {
  uint16_t version = 1;
  IpcConnection sock = connect_update_daemon(&version);
  if (!ipc_connection_valid(sock))
    return -1;
  char *reply = config_exchange(sock, type, payload);
  ipc_client_disconnect(sock);
  if (!reply)
    return -1;
  cJSON *root = cJSON_Parse(reply);
  free(reply);
  if (!root)
    return -1;
  int result = type == MSG_UPDATE_STATUS_V1 ? 0 : 1;
  if (type == MSG_UPDATE_STATUS_V1)
    print_daemon_update_status(root);
  else
    result = print_daemon_update_check(root);
  cJSON_Delete(root);
  return result;
}

static int run_update_status(void) {
  int via_daemon = run_update_via_daemon(MSG_UPDATE_STATUS_V1, NULL);
  if (via_daemon >= 0)
    return via_daemon;

  DownloadManagerConfig config;
  config_get(&config);

  CdmInstallSource source = cdm_install_source_detect();
  CdmUpdateState state;
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  bool have_state = cdm_update_state_load(state_path, &state);

  char last_check[64];
  format_epoch(state.last_check, last_check, sizeof(last_check));

  printf("cdm %s\n", CDM_VERSION);
  printf("install source: %s (%s)\n", cdm_install_source_name(source),
         cdm_install_source_is_managed(source) ? "package-managed"
                                                : "self-managed");
  const char *command = cdm_install_source_update_command(source);
  if (command[0])
    printf("update command: %s\n", command);
  printf("channel: %s\n", config.update_channel);
  printf("mode: %s\n", config.update_mode);
  printf("last check: %s\n", last_check);
  if (state.latest_version[0])
    printf("latest known: %s\n", state.latest_version);
  else
    puts("latest known: none");
  if (state.latest_kill_switch)
    puts("release feed: updates for this release are paused");
  printf("state: %s (%s)\n", state_path, have_state ? "present" : "missing");
  if (config.update_mode[0] &&
      strcmp(config.update_mode, "off") == 0)
    puts("automatic checks are disabled");
  return 0;
}

static int run_update_check(int argc, char **argv) {
  bool force = false;
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "--force") == 0)
      force = true;
    else {
      fprintf(stderr, "Usage: cdm update check [--force]\n");
      return 1;
    }
  }

  DownloadManagerConfig config;
  config_get(&config);
  if (strcmp(config.update_mode, "off") == 0) {
    puts("Updates are disabled (update.mode = \"off\").");
    return 0;
  }

  int via_daemon = run_update_via_daemon(
      MSG_UPDATE_CHECK_V1, force ? "{\"force\":true}" : NULL);
  if (via_daemon >= 0)
    return via_daemon;

  CdmUpdateState state;
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  (void)cdm_update_state_load(state_path, &state);
  cdm_update_state_ensure_salt(&state);

  time_t now = time(NULL);
  if (!force &&
      !cdm_update_should_check(config.update_mode,
                               config.update_check_interval_hours,
                               state.install_salt, (int64_t)now,
                               state.last_check)) {
    int64_t next = cdm_update_next_check_time(
        config.update_mode, config.update_check_interval_hours,
        state.install_salt, state.last_check);
    char when[64];
    format_epoch(next, when, sizeof(when));
    printf("Update check skipped; next check at %s.\n", when);
    return 0;
  }

  char url[CDM_UPDATE_URL_MAX];
  if (config.update_base_url[0])
    snprintf(url, sizeof(url), "%s", config.update_base_url);
  else
    cdm_update_default_url(config.update_channel, url, sizeof(url));

  char user_agent[256];
  snprintf(user_agent, sizeof(user_agent), "cdm/%s (%s; %s; %s)", CDM_VERSION,
           platform_name(), arch_name(), config.update_channel);

  char *body = malloc(CDM_UPDATE_MANIFEST_MAX_BYTES + 1);
  if (!body) {
    puts("Update check failed: out of memory.");
    return 1;
  }
  size_t body_size = 0;
  char etag[CDM_UPDATE_ETAG_MAX] = {0};
  char error[256] = {0};
  CdmUpdateFetchResult fetched =
      cdm_update_fetch(url, state.etag, user_agent, &config, body,
                       CDM_UPDATE_MANIFEST_MAX_BYTES + 1, &body_size, etag,
                       sizeof(etag), error, sizeof(error));

  state.last_check = (int64_t)now;
  (void)cdm_update_state_ensure_salt(&state);
  if (fetched == CDM_UPDATE_FETCH_OK || fetched == CDM_UPDATE_FETCH_NOT_MODIFIED) {
    snprintf(state.etag, sizeof(state.etag), "%s", etag);
    snprintf(state.channel, sizeof(state.channel), "%.7s",
             config.update_channel);
  }
  bool saved = cdm_update_state_save(state_path, &state);
  if (!saved)
    fprintf(stderr, "cdm: could not save update state to %s\n", state_path);

  if (fetched == CDM_UPDATE_FETCH_ERROR ||
      fetched == CDM_UPDATE_FETCH_TOO_LARGE ||
      fetched == CDM_UPDATE_FETCH_INSECURE) {
    fprintf(stderr, "Update check failed: %s\n", error[0] ? error : "unknown error");
    free(body);
    return 1;
  }

  if (fetched == CDM_UPDATE_FETCH_NOT_MODIFIED) {
    if (state.latest_kill_switch)
      printf("Release %s is paused by the update feed.\n",
             state.latest_version);
    else if (state.latest_version[0] &&
        cdm_semver_compare_strings(CDM_VERSION, state.latest_version) >= 0)
      printf("cdm %s is up to date.\n", CDM_VERSION);
    else if (state.latest_version[0])
      printf("A newer release %s is still available.\n", state.latest_version);
    else
      printf("cdm %s is up to date (manifest not modified).\n", CDM_VERSION);
    free(body);
    return 0;
  }

  CdmUpdateManifest manifest;
  if (!cdm_update_manifest_parse(body, body_size, &manifest, error,
                                 sizeof(error))) {
    fprintf(stderr, "Update check failed: %s\n", error);
    free(body);
    return 1;
  }
  free(body);

  snprintf(state.latest_version, sizeof(state.latest_version), "%s",
           manifest.version);
  snprintf(state.channel, sizeof(state.channel), "%.7s", manifest.channel);
  snprintf(state.latest_notes_url, sizeof(state.latest_notes_url), "%s",
           manifest.notes_url);
  snprintf(state.latest_min_supported, sizeof(state.latest_min_supported), "%s",
           manifest.min_supported);
  state.latest_rollout = manifest.rollout;
  state.latest_kill_switch = manifest.kill_switch;
  state.latest_asset_url[0] = '\0';
  state.latest_asset_format[0] = '\0';
  state.latest_asset_sha256[0] = '\0';
  state.latest_asset_signature[0] = '\0';
  state.latest_asset_size = 0;
  const CdmUpdateAsset *asset = cdm_update_manifest_select_asset(
      &manifest, platform_name(), arch_name(),
      cdm_update_platform_formats(platform_name()));
  if (asset) {
    snprintf(state.latest_asset_url, sizeof(state.latest_asset_url), "%s",
             asset->url);
    snprintf(state.latest_asset_format, sizeof(state.latest_asset_format), "%s",
             asset->format);
    snprintf(state.latest_asset_sha256, sizeof(state.latest_asset_sha256), "%s",
             asset->sha256);
    snprintf(state.latest_asset_signature,
             sizeof(state.latest_asset_signature), "%s", asset->signature);
    state.latest_asset_size = asset->size;
  }
  if (strcmp(state.downloaded_version, manifest.version) != 0) {
    state.downloaded_version[0] = '\0';
    state.downloaded_path[0] = '\0';
  }
  (void)cdm_update_state_save(state_path, &state);

  CdmUpdatePolicy policy = {
      .mode = config.update_mode,
      .channel = config.update_channel,
      .manifest_channel = manifest.channel,
      .check_interval_hours = config.update_check_interval_hours,
      .pinned_version = config.update_pinned_version,
      .current_version = CDM_VERSION,
      .latest_version = manifest.version,
      .min_supported = manifest.min_supported,
      .skipped_version = state.skipped_version,
      .rollout = manifest.rollout,
      .kill_switch = manifest.kill_switch,
      .install_salt = state.install_salt,
  };
  CdmUpdateDecision decision = cdm_update_decide(&policy);

  CdmInstallSource source = cdm_install_source_detect();
  switch (decision) {
  case CDM_UPDATE_UPDATE: {
    printf("A newer release %s is available (current %s).\n", manifest.version,
           CDM_VERSION);
    if (cdm_install_source_is_managed(source)) {
      printf("cdm is installed by %s; use your package manager:\n",
             cdm_install_source_name(source));
      printf("  %s\n", cdm_install_source_update_command(source));
    } else {
      const char *asset_url = asset ? asset->url : manifest.notes_url;
      printf("Release notes: %s\n", manifest.notes_url);
      printf("Download: %s\n", asset_url);
    }
    break;
  }
  case CDM_UPDATE_UP_TO_DATE:
    printf("cdm %s is up to date.\n", CDM_VERSION);
    break;
  case CDM_UPDATE_DISABLED:
    puts("Updates are disabled (update.mode = \"off\").");
    break;
  case CDM_UPDATE_ROLLOUT_PENDING:
    printf("Release %s is available but not yet offered to this installation.\n",
           manifest.version);
    break;
  case CDM_UPDATE_PINNED:
    printf("Release %s is available; update.pinned_version is set to %s.\n",
           manifest.version, config.update_pinned_version);
    break;
  case CDM_UPDATE_SKIPPED:
    printf("Release %s is skipped for this installation.\n", manifest.version);
    break;
  case CDM_UPDATE_UNSUPPORTED:
    printf("This cdm is older than %s's minimum supported version (%s);"
           " install the release manually.\n",
           manifest.version, manifest.min_supported);
    break;
  case CDM_UPDATE_KILLED:
    printf("Release %s is paused by the update feed.\n", manifest.version);
    break;
  case CDM_UPDATE_CHANNEL_MISMATCH:
    fprintf(stderr, "Update metadata is for the %s channel, not %s.\n",
            manifest.channel, config.update_channel);
    return 1;
  case CDM_UPDATE_INVALID:
  default:
    fprintf(stderr, "Update metadata is invalid.\n");
    return 1;
  }
  return 0;
}

/* Verified download and apply ------------------------------------------- */

static bool update_asset_name(const char *url, char *out, size_t out_size) {
  const char *base = strrchr(url, '/');
  base = base ? base + 1 : url;
  size_t used = 0;
  for (const char *p = base; *p && *p != '?' && *p != '#'; p++) {
    unsigned char c = (unsigned char)*p;
    if (isalnum(c) || c == '.' || c == '-' || c == '_') {
      if (used + 1 < out_size)
        out[used++] = (char)c;
    } else if (used + 1 < out_size) {
      out[used++] = '_';
    }
  }
  out[used] = '\0';
  if (used == 0)
    snprintf(out, out_size, "asset");
  return true;
}

static bool update_download_path(const CdmUpdateState *state, char *out,
                                 size_t out_size) {
  char state_dir[1024];
  cdm_path_dir(CDM_PATH_STATE, state_dir, sizeof(state_dir));
  char directory[1400];
  if (snprintf(directory, sizeof(directory), "%s/updates/%s", state_dir,
               state->latest_version) >= (int)sizeof(directory))
    return false;
  if (cdm_path_create(directory) != 0)
    return false;
  char name[160];
  update_asset_name(state->latest_asset_url, name, sizeof(name));
  if (snprintf(out, out_size, "%s/%s", directory, name) >= (int)out_size)
    return false;
  return true;
}

static int update_fetch_asset(const DownloadManagerConfig *config,
                              CdmUpdateState *state, const char *state_path) {
  if (!state->latest_version[0]) {
    fputs("No release information yet; run `cdm update check` first.\n",
          stderr);
    return 1;
  }
  if (strcmp(state->latest_asset_format, "tarball") != 0 &&
      strcmp(state->latest_asset_format, "appimage") != 0) {
    fprintf(stderr, "The %s asset format is not supported for self-update.\n",
            state->latest_asset_format[0] ? state->latest_asset_format
                                          : "unknown");
    return 1;
  }
  if (state->latest_asset_size == 0 || !state->latest_asset_sha256[0]) {
    fputs("The manifest has no size or checksum for this asset.\n", stderr);
    return 1;
  }

  char destination[1800];
  if (!update_download_path(state, destination, sizeof(destination))) {
    fputs("Could not prepare the update download directory.\n", stderr);
    return 1;
  }

  char error[256] = {0};
  if (file_path_exists(destination) &&
      cdm_update_verify_file(destination, state->latest_asset_size,
                             state->latest_asset_sha256,
                             state->latest_asset_signature, error,
                             sizeof(error))) {
    snprintf(state->downloaded_version, sizeof(state->downloaded_version),
             "%s", state->latest_version);
    snprintf(state->downloaded_path, sizeof(state->downloaded_path), "%s",
             destination);
    if (!cdm_update_state_save(state_path, state))
      fprintf(stderr, "cdm: could not save update state to %s\n", state_path);
    printf("Using the existing verified download: %s\n", destination);
    return 0;
  }

  if (!cdm_update_mode_online(config->update_mode)) {
    fputs("Updates are disabled (update.mode = \"off\").\n", stderr);
    return 1;
  }

  CdmUpdateFetchResult fetched =
      cdm_update_download(state->latest_asset_url, destination,
                          state->latest_asset_size, config, error,
                          sizeof(error));
  if (fetched != CDM_UPDATE_FETCH_OK) {
    fprintf(stderr, "Update download failed: %s\n",
            error[0] ? error : "unknown error");
    return 1;
  }
  if (!cdm_update_verify_file(destination, state->latest_asset_size,
                              state->latest_asset_sha256,
                              state->latest_asset_signature, error,
                              sizeof(error))) {
    fprintf(stderr, "Update verification failed: %s\n",
            error[0] ? error : "unknown error");
    (void)file_remove(destination);
    return 1;
  }

  snprintf(state->downloaded_version, sizeof(state->downloaded_version), "%s",
           state->latest_version);
  snprintf(state->downloaded_path, sizeof(state->downloaded_path), "%s",
           destination);
  if (!cdm_update_state_save(state_path, state))
    fprintf(stderr, "cdm: could not save update state to %s\n", state_path);
  printf("Downloaded cdm %s (size and SHA-256 verified): %s\n",
         state->latest_version, destination);
  return 0;
}

static const char *update_root_option(int argc, char **argv, const char *sub,
                                      bool *valid) {
  const char *root = NULL;
  *valid = true;
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "--root") == 0 && i + 1 < argc && !root) {
      root = argv[++i];
    } else {
      fprintf(stderr, "Usage: cdm update %s [--root PATH]\n", sub);
      *valid = false;
      return NULL;
    }
  }
  return root;
}

static const char *update_apply_option(int argc, char **argv, bool *restart,
                                       bool *valid) {
  const char *root = NULL;
  *restart = false;
  *valid = true;
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "--root") == 0 && i + 1 < argc && !root) {
      root = argv[++i];
    } else if (strcmp(argv[i], "--restart") == 0) {
      *restart = true;
    } else {
      fputs("Usage: cdm update apply [--root PATH] [--restart]\n", stderr);
      *valid = false;
      return NULL;
    }
  }
  return root;
}

static bool resolve_update_root(const char *argument, char *out,
                                size_t out_size) {
  if (argument && argument[0]) {
    snprintf(out, out_size, "%s", argument);
  } else if (!cdm_update_install_root(out, out_size)) {
    return false;
  }
  if (!cdm_update_install_root_valid(out))
    return false;
  return true;
}

static int run_update_download(int argc, char **argv) {
  bool valid = true;
  const char *root = update_root_option(argc, argv, "download", &valid);
  (void)root; /* download does not need an install root */
  if (!valid)
    return 1;

  DownloadManagerConfig config;
  config_get(&config);
  CdmInstallSource source = cdm_install_source_detect();
  if (cdm_install_source_is_managed(source)) {
    printf("cdm is installed by %s; use your package manager:\n  %s\n",
           cdm_install_source_name(source),
           cdm_install_source_update_command(source));
    return 1;
  }

  CdmUpdateState state;
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  (void)cdm_update_state_load(state_path, &state);
  if (state.latest_kill_switch) {
    fprintf(stderr, "Release %s is paused by the update feed; not downloading.\n",
            state.latest_version);
    return 1;
  }
  return update_fetch_asset(&config, &state, state_path);
}

static int run_update_apply(int argc, char **argv) {
  bool valid = true;
  bool restart = false;
  const char *root_option =
      update_apply_option(argc, argv, &restart, &valid);
  if (!valid)
    return 1;

  DownloadManagerConfig config;
  config_get(&config);
  CdmInstallSource source = cdm_install_source_detect();
  char refusal[256] = {0};
  if (!cdm_update_apply_allowed(source, refusal, sizeof(refusal))) {
    fprintf(stderr, "%s\n", refusal[0] ? refusal : "self-update is refused");
    return 1;
  }

  CdmUpdateState state;
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  (void)cdm_update_state_load(state_path, &state);
  if (!state.latest_version[0]) {
    fputs("No release information yet; run `cdm update check` first.\n",
          stderr);
    return 1;
  }
  if (state.latest_kill_switch) {
    fprintf(stderr, "Release %s is paused by the update feed; not applying.\n",
            state.latest_version);
    return 1;
  }

  if (strcmp(state.downloaded_version, state.latest_version) != 0 ||
      !state.downloaded_path[0]) {
    int downloaded = update_fetch_asset(&config, &state, state_path);
    if (downloaded != 0)
      return downloaded;
  }

  char error[256] = {0};
  char restart_exe[1600] = {0};
  if (strcmp(state.latest_asset_format, "appimage") == 0) {
    const char *target = getenv("APPIMAGE");
    if (!target || !target[0]) {
      fputs("This looks like an AppImage install, but $APPIMAGE is not set.\n",
            stderr);
      return 1;
    }
    char backup[1400];
    if (snprintf(backup, sizeof(backup), "%s.previous", target) >=
        (int)sizeof(backup)) {
      fputs("The AppImage path is too long.\n", stderr);
      return 1;
    }
    if (!cdm_platform_update_replace_file(target, state.downloaded_path, backup,
                                          error, sizeof(error))) {
      fprintf(stderr, "Could not install the update: %s\n", error);
      return 1;
    }
    snprintf(state.previous_path, sizeof(state.previous_path), "%s", backup);
    snprintf(state.previous_version, sizeof(state.previous_version), "%s",
             state.installed_version[0] ? state.installed_version : CDM_VERSION);
    snprintf(restart_exe, sizeof(restart_exe), "%s", target);
  } else {
    char root[1024];
    if (!resolve_update_root(root_option, root, sizeof(root))) {
      fputs("No versioned self-managed install was found; pass --root or set\n"
            "CDM_UPDATE_INSTALL_ROOT to the directory containing "
            "`current` and `versions`.\n",
            stderr);
      return 1;
    }
    CdmUpdateApplyStatus status = cdm_update_apply_archive(
        state.downloaded_path, root, state.latest_version,
        state.latest_asset_size, state.latest_asset_sha256,
        state.latest_asset_signature, error, sizeof(error));
    if (status == CDM_UPDATE_APPLY_VERIFY_FAILED) {
      fprintf(stderr, "Update verification failed: %s\n", error);
      return 1;
    }
    if (status != CDM_UPDATE_APPLY_OK) {
      fprintf(stderr, "Could not install the update: %s\n",
              error[0] ? error : "unknown error");
      return 1;
    }
    snprintf(state.previous_version, sizeof(state.previous_version), "%s",
             CDM_VERSION);
    state.previous_path[0] = '\0';
    snprintf(restart_exe, sizeof(restart_exe), "%s/current/bin/cdm", root);
    char recorded[CDM_UPDATE_APPLY_VERSION_MAX];
    char marker[1200];
    if (snprintf(marker, sizeof(marker), "%s/.previous", root) <
            (int)sizeof(marker) &&
        file_path_exists(marker)) {
      FILE *file = fopen(marker, "rb");
      if (file) {
        size_t got = fread(recorded, 1, sizeof(recorded) - 1, file);
        fclose(file);
        recorded[got] = '\0';
        recorded[strcspn(recorded, "\r\n")] = '\0';
        if (recorded[0])
          snprintf(state.previous_version, sizeof(state.previous_version),
                   "%s", recorded);
      }
    }
  }

  snprintf(state.installed_version, sizeof(state.installed_version), "%s",
           state.latest_version);
  if (!cdm_update_state_save(state_path, &state))
    fprintf(stderr, "cdm: could not save update state to %s\n", state_path);

  printf("Installed cdm %s.\n", state.latest_version);
  if (state.previous_version[0])
    printf("The previous version (%s) is retained for rollback.\n",
           state.previous_version);
  if (restart && restart_exe[0]) {
    IpcProcessId daemon_pid = 0;
    bool have_daemon = ipc_server_get_pid(&daemon_pid) > 0 && daemon_pid > 0;
    if (cdm_update_spawn_restart(restart_exe,
                                 have_daemon ? daemon_pid : 0) == 0) {
      if (have_daemon) {
#ifdef _WIN32
        (void)ipc_server_request_shutdown();
#else
        (void)kill(daemon_pid, SIGTERM);
#endif
      }
      puts("Restarting the daemon...");
    } else {
      fputs("Could not start the restart helper; restart cdm manually.\n",
            stderr);
    }
  } else {
    puts("Restart cdm (and the daemon) to run the new version.");
  }
  return 0;
}

static int run_update_rollback(int argc, char **argv) {
  bool valid = true;
  const char *root_option = update_root_option(argc, argv, "rollback", &valid);
  if (!valid)
    return 1;

  CdmUpdateState state;
  char state_path[1024];
  update_state_path(state_path, sizeof(state_path));
  (void)cdm_update_state_load(state_path, &state);

  char error[256] = {0};
  char restored[CDM_UPDATE_APPLY_VERSION_MAX] = {0};

  if (state.previous_path[0]) {
    const char *target = getenv("APPIMAGE");
    char derived[1400];
    if (!target || !target[0]) {
      static const char suffix[] = ".previous";
      size_t length = strlen(state.previous_path);
      if (length <= sizeof(suffix) - 1 ||
          strcmp(state.previous_path + length - (sizeof(suffix) - 1),
                 suffix) != 0) {
        fputs("The recorded rollback target is invalid.\n", stderr);
        return 1;
      }
      snprintf(derived, sizeof(derived), "%.*s",
               (int)(length - (sizeof(suffix) - 1)), state.previous_path);
      target = derived;
    }
    if (!cdm_platform_update_restore_file(target, state.previous_path, error,
                                          sizeof(error))) {
      fprintf(stderr, "Could not roll back: %s\n",
              error[0] ? error : "unknown error");
      return 1;
    }
    snprintf(restored, sizeof(restored), "%s", state.previous_version);
  } else {
    char root[1024];
    if (!resolve_update_root(root_option, root, sizeof(root))) {
      fputs("No versioned self-managed install was found; pass --root or set\n"
            "CDM_UPDATE_INSTALL_ROOT.\n",
            stderr);
      return 1;
    }
    if (!cdm_update_rollback_archive(root, restored, sizeof(restored), error,
                                     sizeof(error))) {
      fprintf(stderr, "Could not roll back: %s\n",
              error[0] ? error : "unknown error");
      return 1;
    }
  }

  snprintf(state.previous_version, sizeof(state.previous_version), "%s",
           state.installed_version);
  snprintf(state.installed_version, sizeof(state.installed_version), "%s",
           restored);
  state.previous_path[0] = '\0';
  if (!cdm_update_state_save(state_path, &state))
    fprintf(stderr, "cdm: could not save update state to %s\n", state_path);

  if (restored[0])
    printf("Rolled back to cdm %s.\n", restored);
  else
    puts("Rolled back to the previous version.");
  puts("Restart cdm (and the daemon) to run it.");
  return 0;
}

static int run_update(int argc, char **argv) {
  const char *sub = argc >= 3 ? argv[2] : "";
  if (strcmp(sub, "status") == 0 && argc == 3)
    return run_update_status();
  if (strcmp(sub, "check") == 0)
    return run_update_check(argc, argv);
  if (strcmp(sub, "download") == 0)
    return run_update_download(argc, argv);
  if (strcmp(sub, "apply") == 0)
    return run_update_apply(argc, argv);
  if (strcmp(sub, "rollback") == 0)
    return run_update_rollback(argc, argv);
  fprintf(stderr,
          "Usage: cdm update <status|check|download|apply|rollback> [options]\n"
          "  status           Show the install source, channel, and last check\n"
          "  check [--force]  Fetch the update manifest for the channel\n"
          "  download         Download and verify the release asset\n"
          "  apply            Stage and activate a verified update\n"
          "                   (--root PATH for a bundle, --restart for the daemon)\n"
          "  rollback         Return to the previous version\n"
          "apply and rollback accept --root PATH for a versioned bundle\n");
  return 1;
}

#endif
static void doctor_path(const char *label, const char *path) {
  printf("  %-12s %s (%s)\n", label, path,
         file_path_exists(path) ? "present" : "missing");
}

static int run_doctor(void) {
  /* Doctor runs before the generic config init in main; load settings here so
   * the update line can report the active channel and last check. */
  config_init(NULL);

  printf("version: %s\n", CDM_VERSION);
  printf("channel: %s\n", CDM_CHANNEL);
  printf("package: %s\n", CDM_PACKAGE_VERSION);
  printf("platform: %s %s\n", platform_name(), arch_name());
  printf("protocol: %d\n", IPC_PROTOCOL_VERSION);
  CdmInstallSource install_source = cdm_install_source_detect();
  printf("install source: %s%s\n", cdm_install_source_name(install_source),
         cdm_install_source_is_managed(install_source) ? " (package-managed)"
                                                       : "");
#ifdef CDM_WINDOWS_LIFECYCLE
  puts("update: unsupported in this build");
#else
  DownloadManagerConfig update_config;
  config_get(&update_config);
  CdmUpdateState update_state;
  char update_state_file[1024];
  update_state_path(update_state_file, sizeof(update_state_file));
  (void)cdm_update_state_load(update_state_file, &update_state);
  char last_check[64];
  format_epoch(update_state.last_check, last_check, sizeof(last_check));
  printf("update: channel=%s mode=%s last_check=%s\n",
         update_config.update_channel, update_config.update_mode, last_check);

#endif
  char config_path[1024];
  char data_dir[1024];
  char state_dir[1024];
  char socket_path[1024];
  config_get_file_path(config_path, sizeof(config_path));
  cdm_path_dir(CDM_PATH_DATA, data_dir, sizeof(data_dir));
  cdm_path_dir(CDM_PATH_STATE, state_dir, sizeof(state_dir));
  ipc_socket_path(socket_path, sizeof(socket_path));
  IpcProcessId pid = 0;
  int daemon = ipc_server_get_pid(&pid);

  puts("paths:");
  doctor_path("config", config_path);
  doctor_path("data", data_dir);
  doctor_path("state", state_dir);
#ifdef _WIN32
  char cache_dir[1024];
  cdm_path_dir(CDM_PATH_CACHE, cache_dir, sizeof(cache_dir));
  doctor_path("cache", cache_dir);
  printf("  %-12s %s (%s)\n", "socket", socket_path,
         daemon > 0 ? "listening" : daemon == 0 ? "missing" : "probe failed");
#else
  doctor_path("socket", socket_path);
#endif

  if (daemon == 1)
    printf("daemon: running (pid %lu)\n", (unsigned long)pid);
  else if (daemon == 0)
    puts("daemon: not running");
  else
    printf("daemon: probe failed (%s)\n", strerror(errno));

  if (!file_path_exists(config_path)) {
    puts("config: missing (defaults apply)");
  } else {
    char error[256] = {0};
    if (config_check_file(config_path, error, sizeof(error)))
      printf("config: ok (schema version %d)\n", config_schema_version());
    else
      printf("config: invalid: %s\n", error);
  }

  bool sink_available = cdm_log_sink_available();
  const char *native = getenv("CDM_LOG_NATIVE");
  bool sink_enabled = native && strcmp(native, "1") == 0;
  printf("native log sink: %s, %s\n",
         sink_available ? "available" : "unavailable",
         sink_enabled ? "enabled" : "disabled (CDM_LOG_NATIVE=1)");

  puts("logs:");
  print_log_paths();

  char daemon_log[1024];
  log_default_path("daemon", daemon_log, sizeof(daemon_log));
  puts("recent daemon log (last 100 lines):");
  if (daemon_log[0] && file_path_exists(daemon_log))
    (void)tail_file(daemon_log, 100, false);
  else
    puts("(missing)");
  return 0;
}

static int run_log(int argc, char **argv) {
  const char *sub = argc >= 3 ? argv[2] : "";
  if (strcmp(sub, "path") == 0 && argc == 3)
    return print_log_paths();

  if (strcmp(sub, "tail") == 0) {
    int count = 50;
    bool follow = false;
    for (int i = 3; i < argc; i++) {
      if (strcmp(argv[i], "-f") == 0) {
        follow = true;
      } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
        if (!parse_tail_count(argv[++i], &count)) {
          fprintf(stderr, "cdm log: -n needs a positive line count\n");
          return 1;
        }
      } else {
        fprintf(stderr, "Usage: cdm log <path|tail> [-n N] [-f]\n");
        return 1;
      }
    }
    const char *path = getenv("CDM_LOG_FILE");
    char default_path[1024];
    if (!path || !path[0]) {
      log_default_path("daemon", default_path, sizeof(default_path));
      path = default_path;
    }
    if (!path[0]) {
      fprintf(stderr, "cdm log: no daemon log path\n");
      return 1;
    }
    return tail_file(path, count, follow);
  }

  fprintf(stderr, "Usage: cdm log <path|tail> [-n N] [-f]\n");
  return 1;
}

/* Public API */

int run_cli(int argc, char **argv) {
  if (argc >= 2)
    log_context_set("cmd", argv[1]);

  /* `config path` is local state and works without a running daemon. */
  if (argc >= 3 && strcmp(argv[1], "config") == 0 &&
      strcmp(argv[2], "path") == 0) {
    char path[1024];
    config_get_file_path(path, sizeof(path));
    puts(path);
    return 0;
  }

  /* Log discovery and tailing are local; no daemon is required. */
  if (argc >= 2 && strcmp(argv[1], "log") == 0)
    return run_log(argc, argv);

  /* Doctor gathers local state and a daemon probe; it works while offline. */
  if (argc >= 2 && strcmp(argv[1], "doctor") == 0) {
    if (argc != 2) {
      fprintf(stderr, "Usage: cdm doctor\n");
      return 1;
    }
    return run_doctor();
  }

  /* ---------- usage ---------- */
  if (argc < 2) {
    puts(tr("cli.usage.main"));
    puts(tr("cli.commands"));
    puts(tr("cli.help.add"));
    puts(tr("cli.help.header"));
    puts(tr("cli.help.batch"));
    puts(tr("cli.help.pause"));
    puts(tr("cli.help.resume"));
    puts(tr("cli.help.cancel"));
    puts(tr("cli.help.list"));
    puts(tr("cli.help.export"));
    puts(tr("cli.help.import"));
    puts(tr("cli.help.log"));
    puts("  config <get|set|check|path|export|import>  View or change daemon settings");
    puts("  doctor                              Print paths, daemon status, and recent logs");
    puts("  update <status|check|download|apply|rollback>  Check and install updates");
    return 1;
  }

  if (argc >= 4 && strcmp(argv[1], "add") == 0 &&
      strcmp(argv[2], "--file") == 0) {
    FILE *probe = fopen(argv[3], "r");
    if (!probe) {
      fprintf(stderr, "%s %s\n", tr("cli.error.url_file"), strerror(errno));
      return 2;
    }
    fclose(probe);
  }

#ifndef CDM_WINDOWS_LIFECYCLE
  /* Update checks are local: they read config and state, not the daemon. */
  if (argc >= 2 && strcmp(argv[1], "update") == 0)
    return run_update(argc, argv);
#endif

  /* ---------- connect to daemon ---------- */
  uint16_t daemon_version = 1;
  IpcConnection sock = ipc_client_connect_compatible(-1, &daemon_version);
  if (!ipc_connection_valid(sock)) {
    LOG_ERROR("Cannot connect to daemon");
    fprintf(stderr, "%s\n", tr("cli.error.daemon"));
    return 1;
  }

  const char *cmd = argv[1];
  int ret = 0;

  /* ---------- dispatch ---------- */
  if (strcmp(cmd, "list") == 0) {
    ret = run_list(sock, daemon_version, argc, argv);

  } else if (strcmp(cmd, "config") == 0) {
    ret = run_config(sock, argc, argv);

#ifndef CDM_WINDOWS_LIFECYCLE
  } else if (strcmp(cmd, "export") == 0) {
    ret = run_export(sock, daemon_version, argc, argv);

  } else if (strcmp(cmd, "import") == 0) {
    ret = run_import(sock, daemon_version, argc, argv);
#endif

  } else if (strcmp(cmd, "add") == 0 && argc >= 3 &&
             strcmp(argv[2], "--file") == 0) {
    if (argc < 4 || argc > 5) {
      fprintf(stderr, "%s\n", tr("cli.usage.batch"));
      ret = 1;
    } else
      ret = run_batch_add(sock, daemon_version, argv[3],
                          argc == 5 ? argv[4] : NULL);

  } else if (strcmp(cmd, "add") == 0 && argc >= 3) {
    const char *url = argv[2];
    int first_opt_index = 3;
    const char *dest_dir = NULL;

    if (argc >= 4 && strncmp(argv[3], "--", 2) != 0) {
      dest_dir = argv[3];
      first_opt_index = 4;
    }
    IpcDownloadOptions opts;
    char headers_buf[4096] = {0};
    bool valid_opts = false;
    bool has_opts =
        parse_add_options(argc, argv, first_opt_index, headers_buf,
                          sizeof(headers_buf), &opts, &valid_opts);
    if (!valid_opts) {
      fprintf(stderr, "%s\n", tr("cli.error.add_options"));
      ipc_client_disconnect(sock);
      return 1;
    }

    ret = submit_add(sock, daemon_version, url, dest_dir,
                     has_opts ? &opts : NULL);

  } else if (strcmp(cmd, "pause") == 0 && argc >= 3) {
    uint32_t id = 0;
    if (!parse_id(argv[2], &id)) {
      fprintf(stderr, "%s %s\n", tr("cli.error.download_id"), argv[2]);
      ipc_client_disconnect(sock);
      return 1;
    }
    if (ipc_send_pause(sock, id) == 0)
      printf("%s %u\n", tr("cli.pause.done"), id);
    else {
      fprintf(stderr, "%s %u\n", tr("cli.pause.failed"), id);
      ret = 1;
    }

  } else if (strcmp(cmd, "resume") == 0 && argc >= 3) {
    uint32_t id = 0;
    if (!parse_id(argv[2], &id)) {
      fprintf(stderr, "%s %s\n", tr("cli.error.download_id"), argv[2]);
      ipc_client_disconnect(sock);
      return 1;
    }
    if (ipc_send_resume(sock, id) == 0)
      printf("%s %u\n", tr("cli.resume.done"), id);
    else {
      fprintf(stderr, "%s %u\n", tr("cli.resume.failed"), id);
      ret = 1;
    }

  } else if (strcmp(cmd, "cancel") == 0 && argc >= 3) {
    uint32_t id = 0;
    if (!parse_id(argv[2], &id)) {
      fprintf(stderr, "%s %s\n", tr("cli.error.download_id"), argv[2]);
      ipc_client_disconnect(sock);
      return 1;
    }
    if (ipc_send_cancel(sock, id) == 0)
      printf("%s %u\n", tr("cli.cancel.done"), id);
    else {
      fprintf(stderr, "%s %u\n", tr("cli.cancel.failed"), id);
      ret = 1;
    }

  } else {
    LOG_WARN("Unknown command: %s", cmd);
    ret = 1;
  }

  ipc_client_disconnect(sock);
  log_context_clear();
  return ret;
}
