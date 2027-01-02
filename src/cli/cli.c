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
#include "../update/service.h"
#include "../update/state.h"
#include <curl/curl.h>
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

static int run_mirror(IpcConnection sock, int argc, char **argv) {
  uint32_t id;
  if (argc < 4 || !parse_id(argv[3], &id))
    return 1;
  MsgType type;
  size_t len = 0;
  if (argc == 4 && strcmp(argv[2], "list") == 0)
    type = MSG_MIRROR_LIST_V1;
  else if (argc == 5 && (!strcmp(argv[2], "add") || !strcmp(argv[2], "remove"))) {
    type = !strcmp(argv[2], "add") ? MSG_MIRROR_ADD_V1 : MSG_MIRROR_REMOVE_V1;
    len = strlen(argv[4]);
    if (!len || len >= IPC_MAX_URL_LEN)
      return 1;
  } else
    return 1;
  MsgHeader hdr = {.type = type, .length = (uint32_t)(sizeof(id) + len)};
  if (ipc_write_exact(sock, &hdr, sizeof(hdr)) || ipc_write_exact(sock, &id, sizeof(id)))
    return 1;
  if (len) {
    uint8_t result;
    return ipc_write_exact(sock, argv[4], len) || ipc_read_exact(sock, &result, 1) ||
           result != IPC_RESULT_OK;
  }
  uint32_t count;
  if (ipc_read_exact(sock, &count, sizeof(count)) || count == UINT32_MAX)
    return 1;
  for (uint32_t i = 0; i < count; ++i) {
    char values[3][IPC_MAX_URL_LEN];
    for (size_t field = 0; field < sizeof(values) / sizeof(values[0]); ++field) {
      uint32_t n;
      if (ipc_read_exact(sock, &n, sizeof(n)) || n >= sizeof(values[field]) ||
          (n && ipc_read_exact(sock, values[field], n)))
        return 1;
      values[field][n] = 0;
    }
    if (printf("%s\t%s\t%s\n", values[0], values[1], values[2]) < 0)
      return 1;
  }
  return 0;
}

static bool parse_add_options(int argc, char **argv, int first_opt_index,
                              char *headers_buf, size_t headers_capacity,
                              IpcDownloadOptions *opts_out, IpcManifestSelection *selection,
                              bool *valid_out) {
  const char *user = NULL, *password = NULL;
  const char *mirrors[IPC_MAX_MIRRORS];
  unsigned mirror_count = 0;
  bool negotiated_auth = false;
  const char *cookie = NULL;
  const char *referrer = NULL;
  const char *sha256 = NULL;
  uint64_t speed_limit = 0;
  uint32_t queue_id = 0;
  bool has_options = false;
  bool valid = (argc - first_opt_index) % 2 == 0;

  for (int i = first_opt_index; i + 1 < argc; i += 2) {
    if (strcmp(argv[i], "--user") == 0) {
      user = argv[i + 1];
      valid &= strlen(user) < 128;
      has_options = true;
    } else if (strcmp(argv[i], "--mirror") == 0) {
      if (mirror_count < IPC_MAX_MIRRORS)
        mirrors[mirror_count++] = argv[i + 1];
      else
        valid = false;
      has_options = true;
    } else if (strcmp(argv[i], "--password") == 0) {
      password = argv[i + 1];
      valid &= strlen(password) < 256;
      has_options = true;
    } else if (strcmp(argv[i], "--auth") == 0) {
      negotiated_auth = strcmp(argv[i + 1], "negotiated") == 0;
      valid &= negotiated_auth || strcmp(argv[i + 1], "basic") == 0;
      has_options = true;
    } else if (strcmp(argv[i], "--cookie") == 0) {
      cookie = argv[i + 1];
      has_options = true;
    } else if (strcmp(argv[i], "--referrer") == 0) {
      referrer = argv[i + 1];
      has_options = true;
    } else if (strcmp(argv[i], "--checksum") == 0 || strcmp(argv[i], "--sha256") == 0) {
      sha256 = argv[i + 1];
      if (strcmp(argv[i], "--sha256") == 0) valid &= strlen(sha256) == 64;
      has_options = true;
    } else if (strcmp(argv[i], "--queue") == 0) {
      valid &= parse_id(argv[i + 1], &queue_id);
      has_options = true;
    } else if (strcmp(argv[i], "--video") == 0) {
      selection->video = argv[i + 1];
      valid &= selection->video[0] != '\0';
    } else if (strcmp(argv[i], "--audio") == 0) {
      selection->audio = argv[i + 1];
      valid &= selection->audio[0] != '\0';
    } else if (strcmp(argv[i], "--subtitle") == 0) {
      selection->subtitle = argv[i + 1];
      valid &= selection->subtitle[0] != '\0';
    } else if (strcmp(argv[i], "--limit") == 0) {
      if (!parse_u64(argv[i + 1], &speed_limit)) {
        LOG_WARN("Invalid speed limit");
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
      LOG_WARN("Unknown add option");
      valid = false;
    }
  }

  *opts_out = (IpcDownloadOptions){
      .auth_user = user,
      .auth_password = password,
      .negotiated_auth = negotiated_auth,
      .cookie = cookie,
      .referrer = referrer,
      .extra_headers = headers_buf[0] ? headers_buf : NULL,
      .expected_sha256 = sha256,
      .speed_limit_bps = speed_limit,
      .queue_id = queue_id,
  };

  opts_out->mirror_count = mirror_count;
  memcpy(opts_out->mirrors, mirrors, mirror_count * sizeof(*mirrors));
  *valid_out = valid;
  return has_options;
}

static void print_list_row(const IpcDownloadRecord *row) {
  const char *filename = path_last_component(row->dest_path);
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
  if (row->last_error[0]) {
    fputs("  (", stdout);
    for (const unsigned char *p = (const unsigned char *)row->last_error; *p; p++)
      putchar(*p < 32 || *p == 127 ? ' ' : *p);
    putchar(')');
  }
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
    int count = (daemon_version >= 23 ? ipc_send_list_page_with_category_v2 : ipc_send_list_page_with_size)(sock, raw_offset, request_limit,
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
      /* Category pages distinguish expired addresses within ERROR. */
      if (strcmp(rows[i].status, "Address expired") == 0)
        strcpy(rows[i].status, "ERROR");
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
  char resolved[IPC_MAX_PATH_LEN];
  if (!file_absolute_path(source, resolved, sizeof(resolved))) {
    fprintf(stderr, "%s %s\n", tr("cli.error.import_file"), source);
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

static int submit_add(IpcConnection sock, uint16_t daemon_version, const char *url,
                      const char *dest_dir, const IpcDownloadOptions *opts,
                      const IpcManifestSelection *selection) {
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
  if (selection) {
    if (ipc_add_manifest(sock, url, unique_path, &selected_opts, selection, &add) != 0) {
      fputs("Manifest selection requires a daemon with direct manifest support.\n", stderr);
      return 1;
    }
    if (!add.id) {
      fputs("Could not queue the manifest with this track selection. Check the URL and run cdm probe again.\n", stderr);
      return 1;
    }
  } else if (daemon_version >= 6) {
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

static int run_manifest_probe(IpcConnection sock, const char *url,
                              const IpcDownloadOptions *opts,
                              const IpcManifestSelection *selection) {
  char reply[IPC_MAX_FRAME_SIZE + 1];
  if (ipc_probe_manifest(sock, url, opts, selection, reply) != 0) {
    fputs("Manifest probing requires a daemon with direct manifest support.\n", stderr);
    return 1;
  }
  cJSON *catalog = cJSON_Parse(reply);
  const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(catalog, "status"));
  if (!status || (strcmp(status, "ready") && strcmp(status, "automatic"))) {
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(catalog, "error"));
    fprintf(stderr, "%s\n", message ? message : "Could not probe the manifest.");
    cJSON_Delete(catalog);
    return 1;
  }
  if (strcmp(status, "automatic") == 0)
    puts("This manifest has no selectable tracks. CDM will use the available stream.");
  const char *groups[] = {"variants", "audio", "subtitles"};
  const char *headings[] = {"Video", "Audio", "Subtitles"};
  for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
    const cJSON *tracks = cJSON_GetObjectItemCaseSensitive(catalog, groups[i]);
    if (cJSON_GetArraySize(tracks) == 0) continue;
    puts(headings[i]);
    const cJSON *track;
    cJSON_ArrayForEach(track, tracks) {
      const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(track, "id"));
      const char *label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(track, "label"));
      if (!id || !label) continue;
      printf("  %s\t", id);
      for (const unsigned char *p = (const unsigned char *)label; *p; p++)
        if (*p >= 32 && *p != 127) putchar(*p);
      puts(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(track, "supported")) ? "" : " (unavailable)");
    }
  }
  cJSON_Delete(catalog);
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
  FILE *fp = file_fopen(file, "r");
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
        submit_add(sock, daemon_version, url, dest_dir, NULL, NULL) != 0) {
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
  const char *error = update_json_string(root, "error");
  if (error[0])
    printf("update error: %s\n", error);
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
      if (update_json_bool(root, "can_apply"))
        puts("Install with: cdm update apply");
      else if (update_json_string(root, "asset_url")[0])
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

  CdmUpdateResult result;
  cdm_update_status_snapshot(&config, CDM_VERSION, &result);
  char *json = cdm_update_result_json(&result);
  cJSON *root = json ? cJSON_Parse(json) : NULL;
  cdm_update_result_json_free(json);
  if (!root)
    return 1;
  print_daemon_update_status(root);
  cJSON_Delete(root);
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

  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    fputs("Update check failed: could not initialize libcurl.\n", stderr);
    return 1;
  }
  CdmUpdateResult result;
  (void)cdm_update_check_run(&config, CDM_VERSION, force, &result);
  curl_global_cleanup();
  char *json = cdm_update_result_json(&result);
  cJSON *root = json ? cJSON_Parse(json) : NULL;
  cdm_update_result_json_free(json);
  if (!root)
    return 1;
  int rc = print_daemon_update_check(root);
  cJSON_Delete(root);
  return rc;
}

#ifndef _WIN32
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

static int run_update_rollback(int argc, char **argv) {
  bool valid = true;
  const char *root_option = update_root_option(argc, argv, "rollback", &valid);
  if (!valid)
    return 1;

  char refusal[256];
  if (!cdm_update_apply_allowed(cdm_install_source_detect(), refusal, sizeof(refusal))) {
    fprintf(stderr, "%s\n", refusal);
    return 1;
  }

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

#endif

static cJSON *update_exchange(IpcConnection sock, MsgType type) {
  char *json = config_exchange(sock, type, NULL);
  cJSON *root = json ? cJSON_Parse(json) : NULL;
  free(json);
  return root;
}

static void print_update_phase(const char *phase, unsigned progress, void *context) {
  (void)context;
  if (strcmp(phase, "checking") == 0)
    puts("Checking the signed update feed…");
  else if (strcmp(phase, "downloading") == 0 && progress % 10 == 0)
    printf("Downloading update (%u%%)\n", progress);
  else if (strcmp(phase, "verifying") == 0)
    puts("Verifying update…");
  else if (strcmp(phase, "applying") == 0)
    puts("Installing update…");
}

static int install_via_daemon(IpcConnection sock, bool download_only) {
  cJSON *reply = update_exchange(sock, download_only ? MSG_UPDATE_DOWNLOAD_V1
                                                      : MSG_UPDATE_APPLY_V1);
  if (!update_json_bool(reply, "ok")) {
    const char *error = update_json_string(reply, "error");
    fprintf(stderr, "Update failed: %s\n", error[0] ? error : "daemon did not accept the update request");
    cJSON_Delete(reply);
    return 1;
  }
  cJSON_Delete(reply);

  char previous_phase[16] = {0};
  unsigned previous_progress = 0;
  int64_t deadline = dm_monotonic_ms() + 600000;
  while (dm_monotonic_ms() < deadline) {
    reply = update_exchange(sock, MSG_UPDATE_STATUS_V1);
    if (!reply)
      break;
    const char *phase = update_json_string(reply, "phase");
    if (strcmp(phase, "restarting") == 0 || strcmp(phase, "downloaded") == 0) {
      puts(download_only ? "Downloaded and verified the update." : "Update ready. Restarting cdm.");
      cJSON_Delete(reply);
      return 0;
    }
    if (strcmp(phase, "failed") == 0) {
      fprintf(stderr, "Update failed: %s\n", update_json_string(reply, "error"));
      cJSON_Delete(reply);
      return 1;
    }
    unsigned progress = (unsigned)update_json_int(reply, "progress") / 10 * 10;
    if (strcmp(phase, previous_phase) != 0 || progress != previous_progress) {
      print_update_phase(phase, progress, NULL);
      snprintf(previous_phase, sizeof(previous_phase), "%s", phase);
      previous_progress = progress;
    }
    cJSON_Delete(reply);
    dm_thread_sleep_ms(200);
  }
  fputs("Update status is no longer available. Run cdm update status to check the result.\n", stderr);
  return 1;
}

static int run_update_install(int argc, char **argv, bool download_only) {
  CdmUpdateInstallOptions options = {.download_only = download_only};
  for (int i = 3; i < argc; i++) {
#ifndef _WIN32
    if (strcmp(argv[i], "--root") == 0 && !options.root && i + 1 < argc) {
      options.root = argv[++i];
      continue;
    }
    if (!download_only && strcmp(argv[i], "--restart") == 0) {
      options.restart = true;
      continue;
    }
#endif
    fputs("Invalid update option.\n", stderr);
    return 1;
  }

  uint16_t version;
  IpcConnection sock = connect_update_daemon(&version);
  if (ipc_connection_valid(sock)) {
    int rc;
    if (options.root && !download_only) {
      fputs("Stop the daemon before applying to an explicit install root.\n", stderr);
      rc = 1;
    } else {
      rc = install_via_daemon(sock, download_only);
    }
    ipc_client_disconnect(sock);
    return rc;
  }

  IpcDaemonLock lock;
  if (ipc_daemon_lock_acquire(&lock) != 0) {
    fputs("Could not connect to the running daemon for the update.\n", stderr);
    return 1;
  }
  options.wait_pid = (unsigned long)dm_current_process_id();
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    ipc_daemon_lock_release(lock);
    fputs("Update failed: could not initialize libcurl.\n", stderr);
    return 1;
  }
  DownloadManagerConfig config;
  config_get(&config);
  CdmUpdateResult result;
  bool ok = cdm_update_install(&config, CDM_VERSION, &options,
                               print_update_phase, NULL, &result);
  curl_global_cleanup();
  ipc_daemon_lock_release(lock);
  if (!ok) {
    fprintf(stderr, "Update failed: %s\n", result.error);
    return 1;
  }
  if (download_only)
    printf("Downloaded and verified cdm %s.\n", result.latest_version);
#ifdef _WIN32
  else
    printf("Verified cdm %s. Starting Windows setup.\n", result.latest_version);
#else
  else
    printf("Installed cdm %s.\n", result.latest_version);
#endif
  return 0;
}

static int run_update(int argc, char **argv) {
  const char *sub = argc >= 3 ? argv[2] : "";
  if (strcmp(sub, "status") == 0 && argc == 3)
    return run_update_status();
  if (strcmp(sub, "check") == 0)
    return run_update_check(argc, argv);
  if (strcmp(sub, "download") == 0)
    return run_update_install(argc, argv, true);
  if (strcmp(sub, "apply") == 0)
    return run_update_install(argc, argv, false);
#ifndef _WIN32
  if (strcmp(sub, "rollback") == 0)
    return run_update_rollback(argc, argv);
#endif
  fprintf(stderr,
#ifdef _WIN32
          "Usage: cdm update <status|check [--force]|download|apply>\n"
#else
          "Usage: cdm update <status|check|download|apply|rollback> [options]\n"
          "  status           Show the install source, channel, and last check\n"
          "  check [--force]  Fetch the update manifest for the channel\n"
          "  download         Download and verify the release asset\n"
          "  apply            Stage and activate a verified update\n"
          "                   (--root PATH for a bundle, --restart for the daemon)\n"
          "  rollback         Return to the previous version\n"
          "apply and rollback accept --root PATH for a versioned bundle\n"
#endif
  );
  return 1;
}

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

static int run_refresh(IpcConnection sock, uint16_t version, int argc, char **argv) {
  uint32_t id;
  if (version < 22) {
    fputs("Address replacement requires daemon protocol 22.\n", stderr);
    return 1;
  }
  if (argc < 4 || !parse_id(argv[2], &id)) goto usage;
  char headers[4096] = "";
  const char *referrer = "";
  bool force = false;
  for (int i = 4; i < argc; ++i) {
    if (!strcmp(argv[i], "--force")) force = true;
    else if (!strcmp(argv[i], "--referrer") && i + 1 < argc) referrer = argv[++i];
    else if (!strcmp(argv[i], "--header") && i + 1 < argc) {
      const char *line = argv[++i];
      if (!strchr(line, ':') || strpbrk(line, "\r\n") ||
          strlen(headers) + strlen(line) + 2 > sizeof(headers)) goto usage;
      if (headers[0]) strcat(headers, "\n");
      strcat(headers, line);
    } else goto usage;
  }
  cJSON *request = cJSON_CreateObject();
  bool valid = request && cJSON_AddNumberToObject(request, "id", id) &&
      cJSON_AddStringToObject(request, "url", argv[3]) &&
      cJSON_AddStringToObject(request, "headers", headers) &&
      cJSON_AddStringToObject(request, "referrer", referrer) &&
      cJSON_AddBoolToObject(request, "force", force);
  char *body = valid ? cJSON_PrintUnformatted(request) : NULL;
  cJSON_Delete(request);
  if (!body) return 1;
  size_t length = strlen(body);
  MsgHeader frame = {.type = MSG_REPLACE_ADDRESS_V1, .length = (uint32_t)length};
  uint8_t result = IPC_RESULT_ERROR;
  bool sent = length <= IPC_MAX_FRAME_SIZE && ipc_write_exact(sock, &frame, sizeof(frame)) == 0 &&
      ipc_write_exact(sock, body, length) == 0 && ipc_read_exact(sock, &result, 1) == 0;
  cJSON_free(body);
  if (sent && result == IPC_RESULT_OK) {
    printf("Address verified. Download %u queued.\n", id);
    return 0;
  }
  fputs(result == IPC_REFRESH_MISMATCH
      ? "Size, validator, or range support differs. Partial data kept. Use --force to restart from scratch.\n"
      : result == IPC_RESULT_REJECTED ? "Invalid request or download is not paused or failed.\n"
      : "Could not verify or save the replacement address.\n", stderr);
  return 1;
usage:
  fputs("Usage: cdm refresh ID URL [--header 'Name: value'] [--referrer URL] [--force]\n", stderr);
  return 2;
}

static bool queue_text(char *dest, size_t size, const char *value) {
  if (strlen(value) >= size)
    return false;
  strcpy(dest, value);
  return true;
}

static const char *const queue_days[] = {"Mon", "Tue", "Wed", "Thu",
                                         "Fri", "Sat", "Sun"};

static bool parse_weekdays(const char *value, uint8_t *mask) {
  *mask = 0;
  if (!strcmp(value, "all"))
    return true;
  for (;;) {
    unsigned i = 0;
    while (i < 7 && strncmp(value, queue_days[i], 3))
      i++;
    if (i == 7)
      return false;
    *mask |= 1u << i;
    value += 3;
    if (!*value)
      return true;
    if (*value++ != ',')
      return false;
  }
}

static bool parse_quota(const char *value, int64_t *bytes) {
  if (!strcmp(value, "0")) {
    *bytes = 0;
    return true;
  }
  if (!isdigit((unsigned char)*value))
    return false;
  errno = 0;
  char *end;
  unsigned long long n = strtoull(value, &end, 10);
  if (errno)
    return false;
  const char *fraction = NULL;
  size_t digits = 0;
  if (*end == '.') {
    fraction = ++end;
    while (isdigit((unsigned char)*end))
      end++;
    digits = (size_t)(end - fraction);
    if (!digits)
      return false;
  }
  while (*end == ' ')
    end++;
  uint64_t unit = !strcmp(end, "MB")   ? 1000000
                  : !strcmp(end, "GB") ? 1000000000
                                       : 0;
  if (!unit || n > INT64_MAX / unit)
    return false;
  uint64_t total = n * unit;
  for (size_t i = 0; i < digits; ++i) {
    unit /= 10;
    if (!unit)
      return false;
    total += (unsigned)(fraction[i] - '0') * unit;
  }
  if (total > INT64_MAX)
    return false;
  *bytes = (int64_t)total;
  return true;
}

static void print_quota_mb(int64_t bytes) {
  printf("%lld", (long long)(bytes / 1000000));
  if (bytes % 1000000) {
    char fraction[8];
    snprintf(fraction, sizeof(fraction), "%06u", (unsigned)(bytes % 1000000));
    size_t end = strlen(fraction);
    while (end && fraction[end - 1] == '0')
      fraction[--end] = 0;
    printf(".%s", fraction);
  }
  printf("MB");
}

static int run_queue(IpcConnection sock, bool v2, int argc, char **argv) {
  Queue queue = {0};
  uint32_t id = 0;
  if (argc < 3)
    goto usage;
  bool list = strcmp(argv[2], "list") == 0 && argc == 3;
  bool set = strcmp(argv[2], "set") == 0 && argc >= 6;
  bool add = strcmp(argv[2], "add") == 0 && argc >= 4;
  if (strcmp(argv[2], "delete") == 0 && argc == 4 && parse_id(argv[3], &id))
    return ipc_send_queue_delete(sock, id) != IPC_RESULT_OK;
  if (set && !parse_id(argv[3], &id))
    goto usage;
  if (list || set) {
    Queue *rows = NULL;
    int capacity = 64;
    int count;
    do {
      free(rows);
      rows = calloc((size_t)capacity, sizeof(*rows));
      if (!rows)
        return 1;
      count = ipc_send_queue_list(sock, v2, rows, capacity);
      if (count <= capacity)
        break;
      capacity = count;
    } while (true);
    for (int i = 0; i < count; i++) {
      if (list) {
        printf("%u\t%s\tpriority=%d\tlimit=%d\t%s-%s\t%s\t%s", rows[i].id,
               rows[i].name, rows[i].priority, rows[i].max_concurrent,
               rows[i].schedule_start, rows[i].schedule_stop,
               rows[i].post_action, rows[i].post_action_arg);
        if (v2) {
          const QueueRules *rules = &rows[i].rules;
          printf("\tweekdays=");
          if (!rules->weekdays)
            printf("all");
          bool first = true;
          for (unsigned d = 0; d < 7; ++d) {
            if (!(rules->weekdays & (1u << d)))
              continue;
            printf("%s%s", first ? "" : ",", queue_days[d]);
            first = false;
          }
          printf("\tdate=%s\tkeep-awake=%s\thourly-quota=", rules->date,
                 rules->keep_awake ? "on" : "off");
          print_quota_mb(rules->hourly_bytes);
          printf("\tdaily-quota=");
          print_quota_mb(rules->daily_bytes);
        }
        putchar('\n');
      }
      if (rows[i].id == id)
        queue = rows[i];
    }
    free(rows);
    if (list || count < 0)
      return count < 0;
    if (!queue.id)
      return 1;
  } else if (!add || !queue_text(queue.name, sizeof(queue.name), argv[3]))
    goto usage;
  for (int i = 4; i < argc; i += 2) {
    if (i + 1 == argc)
      goto usage;
    const char *flag = argv[i], *value = argv[i + 1];
    uint64_t n;
    if (!strcmp(flag, "--priority") || !strcmp(flag, "--limit")) {
      if (!parse_u64(value, &n) || n > 1000)
        goto usage;
      if (!strcmp(flag, "--priority"))
        queue.priority = (int)n;
      else
        queue.max_concurrent = (int)n;
    } else if (!strcmp(flag, "--name") && id != 1) {
      if (!queue_text(queue.name, sizeof(queue.name), value))
        goto usage;
    } else if (!strcmp(flag, "--start")) {
      if (!queue_text(queue.schedule_start, sizeof(queue.schedule_start),
                      value))
        goto usage;
    } else if (!strcmp(flag, "--stop")) {
      if (!queue_text(queue.schedule_stop, sizeof(queue.schedule_stop), value))
        goto usage;
    } else if (v2 && !strcmp(flag, "--weekdays")) {
      if (!parse_weekdays(value, &queue.rules.weekdays))
        goto usage;
    } else if (v2 && !strcmp(flag, "--date")) {
      if (!queue_text(queue.rules.date, sizeof(queue.rules.date), value))
        goto usage;
    } else if (v2 && !strcmp(flag, "--keep-awake")) {
      if (strcmp(value, "on") && strcmp(value, "off"))
        goto usage;
      queue.rules.keep_awake = !strcmp(value, "on");
    } else if (v2 && !strcmp(flag, "--hourly-quota")) {
      if (!parse_quota(value, &queue.rules.hourly_bytes))
        goto usage;
    } else if (v2 && !strcmp(flag, "--daily-quota")) {
      if (!parse_quota(value, &queue.rules.daily_bytes))
        goto usage;
    } else if (!strcmp(flag, "--action")) {
      if (!queue_text(queue.post_action, sizeof(queue.post_action), value))
        goto usage;
    } else if (!strcmp(flag, "--command")) {
      if (!queue_text(queue.post_action_arg, sizeof(queue.post_action_arg),
                      value))
        goto usage;
    } else
      goto usage;
  }
  if (set)
    return ipc_send_queue_update(sock, v2, &queue) != IPC_RESULT_OK;
  if (ipc_send_queue_create(sock, v2, &queue, &id) != 0)
    return 1;
  printf("%u\n", id);
  return 0;
usage:
  fputs(
      "Usage: cdm queue list | add NAME | set ID | delete ID\n"
      "Options: --name NAME --priority N --limit N --start HH:MM --stop HH:MM "
      "--weekdays all|Mon,Tue,... --date YYYY-MM-DD --keep-awake on|off "
      "--hourly-quota NMB|NGB|0 --daily-quota NMB|NGB|0 "
      "--action none|sleep|shutdown|command --command COMMAND\n",
      stderr);
  return 2;
}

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
    puts("  probe URL [request options]          List HLS or DASH track IDs");
    puts("  add URL [directory] [--video ID] [--audio ID] [--subtitle ID]");
    puts(tr("cli.help.queue"));
    puts(tr("cli.help.header"));
    puts(tr("cli.help.batch"));
    puts(tr("cli.help.pause"));
    puts("  mirror list ID | mirror add ID URL | mirror remove ID URL");
    puts("  set-speed-limit <id> <bytes/sec>   Change speed limit (0 for unlimited)");
    puts(tr("cli.help.resume"));
    puts("  refresh ID URL [--header HEADER] [--force]  Replace address and resume");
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
    FILE *probe = file_fopen(argv[3], "r");
    if (!probe) {
      fprintf(stderr, "%s %s\n", tr("cli.error.url_file"), strerror(errno));
      return 2;
    }
    fclose(probe);
  }

  if (argc >= 2 && strcmp(argv[1], "update") == 0)
    return run_update(argc, argv);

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
  if (strcmp(cmd, "mirror") == 0) {
    ret = run_mirror(sock, argc, argv);
    if (ret)
      fputs("Mirror command failed. Usage: mirror list ID | mirror add ID URL | mirror remove ID URL\n", stderr);
  } else if (strcmp(cmd, "queue") == 0) {
    ret = daemon_version >= 5
              ? run_queue(sock, daemon_version >= 25, argc, argv)
              : 1;
    if (ret == 1) fputs("Queue operation failed.\n", stderr);
  } else if (strcmp(cmd, "list") == 0) {
    ret = run_list(sock, daemon_version, argc, argv);

  } else if (strcmp(cmd, "config") == 0) {
    ret = run_config(sock, argc, argv);

  } else if (strcmp(cmd, "export") == 0) {
    ret = run_export(sock, daemon_version, argc, argv);

  } else if (strcmp(cmd, "import") == 0) {
    ret = run_import(sock, daemon_version, argc, argv);

  } else if (strcmp(cmd, "add") == 0 && argc >= 3 &&
             strcmp(argv[2], "--file") == 0) {
    if (argc < 4 || argc > 5) {
      fprintf(stderr, "%s\n", tr("cli.usage.batch"));
      ret = 1;
    } else
      ret = run_batch_add(sock, daemon_version, argv[3],
                          argc == 5 ? argv[4] : NULL);

  } else if ((strcmp(cmd, "add") == 0 || strcmp(cmd, "probe") == 0) && argc >= 3) {
    const char *url = argv[2];
    bool probe = strcmp(cmd, "probe") == 0;
    int first_opt_index = 3;
    const char *dest_dir = NULL;

    if (!probe && argc >= 4 && strncmp(argv[3], "--", 2) != 0) {
      dest_dir = argv[3];
      first_opt_index = 4;
    }
    IpcDownloadOptions opts;
    IpcManifestSelection selection = {0};
    char headers_buf[4096] = {0};
    bool valid_opts = false;
    bool has_opts =
        parse_add_options(argc, argv, first_opt_index, headers_buf,
                          sizeof(headers_buf), &opts, &selection, &valid_opts);
    bool selecting = selection.video || selection.audio || selection.subtitle;
    if ((probe || selecting) && (daemon_version < 25 || opts.mirror_count)) {
      fputs("Direct manifest track selection requires a compatible daemon and a single URL.\n", stderr);
      ipc_client_disconnect(sock);
      return 1;
    }
    if (!valid_opts || (opts.mirror_count && daemon_version < 25) || (opts.expected_sha256 && strlen(opts.expected_sha256) != 64 && daemon_version < 24) ||
        (opts.queue_id && daemon_version < 5)) {
      fprintf(stderr, "%s\n", tr("cli.error.add_options"));
      ipc_client_disconnect(sock);
      return 1;
    }

    if (probe)
      ret = run_manifest_probe(sock, url, has_opts ? &opts : NULL, selecting ? &selection : NULL);
    else
      ret = submit_add(sock, daemon_version, url, dest_dir, has_opts ? &opts : NULL,
                       selecting ? &selection : NULL);

  } else if (strcmp(cmd, "set-speed-limit") == 0) {
    uint32_t id;
    uint64_t cap;
    if (argc != 4 || !parse_id(argv[2], &id) || !parse_u64(argv[3], &cap) ||
        cap > INT64_MAX || ipc_send_speed_limit(sock, id, cap) != 0) {
      fprintf(stderr, "Could not set speed limit. Usage: set-speed-limit ID BYTES_PER_SECOND\n");
      ret = 1;
    }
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

  } else if (strcmp(cmd, "refresh") == 0) {
    ret = run_refresh(sock, daemon_version, argc, argv);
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
