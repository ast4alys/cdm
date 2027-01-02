// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "db.h"
#include "../engine/hls.h"
#include "../engine/dash.h"

#include "../core/queue_manager.h"
#include "../platform/file_io.h"
#include "../platform/thread.h"
#include "../utils/log.h"
#include "../utils/config.h"
#include "../utils/path.h"
#include "../utils/url.h"
#include "sqlite3.h"

#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

/* Global state */

static sqlite3 *g_db = NULL;

static bool db_ready(void) { return g_db != NULL; }

static bool db_column_exists(const char *table, const char *column) {
  char sql[128];
  snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return false;

  bool found = false;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *name = (const char *)sqlite3_column_text(stmt, 1);
    if (name && strcmp(name, column) == 0) {
      found = true;
      break;
    }
  }
  sqlite3_finalize(stmt);
  return found;
}

/* Lifecycle */

static bool seed_categories(void) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
        "INSERT OR IGNORE INTO categories(name,created_at) "
        "SELECT ?,strftime('%s','now') WHERE (SELECT count(*) FROM categories) < ?",
        -1, &stmt, NULL) != SQLITE_OK)
    return false;
  bool ok = true;
  for (size_t i = 0; ok && i + 1 < CDM_CATEGORY_RULE_COUNT; i++) {
    sqlite3_bind_text(stmt, 1, config_category_name(i), -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, IPC_CATEGORY_MAX);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_reset(stmt);
  }
  sqlite3_finalize(stmt);
  return ok;
}

/* Fold the old extension-named category into the built-in archive category. */
static bool merge_zip_category(char **error) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "PRAGMA user_version", -1, &stmt, NULL) != SQLITE_OK)
    return false;
  int version = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
  sqlite3_finalize(stmt);
  if (version < 0)
    return false;
  if (version >= 22)
    return true;

  return sqlite3_exec(g_db,
      "INSERT OR IGNORE INTO categories(name,created_at) "
      "SELECT 'Compressed',strftime('%s','now') "
      "WHERE EXISTS(SELECT 1 FROM categories WHERE trim(name)='zip' COLLATE NOCASE) "
      "OR EXISTS(SELECT 1 FROM downloads WHERE trim(category_id)='zip' COLLATE NOCASE);"
      "UPDATE downloads SET category_id=(SELECT id FROM categories WHERE name='Compressed') "
      "WHERE trim(category_id)='zip' COLLATE NOCASE "
      "OR category_id IN (SELECT id FROM categories WHERE id<>1 AND trim(name)='zip' COLLATE NOCASE);"
      "DELETE FROM categories WHERE id<>1 AND trim(name)='zip' COLLATE NOCASE;",
      NULL, NULL, error) == SQLITE_OK;
}

static bool categorize_existing_downloads(void) {
  Category *categories = NULL;
  size_t count = 0;
  if (db_category_list(&categories, &count) != 0)
    return false;
  sqlite3_stmt *read = NULL, *update = NULL;
  bool ok = sqlite3_prepare_v2(g_db,
      "SELECT id,dest_path FROM downloads WHERE category_id=1 AND id>? ORDER BY id LIMIT 1",
      -1, &read, NULL) == SQLITE_OK &&
      sqlite3_prepare_v2(g_db, "UPDATE downloads SET category_id=? WHERE id=?",
                        -1, &update, NULL) == SQLITE_OK;
  sqlite3_int64 id = 0;
  while (ok) {
    sqlite3_bind_int64(read, 1, id);
    int step = sqlite3_step(read);
    if (step != SQLITE_ROW) {
      ok = step == SQLITE_DONE;
      break;
    }
    id = sqlite3_column_int64(read, 0);
    const char *path = (const char *)sqlite3_column_text(read, 1);
    const Category *category = path
        ? category_match(categories, count, path_last_component(path), NULL, 0)
        : NULL;
    sqlite3_reset(read);
    if (category && category->id != 1) {
      sqlite3_bind_int64(update, 1, category->id);
      sqlite3_bind_int64(update, 2, id);
      ok = sqlite3_step(update) == SQLITE_DONE;
      sqlite3_reset(update);
    }
  }
  sqlite3_finalize(read);
  sqlite3_finalize(update);
  free(categories);
  return ok;
}

int db_init(const char *db_path) {
  if (!db_path || db_path[0] == '\0')
    return -1;

  db_close();
  sqlite3 *opened_db = NULL;
  int rc = sqlite3_open(db_path, &opened_db);
  if (rc != SQLITE_OK) {
    LOG_ERROR("cannot open database %s: %s", db_path,
              opened_db ? sqlite3_errmsg(opened_db) : "unknown error");
    if (opened_db)
      sqlite3_close(opened_db);
    return -1;
  }
  g_db = opened_db;

  char *pragma_error = NULL;
  rc = sqlite3_exec(g_db, "PRAGMA foreign_keys = ON;", NULL, NULL,
                    &pragma_error);
  if (rc != SQLITE_OK) {
    LOG_ERROR("failed to enable SQLite foreign keys: %s",
              pragma_error ? pragma_error : "unknown error");
    sqlite3_free(pragma_error);
    db_close();
    return -1;
  }
  sqlite3_free(pragma_error);

  /* Enable WAL for better concurrent read performance. */
  sqlite3_exec(g_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);

  const char *schema =
      "CREATE TABLE IF NOT EXISTS categories ("
      "  id INTEGER PRIMARY KEY,"
      "  name TEXT NOT NULL UNIQUE,"
      "  extensions TEXT NOT NULL DEFAULT '',"
      "  default_dir TEXT NOT NULL DEFAULT '',"
      "  created_at INTEGER NOT NULL DEFAULT 0"
      ");"
      "CREATE TABLE IF NOT EXISTS queues ("
      "  id INTEGER PRIMARY KEY,"
      "  name TEXT NOT NULL UNIQUE,"
      "  priority INTEGER NOT NULL DEFAULT 0,"
      "  max_concurrent INTEGER NOT NULL DEFAULT 0,"
      "  schedule_start TEXT NOT NULL DEFAULT '',"
      "  schedule_stop TEXT NOT NULL DEFAULT '',"
      "  post_action TEXT NOT NULL DEFAULT 'none',"
      "  post_action_arg TEXT NOT NULL DEFAULT '',"
      "  post_action_pending_since INTEGER NOT NULL DEFAULT 0,"
      "  post_action_fired INTEGER NOT NULL DEFAULT 0,"
      "  created_at INTEGER NOT NULL DEFAULT 0"
      ");"
      "CREATE TABLE IF NOT EXISTS downloads ("
      "  id              INTEGER PRIMARY KEY,"
      "  url             TEXT NOT NULL,"
      "  dest_path       TEXT NOT NULL,"
      "  total_size      INTEGER DEFAULT 0,"
      "  status          TEXT DEFAULT 'QUEUED',"
      "  priority        INTEGER DEFAULT 0,"
      "  created_at      INTEGER,"
      "  cookie          TEXT DEFAULT '',"
      "  referrer        TEXT DEFAULT '',"
      "  extra_headers   TEXT DEFAULT '',"
      "  expected_sha256 TEXT DEFAULT '',"
      "  speed_limit_bps INTEGER DEFAULT 0,"
      "  reserved_file   INTEGER DEFAULT 0,"
      "  etag            TEXT DEFAULT '',"
      "  last_modified   TEXT DEFAULT '',"
      "  auto_filename   INTEGER DEFAULT 0,"
      "  auth_user       TEXT DEFAULT '',"
      "  auth_password   TEXT DEFAULT '',"
      "  schedule_paused INTEGER NOT NULL DEFAULT 0,"
      "  queue_id INTEGER DEFAULT 1 REFERENCES queues(id) ON DELETE SET NULL,"
      "  category_id INTEGER NOT NULL DEFAULT 1 REFERENCES categories(id),"
      "  requires_browser_context INTEGER NOT NULL DEFAULT 0,"
      "  media_kind INTEGER NOT NULL DEFAULT 0 CHECK(media_kind BETWEEN 0 AND 3),"
      "  companion_path TEXT NOT NULL DEFAULT '',"
      "  site_grab INTEGER NOT NULL DEFAULT 0 CHECK(site_grab IN (0,1)),"
      "  site_format_id TEXT NOT NULL DEFAULT '',"
      "  site_format_has_audio INTEGER NOT NULL DEFAULT 0 CHECK(site_format_has_audio IN (0,1)),"
      "  site_grab_public INTEGER NOT NULL DEFAULT 0 CHECK(site_grab_public IN (0,1)),"
      "  last_error TEXT NOT NULL DEFAULT ''"
      ");"
      ""
      "CREATE TABLE IF NOT EXISTS chunks ("
      "  download_id INTEGER,"
      "  range_start INTEGER,"
      "  range_end   INTEGER,"
      "  bytes_done  INTEGER DEFAULT 0,"
      "  FOREIGN KEY(download_id) REFERENCES downloads(id) ON DELETE CASCADE"
      ");";

  char *err_msg = NULL;
  rc = sqlite3_exec(g_db, schema, NULL, NULL, &err_msg);
  if (rc != SQLITE_OK) {
    LOG_ERROR("schema creation failed: %s", err_msg);
    sqlite3_free(err_msg);
    db_close();
    return -1;
  }

  static const char *migration_names[] = {"cookie", "referrer", "extra_headers",
                                          "expected_sha256", "speed_limit_bps",
                                          "reserved_file", "etag",
                                          "last_modified", "auto_filename",
                                          "auth_user", "auth_password",
                                          "queue_id", "schedule_paused",
                                          "category_id", "category_manual", "auto_category_directory", "requires_browser_context", "media_kind", "companion_path", "site_grab", "last_error",
                                          "site_format_id", "site_format_has_audio", "site_grab_public",
                                          "windows_file_identity", "windows_companion_identity",
                                          "http_resume_fingerprint", "posix_file_identity",
                                          "http_strong_date", "http_output", "strict_stream", "stream_layout", "verified_address", "source_page", "negotiated_auth"};
  static const char *migration_types[] = {"TEXT DEFAULT ''", "TEXT DEFAULT ''",
                                          "TEXT DEFAULT ''", "TEXT DEFAULT ''",
                                          "INTEGER DEFAULT 0", "INTEGER DEFAULT 0",
                                          "TEXT DEFAULT ''", "TEXT DEFAULT ''",
                                          "INTEGER DEFAULT 0", "TEXT DEFAULT ''",
                                          "TEXT DEFAULT ''",
                                          "INTEGER DEFAULT 1 REFERENCES queues(id) ON DELETE SET NULL",
                                          "INTEGER NOT NULL DEFAULT 0",
                                          "INTEGER NOT NULL DEFAULT 1 REFERENCES categories(id)",
                                          "INTEGER NOT NULL DEFAULT 0", "INTEGER NOT NULL DEFAULT 0",
                                          "INTEGER NOT NULL DEFAULT 0",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(media_kind BETWEEN 0 AND 3)",
                                          "TEXT NOT NULL DEFAULT ''",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(site_grab IN (0,1))",
                                          "TEXT NOT NULL DEFAULT ''",
                                          "TEXT NOT NULL DEFAULT ''",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(site_format_has_audio IN (0,1))",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(site_grab_public IN (0,1))",
                                          "BLOB CHECK(windows_file_identity IS NULL OR length(windows_file_identity)=24)",
                                          "BLOB CHECK(windows_companion_identity IS NULL OR length(windows_companion_identity)=24)",
                                          "TEXT NOT NULL DEFAULT ''",
                                          "BLOB CHECK(posix_file_identity IS NULL OR length(posix_file_identity)=16)",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(http_strong_date IN (0,1))",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(http_output BETWEEN 0 AND 2)",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(strict_stream IN (0,1))",
                                          "TEXT NOT NULL DEFAULT ''",
                                          "INTEGER NOT NULL DEFAULT 0 CHECK(verified_address IN (0,1))",
                                          "TEXT NOT NULL DEFAULT ''", "INTEGER NOT NULL DEFAULT 0"};

  char *migration_error = NULL;
  /* SQLite requires a NULL default when adding REFERENCES with FK checks
   * enabled. Disable enforcement before BEGIN, then validate and restore it. */
  bool migrating_categories = !db_column_exists("downloads", "category_manual");
  bool adding_reference = !db_column_exists("downloads", "queue_id") ||
                          !db_column_exists("downloads", "category_id");
  if (adding_reference &&
      sqlite3_exec(g_db, "PRAGMA foreign_keys=OFF;", NULL, NULL, NULL) !=
          SQLITE_OK) {
    db_close();
    return -1;
  }
  rc = sqlite3_exec(g_db, "BEGIN;", NULL, NULL, &migration_error);
  if (rc != SQLITE_OK) {
    LOG_ERROR("could not begin database migration: %s",
              migration_error ? migration_error : "unknown error");
    sqlite3_free(migration_error);
    db_close();
    return -1;
  }
  sqlite3_free(migration_error);

  rc = sqlite3_exec(g_db,
      "INSERT OR IGNORE INTO categories(id,name,extensions,default_dir,created_at) "
      "VALUES(1,'Default','','',strftime('%s','now'));",
      NULL, NULL, &migration_error);
  if (rc != SQLITE_OK)
    goto action_migration_failed;
  sqlite3_free(migration_error);

  rc = sqlite3_exec(g_db,
      "INSERT OR IGNORE INTO queues(id,name,priority,max_concurrent,"
      "schedule_start,schedule_stop,post_action,post_action_arg,created_at) "
      "VALUES(1,'Default',0,0,'','','none','',strftime('%s','now'));",
      NULL, NULL, &migration_error);
  if (rc != SQLITE_OK) {
    LOG_ERROR("could not seed default queue: %s",
              migration_error ? migration_error : "unknown error");
    sqlite3_free(migration_error);
    sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
    db_close();
    return -1;
  }
  sqlite3_free(migration_error);

  for (size_t i = 0; i < sizeof(migration_names) / sizeof(migration_names[0]);
       i++) {
    if (db_column_exists("downloads", migration_names[i]))
      continue;
    char sql[256];
    snprintf(sql, sizeof(sql), "ALTER TABLE downloads ADD COLUMN %s %s",
             migration_names[i], migration_types[i]);
    rc = sqlite3_exec(g_db, sql, NULL, NULL, &migration_error);
    if (rc != SQLITE_OK) {
      LOG_ERROR("migration failed for '%s': %s", sql,
                migration_error ? migration_error : "unknown error");
      sqlite3_free(migration_error);
      sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
      db_close();
      return -1;
    }
    sqlite3_free(migration_error);
  }

  const char *rule_columns[] = {"weekdays", "keep_awake", "schedule_date",
                                "hourly_bytes", "daily_bytes"};
  for (size_t i = 0; i < sizeof(rule_columns) / sizeof(rule_columns[0]); ++i) {
    if (db_column_exists("queues", rule_columns[i]))
      continue;
    char sql[128];
    snprintf(sql, sizeof(sql), "ALTER TABLE queues ADD COLUMN %s %s",
             rule_columns[i],
             i == 2 ? "TEXT NOT NULL DEFAULT ''"
                    : "INTEGER NOT NULL DEFAULT 0");
    if (sqlite3_exec(g_db, sql, NULL, NULL, &migration_error) != SQLITE_OK)
      goto action_migration_failed;
  }
  if (sqlite3_exec(g_db,
                   "CREATE TABLE IF NOT EXISTS queue_usage("
                   "queue_id INTEGER REFERENCES queues(id) ON DELETE CASCADE,"
                   "minute INTEGER NOT NULL, bytes INTEGER NOT NULL,"
                   "PRIMARY KEY(queue_id,minute)) WITHOUT ROWID",
                   NULL, NULL, &migration_error) != SQLITE_OK)
    goto action_migration_failed;

  if (!db_column_exists("queues", "post_action_pending_since") &&
      sqlite3_exec(g_db,
          "ALTER TABLE queues ADD COLUMN post_action_pending_since "
          "INTEGER NOT NULL DEFAULT 0", NULL, NULL, &migration_error) !=
          SQLITE_OK)
    goto action_migration_failed;
  if (!db_column_exists("queues", "post_action_fired") &&
      sqlite3_exec(g_db,
          "ALTER TABLE queues ADD COLUMN post_action_fired "
          "INTEGER NOT NULL DEFAULT 0", NULL, NULL, &migration_error) !=
          SQLITE_OK)
    goto action_migration_failed;
  if (sqlite3_exec(g_db,
      "CREATE INDEX IF NOT EXISTS downloads_queue_status_idx "
      "ON downloads(COALESCE(queue_id,1),status);"
      "CREATE TRIGGER IF NOT EXISTS queue_action_insert "
      "AFTER INSERT ON downloads BEGIN "
      "UPDATE queues SET post_action_pending_since=0,post_action_fired=0 "
      "WHERE id=COALESCE(NEW.queue_id,1); END;"
      "CREATE TRIGGER IF NOT EXISTS queue_action_incomplete "
      "AFTER UPDATE OF status,queue_id ON downloads "
      "WHEN NEW.status<>'DONE' OR NEW.queue_id IS NOT OLD.queue_id BEGIN "
      "UPDATE queues SET post_action_pending_since=0,post_action_fired=0 "
      "WHERE id=COALESCE(NEW.queue_id,1); END;"
      "CREATE TRIGGER IF NOT EXISTS queue_action_changed "
      "AFTER UPDATE OF post_action,post_action_arg ON queues "
      "WHEN NEW.post_action IS NOT OLD.post_action OR "
      "NEW.post_action_arg IS NOT OLD.post_action_arg BEGIN "
      "UPDATE queues SET post_action_pending_since=0,post_action_fired=0 "
      "WHERE id=NEW.id; END;",
      NULL, NULL, &migration_error) != SQLITE_OK)
    goto action_migration_failed;

  migration_error = NULL;
  if (!merge_zip_category(&migration_error) || !seed_categories() ||
      (migrating_categories && !categorize_existing_downloads()))
    goto action_migration_failed;

  sqlite3_stmt *fk_check = NULL;
  if (sqlite3_prepare_v2(g_db, "PRAGMA foreign_key_check", -1,
                         &fk_check, NULL) != SQLITE_OK ||
      sqlite3_step(fk_check) != SQLITE_DONE) {
    LOG_ERROR("database migration failed foreign key check");
    sqlite3_finalize(fk_check);
    sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
    db_close();
    return -1;
  }
  sqlite3_finalize(fk_check);

  if (sqlite3_exec(g_db,
      "CREATE TABLE IF NOT EXISTS job_mirrors("
      " job_id INTEGER NOT NULL REFERENCES downloads(id) ON DELETE CASCADE,"
      " url TEXT NOT NULL, normalized_url TEXT NOT NULL,"
      " status TEXT NOT NULL DEFAULT 'pending', last_error TEXT NOT NULL DEFAULT '',"
      " PRIMARY KEY(job_id,normalized_url));"
      "CREATE TABLE IF NOT EXISTS windows_media_publications("
      " download_id INTEGER PRIMARY KEY REFERENCES downloads(id) ON DELETE CASCADE,"
      " reservation TEXT NOT NULL, reservation_id BLOB NOT NULL CHECK(length(reservation_id)=24),"
      " primary_name TEXT NOT NULL, primary_path TEXT NOT NULL,"
      " primary_id BLOB NOT NULL CHECK(length(primary_id)=24),"
      " companion_name TEXT NOT NULL, companion_path TEXT NOT NULL,"
      " companion_id BLOB CHECK(companion_id IS NULL OR length(companion_id)=24),"
      " total_size INTEGER NOT NULL,scan_error TEXT NOT NULL DEFAULT '');"
      "CREATE TRIGGER IF NOT EXISTS windows_media_publication_done"
      " AFTER UPDATE OF status ON downloads WHEN NEW.status='DONE' BEGIN"
      " DELETE FROM windows_media_publications WHERE download_id=NEW.id; END;",
      NULL, NULL, &migration_error) != SQLITE_OK)
    goto action_migration_failed;

  migration_error = NULL;
  rc = sqlite3_exec(g_db, "PRAGMA user_version = 25; COMMIT;", NULL, NULL,
                    &migration_error);
  if (rc != SQLITE_OK) {
    LOG_ERROR("could not commit database migration: %s",
              migration_error ? migration_error : "unknown error");
    sqlite3_free(migration_error);
    sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
    db_close();
    return -1;
  }
  sqlite3_free(migration_error);
  if (adding_reference &&
      sqlite3_exec(g_db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL) !=
          SQLITE_OK) {
    db_close();
    return -1;
  }

  LOG_INFO("opened %s", db_path);
  return 0;

action_migration_failed:
  LOG_ERROR("post-action migration failed: %s",
            migration_error ? migration_error : "unknown error");
  sqlite3_free(migration_error);
  sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
  db_close();
  return -1;
}

static bool category_valid(const Category *category) {
  if (!category || !memchr(category->name, 0, sizeof(category->name)) ||
      !category->name[0] ||
      !memchr(category->extensions, 0, sizeof(category->extensions)) ||
      !memchr(category->default_dir, 0, sizeof(category->default_dir)))
    return false;
  const char *name = category->name;
  while (*name == ' ')
    name++;
  size_t name_length = strlen(name);
  while (name_length > 0 && name[name_length - 1] == ' ')
    name_length--;
  if (name_length == 3 && sqlite3_strnicmp(name, "zip", 3) == 0)
    return false;
  const char *extensions = category->extensions;
  size_t length = strlen(extensions);
  if (length && (extensions[0] == ',' || extensions[length - 1] == ','))
    return false;
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)extensions[i];
    if (c == ',') {
      if (i && extensions[i - 1] == ',')
        return false;
    } else if (!islower(c) && !isdigit(c))
      return false;
  }
  return true;
}

static bool read_category_row(sqlite3_stmt *stmt, Category *out) {
  memset(out, 0, sizeof(*out));
  out->id = (uint32_t)sqlite3_column_int64(stmt, 0);
  char *fields[] = {out->name, out->extensions, out->default_dir};
  size_t sizes[] = {sizeof(out->name), sizeof(out->extensions),
                    sizeof(out->default_dir)};
  for (int i = 0; i < 3; ++i) {
    const char *value = (const char *)sqlite3_column_text(stmt, i + 1);
    int bytes = sqlite3_column_bytes(stmt, i + 1);
    if (!value || bytes < 0 || (size_t)bytes >= sizes[i])
      return false;
    memcpy(fields[i], value, (size_t)bytes);
  }
  out->created_at = sqlite3_column_int64(stmt, 4);
  return true;
}

int db_category_list(Category **out, size_t *count) {
  if (!db_ready() || !out || !count)
    return -1;
  *out = NULL;
  *count = 0;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM categories", -1,
                         &stmt, NULL) != SQLITE_OK)
    return -1;
  int step = sqlite3_step(stmt);
  int64_t total = step == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
  sqlite3_finalize(stmt);
  if (total < 0 || (uint64_t)total > SIZE_MAX / sizeof(Category))
    return -1;
  Category *rows = calloc((size_t)total ? (size_t)total : 1,
                          sizeof(Category));
  if (!rows)
    return -1;
  if (sqlite3_prepare_v2(g_db,
      "SELECT id,name,extensions,default_dir,created_at FROM categories "
      "ORDER BY id", -1, &stmt, NULL) != SQLITE_OK) {
    free(rows);
    return -1;
  }
  size_t n = 0;
  while ((step = sqlite3_step(stmt)) == SQLITE_ROW && n < (size_t)total) {
    if (!read_category_row(stmt, &rows[n]))
      break;
    n++;
  }
  sqlite3_finalize(stmt);
  if (step != SQLITE_DONE) {
    free(rows);
    return -1;
  }
  ConfigCategories config;
  config_get_categories(&config);
  for (size_t row = 0; row < n; row++) {
    for (size_t rule = 0; rule < CDM_CATEGORY_RULE_COUNT; rule++) {
      const char *name = config_category_name(rule);
      bool fallback = rule + 1 == CDM_CATEGORY_RULE_COUNT;
      if (fallback ? rows[row].id != 1 : strcmp(rows[row].name, name) != 0)
        continue;
      if (fallback)
        snprintf(rows[row].name, sizeof(rows[row].name), "%s", name);
      if (!rows[row].extensions[0])
        snprintf(rows[row].extensions, sizeof(rows[row].extensions), "%s", config.rules[rule].extensions);
      if (!rows[row].default_dir[0])
        snprintf(rows[row].default_dir, sizeof(rows[row].default_dir), "%s", config.rules[rule].folder);
      memcpy(rows[row].mime, config.rules[rule].mime, sizeof(rows[row].mime));
      break;
    }
  }
  *out = rows;
  *count = n;
  return 0;
}

int db_category_create(const Category *category, uint32_t *out_id) {
  if (!db_ready() || !category_valid(category) || !out_id)
    return -1;
  *out_id = 0;
  sqlite3_stmt *limit_stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM categories", -1,
                         &limit_stmt, NULL) != SQLITE_OK)
    return -1;
  int limit_step = sqlite3_step(limit_stmt);
  int64_t count = limit_step == SQLITE_ROW
                      ? sqlite3_column_int64(limit_stmt, 0) : INT64_MAX;
  sqlite3_finalize(limit_stmt);
  if (count >= IPC_CATEGORY_MAX)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "INSERT INTO categories(name,extensions,default_dir,created_at) "
      "VALUES(?,?,?,?)", -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, category->name, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, category->extensions, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, category->default_dir, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)time(NULL));
  int step = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (step != SQLITE_DONE)
    return -1;
  *out_id = (uint32_t)sqlite3_last_insert_rowid(g_db);
  return *out_id ? 0 : -1;
}

int db_category_update(const Category *category) {
  if (!db_ready() || !category_valid(category) || category->id <= 1)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "UPDATE categories SET name=?,extensions=?,default_dir=? WHERE id=?",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, category->name, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, category->extensions, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, category->default_dir, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)category->id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_category_delete(uint32_t id) {
  if (!db_ready() || id <= 1)
    return -1;
  if (sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "UPDATE downloads SET category_id=1 WHERE category_id=?", -1,
      &stmt, NULL) != SQLITE_OK)
    goto category_delete_failed;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  stmt = NULL;
  if (step != SQLITE_DONE ||
      sqlite3_prepare_v2(g_db, "DELETE FROM categories WHERE id=?", -1,
                         &stmt, NULL) != SQLITE_OK)
    goto category_delete_failed;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  stmt = NULL;
  if (step == SQLITE_DONE && changed == 1 &&
      sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
    return 0;
category_delete_failed:
  sqlite3_finalize(stmt);
  sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
  return -1;
}

int db_assign_category(uint32_t category, const uint32_t *ids, size_t count) {
  if (!db_ready() || !category || !count ||
      sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    return -1;
  sqlite3_stmt *stmt = NULL;
  bool ok = sqlite3_prepare_v2(g_db,
      "UPDATE downloads SET category_id=?, category_manual=1, auto_category_directory=0 "
      "WHERE id=? AND EXISTS(SELECT 1 FROM categories WHERE id=?)", -1, &stmt, NULL) == SQLITE_OK;
  for (size_t i = 0; ok && i < count; i++) {
    sqlite3_bind_int64(stmt, 1, category);
    sqlite3_bind_int64(stmt, 2, ids[i]);
    sqlite3_bind_int64(stmt, 3, category);
    ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) == 1;
    sqlite3_reset(stmt);
  }
  sqlite3_finalize(stmt);
  if (ok && sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
    return 0;
  sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
  return -1;
}

int db_category_preferences(uint32_t id, uint32_t *category, bool *manual,
                            bool *auto_route) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "SELECT category_id, category_manual, auto_category_directory "
      "FROM downloads WHERE id=?", -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  bool found = sqlite3_step(stmt) == SQLITE_ROW;
  if (found) {
    *category = (uint32_t)sqlite3_column_int64(stmt, 0);
    *manual = sqlite3_column_int(stmt, 1) != 0;
    *auto_route = sqlite3_column_int(stmt, 2) != 0;
  }
  sqlite3_finalize(stmt);
  return found ? 0 : -1;
}

int db_finish_auto_destination(uint32_t id, const char *path, uint32_t category,
                               const FileIdentity *identity) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "UPDATE downloads SET dest_path=?, auto_filename=0, auto_category_directory=0, "
      "category_id=CASE WHEN category_manual OR ?=0 THEN category_id ELSE ? END, "
      "windows_file_identity=COALESCE(?,windows_file_identity) WHERE id=?",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 2, category);
  sqlite3_bind_int64(stmt, 3, category);
  if (identity)
    sqlite3_bind_blob(stmt, 4, identity, sizeof(*identity), SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 5, id);
  bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) == 1;
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_queue_post_action_due(uint32_t queue_id, int64_t now_seconds) {
  if (!db_ready() || !queue_id || now_seconds < 5)
    return -1;
  const char *eligible =
      "EXISTS(SELECT 1 FROM downloads d WHERE "
      "COALESCE(d.queue_id,1)=queues.id) AND "
      "NOT EXISTS(SELECT 1 FROM downloads d WHERE "
      "COALESCE(d.queue_id,1)=queues.id AND d.status<>'DONE')";
  char sql[1024];
  int written = snprintf(sql, sizeof(sql),
      "UPDATE queues SET post_action_pending_since="
      "CASE WHEN %s THEN CASE WHEN post_action_pending_since=0 "
      "THEN ? ELSE post_action_pending_since END ELSE 0 END,"
      "post_action_fired=CASE WHEN %s THEN post_action_fired ELSE 0 END "
      "WHERE id=?", eligible, eligible);
  if (written < 0 || (size_t)written >= sizeof(sql))
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, now_seconds);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)queue_id);
  int step = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (step != SQLITE_DONE)
    return -1;

  written = snprintf(sql, sizeof(sql),
      "UPDATE queues SET post_action_fired=1 WHERE id=? AND "
      "post_action_fired=0 AND post_action_pending_since>0 AND "
      "post_action_pending_since<=? AND %s", eligible);
  if (written < 0 || (size_t)written >= sizeof(sql) ||
      sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)queue_id);
  sqlite3_bind_int64(stmt, 2, now_seconds - 5);
  step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE ? changed : -1;
}

void db_close(void) {
  if (g_db) {
    sqlite3_close(g_db);
    g_db = NULL;
  }
}

static int delete_rows_for_id(const char *sql, uint32_t id) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? 0 : -1;
}

static bool delete_download_file(const char *path, uint32_t id) {
  if (file_trash(path))
    return true;
  LOG_WARN("could not trash file for download %u (%s)", id, path);
  return false;
}

int db_delete_download(uint32_t id, int delete_file) {
  if (!db_ready() || id == 0 ||
      sqlite3_exec(g_db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;

  int result = -1;
  char *path = NULL, *companion = NULL;
#ifndef _WIN32
  int media_kind = DOWNLOAD_MEDIA_NONE;
#endif
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
                         "SELECT status, dest_path, media_kind, companion_path FROM downloads WHERE id = ?",
                         -1, &stmt, NULL) != SQLITE_OK)
    goto rollback;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  if (step == SQLITE_DONE) {
    result = 2;
    goto rollback;
  }
  if (step != SQLITE_ROW)
    goto rollback;
  const char *status = (const char *)sqlite3_column_text(stmt, 0);
  const char *stored_path = (const char *)sqlite3_column_text(stmt, 1);
#ifndef _WIN32
  media_kind = sqlite3_column_int(stmt, 2);
#endif
  if ((status && strcmp(status, "ACTIVE") == 0) ||
      (delete_file && (!status || strcmp(status, "DONE") != 0))) {
    result = 1;
    goto rollback;
  }
  if (!stored_path || !(path = sqlite3_mprintf("%s", stored_path)))
    goto rollback;
  const char *stored_companion = (const char *)sqlite3_column_text(stmt, 3);
  companion = sqlite3_mprintf("%s", stored_companion);
  if (!companion) goto rollback;
  sqlite3_finalize(stmt);
  stmt = NULL;

  if (delete_rows_for_id("DELETE FROM chunks WHERE download_id = ?", id) != 0 ||
      delete_rows_for_id("DELETE FROM downloads WHERE id = ?", id) != 0)
    goto rollback;
  /* Keep the record available for retry if the filesystem refuses deletion. */
  if (delete_file && (!delete_download_file(path, id) ||
                      (companion[0] && !delete_download_file(companion, id))))
    goto rollback;
  if (sqlite3_exec(g_db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK)
    goto rollback;
  result = 0;
#ifndef _WIN32
  if (media_kind == DOWNLOAD_MEDIA_HLS) hls_discard_state(path);
  if (media_kind == DOWNLOAD_MEDIA_DASH) dash_discard_state(path);
#endif
  sqlite3_free(companion);
  sqlite3_free(path);
  return result;

rollback:
  if (stmt)
    sqlite3_finalize(stmt);
  sqlite3_exec(g_db, "ROLLBACK;", NULL, NULL, NULL);
  sqlite3_free(companion);
  sqlite3_free(path);
  return result;
}

static void read_queue_row(sqlite3_stmt *stmt, Queue *out) {
  memset(out, 0, sizeof(*out));
  out->id = (uint32_t)sqlite3_column_int64(stmt, 0);
  const char *name = (const char *)sqlite3_column_text(stmt, 1);
  out->priority = sqlite3_column_int(stmt, 2);
  out->max_concurrent = sqlite3_column_int(stmt, 3);
  const char *start = (const char *)sqlite3_column_text(stmt, 4);
  const char *stop = (const char *)sqlite3_column_text(stmt, 5);
  const char *action = (const char *)sqlite3_column_text(stmt, 6);
  const char *arg = (const char *)sqlite3_column_text(stmt, 7);
  out->created_at = sqlite3_column_int64(stmt, 8);
  out->rules.weekdays = sqlite3_column_int(stmt, 9);
  out->rules.keep_awake = sqlite3_column_int(stmt, 10);
  snprintf(out->rules.date, sizeof(out->rules.date), "%s",
           sqlite3_column_text(stmt, 11));
  out->rules.hourly_bytes = sqlite3_column_int64(stmt, 12);
  out->rules.daily_bytes = sqlite3_column_int64(stmt, 13);
  snprintf(out->name, sizeof(out->name), "%s", name ? name : "");
  snprintf(out->schedule_start, sizeof(out->schedule_start), "%s",
           start ? start : "");
  snprintf(out->schedule_stop, sizeof(out->schedule_stop), "%s",
           stop ? stop : "");
  snprintf(out->post_action, sizeof(out->post_action), "%s",
           action ? action : "");
  snprintf(out->post_action_arg, sizeof(out->post_action_arg), "%s",
           arg ? arg : "");
}

int queue_list(Queue **out, size_t *count) {
  if (!db_ready() || !out || !count)
    return -1;
  *out = NULL;
  *count = 0;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM queues", -1,
                         &stmt, NULL) != SQLITE_OK)
    return -1;
  int step = sqlite3_step(stmt);
  int64_t total = step == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
  sqlite3_finalize(stmt);
  if (total < 0 || (uint64_t)total > SIZE_MAX / sizeof(Queue))
    return -1;
  Queue *rows = calloc((size_t)total ? (size_t)total : 1, sizeof(Queue));
  if (!rows)
    return -1;
  const char *sql =
      "SELECT id,name,priority,max_concurrent,schedule_start,"
      "schedule_stop,post_action,post_action_arg,created_at,"
      "weekdays,keep_awake,schedule_date,hourly_bytes,daily_bytes "
      "FROM queues ORDER BY priority DESC,created_at ASC,id ASC";
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    free(rows);
    return -1;
  }
  size_t n = 0;
  while ((step = sqlite3_step(stmt)) == SQLITE_ROW && n < (size_t)total)
    read_queue_row(stmt, &rows[n++]);
  sqlite3_finalize(stmt);
  if (step != SQLITE_DONE) {
    free(rows);
    return -1;
  }
  *out = rows;
  *count = n;
  return 0;
}

int queue_get(uint32_t id, Queue *out) {
  if (!db_ready() || !id || !out)
    return -1;
  const char *sql =
      "SELECT id,name,priority,max_concurrent,schedule_start,"
      "schedule_stop,post_action,post_action_arg,created_at,"
      "weekdays,keep_awake,schedule_date,hourly_bytes,daily_bytes "
      "FROM queues WHERE id=?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  if (step == SQLITE_ROW)
    read_queue_row(stmt, out);
  sqlite3_finalize(stmt);
  return step == SQLITE_ROW ? 0 : -1;
}

static int schedule_minutes(const char *value) {
  if (strlen(value) != 5 || value[2] != ':' || value[0] < '0' ||
      value[0] > '9' || value[1] < '0' || value[1] > '9' ||
      value[3] < '0' || value[3] > '9' || value[4] < '0' ||
      value[4] > '9')
    return -1;
  int hour = (value[0] - '0') * 10 + (value[1] - '0');
  int minute = (value[3] - '0') * 10 + (value[4] - '0');
  return hour < 24 && minute < 60 ? hour * 60 + minute : -1;
}

static bool valid_queue_date(const char date[11]) {
  if (!date[0])
    return true;
  if (strnlen(date, 11) != 10 || date[4] != '-' || date[7] != '-')
    return false;
  for (int i = 0; i < 10; i++)
    if (i != 4 && i != 7 && (date[i] < '0' || date[i] > '9'))
      return false;
  int y = atoi(date), m = atoi(date + 5), d = atoi(date + 8);
  const int days[] = {31, 28 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)),
                      31, 30,
                      31, 30,
                      31, 31,
                      30, 31,
                      30, 31};
  return y > 0 && m >= 1 && m <= 12 && d >= 1 && d <= days[m - 1];
}

static bool queue_fields_valid(const Queue *q) {
  if (!q || !memchr(q->schedule_start, 0, sizeof(q->schedule_start)) ||
      !memchr(q->schedule_stop, 0, sizeof(q->schedule_stop)) ||
      !memchr(q->post_action, 0, sizeof(q->post_action)) ||
      !memchr(q->post_action_arg, 0, sizeof(q->post_action_arg)))
    return false;
  bool always = !q->schedule_start[0] && !q->schedule_stop[0];
  int start = always ? 0 : schedule_minutes(q->schedule_start);
  int stop = always ? 0 : schedule_minutes(q->schedule_stop);
  const char *action = q->post_action[0] ? q->post_action : "none";
  bool action_valid = strcmp(action, "none") == 0 ||
                      strcmp(action, "shutdown") == 0 ||
                      strcmp(action, "sleep") == 0 ||
                      (strcmp(action, "command") == 0 &&
                       q->post_action_arg[0]);
  return q && memchr(q->name, '\0', sizeof(q->name)) && q->name[0] &&
         (always || (start >= 0 && stop >= 0 && start != stop)) &&
         memchr(q->post_action, '\0', sizeof(q->post_action)) &&
         memchr(q->post_action_arg, '\0', sizeof(q->post_action_arg)) &&
         action_valid && valid_queue_date(q->rules.date) &&
         q->rules.weekdays <= 127 && q->rules.keep_awake <= 1 &&
         q->rules.hourly_bytes >= 0 && q->rules.daily_bytes >= 0 &&
         q->max_concurrent >= 0 && q->max_concurrent <= 64;
}

static void bind_queue_fields(sqlite3_stmt *stmt, const Queue *q) {
  sqlite3_bind_text(stmt, 1, q->name, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, q->priority);
  sqlite3_bind_int(stmt, 3, q->max_concurrent);
  sqlite3_bind_text(stmt, 4, q->schedule_start, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 5, q->schedule_stop, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 6, q->post_action[0] ? q->post_action : "none", -1,
                    SQLITE_STATIC);
  sqlite3_bind_text(stmt, 7, q->post_action_arg, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 8, q->rules.weekdays);
  sqlite3_bind_int(stmt, 9, q->rules.keep_awake);
  sqlite3_bind_text(stmt, 10, q->rules.date, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 11, q->rules.hourly_bytes);
  sqlite3_bind_int64(stmt, 12, q->rules.daily_bytes);
}

int queue_create(const Queue *q, uint32_t *out_id) {
  if (!db_ready() || !queue_fields_valid(q) || !out_id)
    return -1;
  *out_id = 0;
  const char *sql = "INSERT INTO queues(name,priority,max_concurrent,"
                    "schedule_start,schedule_stop,post_action,"
                    "post_action_arg,weekdays,keep_awake,schedule_date,hourly_"
                    "bytes,daily_bytes,"
                    "created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bind_queue_fields(stmt, q);
  sqlite3_bind_int64(stmt, 13, (sqlite3_int64)time(NULL));
  int step = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (step != SQLITE_DONE)
    return -1;
  *out_id = (uint32_t)sqlite3_last_insert_rowid(g_db);
  return *out_id ? 0 : -1;
}

int queue_update(const Queue *q) {
  if (!db_ready() || !queue_fields_valid(q) || !q->id)
    return -1;
  const char *sql = "UPDATE queues SET name=?,priority=?,max_concurrent=?,"
                    "schedule_start=?,schedule_stop=?,post_action=?,"
                    "post_action_arg=?,weekdays=?,keep_awake=?,schedule_date=?,"
                    "hourly_bytes=?,daily_bytes=? WHERE id=?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bind_queue_fields(stmt, q);
  sqlite3_bind_int64(stmt, 13, (sqlite3_int64)q->id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_record_queue_usage(uint32_t id, int64_t now, uint64_t bytes) {
  sqlite3_stmt *stmt = NULL;
  const char *sql =
      "INSERT INTO queue_usage(queue_id,minute,bytes) VALUES(?,?,?) "
      "ON CONFLICT(queue_id,minute) DO UPDATE SET bytes=bytes+excluded.bytes";
  if (!db_ready() ||
      sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_bind_int64(stmt, 2, now / 60);
  sqlite3_bind_int64(stmt, 3, (int64_t)bytes);
  int result = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return result == SQLITE_DONE ? 0 : -1;
}

bool db_queue_quota_available(const Queue *q, int64_t now) {
  if (!q->rules.hourly_bytes && !q->rules.daily_bytes)
    return true;
  sqlite3_stmt *stmt = NULL;
  const char *sql =
      "SELECT SUM(CASE WHEN minute>?2-60 THEN bytes ELSE 0 END),SUM(bytes) "
      "FROM queue_usage WHERE queue_id=?1 AND minute>?2-1440 AND minute<=?2";
  if (!db_ready() ||
      sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return false;
  sqlite3_bind_int64(stmt, 1, q->id);
  sqlite3_bind_int64(stmt, 2, now / 60);
  bool available = sqlite3_step(stmt) == SQLITE_ROW &&
                   (!q->rules.hourly_bytes ||
                    sqlite3_column_int64(stmt, 0) < q->rules.hourly_bytes) &&
                   (!q->rules.daily_bytes ||
                    sqlite3_column_int64(stmt, 1) < q->rules.daily_bytes);
  sqlite3_finalize(stmt);
  return available;
}

void db_prune_queue_usage(int64_t now) {
  sqlite3_stmt *stmt = NULL;
  if (db_ready() &&
      sqlite3_prepare_v2(g_db, "DELETE FROM queue_usage WHERE minute<=?", -1,
                         &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(stmt, 1, now / 60 - 1440);
    sqlite3_step(stmt);
  }
  sqlite3_finalize(stmt);
}

int queue_delete(uint32_t id) {
  if (!db_ready() || id <= 1)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "DELETE FROM queues WHERE id=?", -1,
                         &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int queue_reorder(uint32_t id, int new_priority) {
  if (!db_ready() || !id)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "UPDATE queues SET priority=? WHERE id=?",
                         -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int(stmt, 1, new_priority);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_set_speed_limit(uint32_t id, uint64_t cap) {
  if (!db_ready() || !id)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
          "UPDATE downloads SET speed_limit_bps=? WHERE id=?", -1,
          &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)cap);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_set_schedule_paused(uint32_t id, bool paused) {
  if (!db_ready() || !id)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
          "UPDATE downloads SET schedule_paused=? WHERE id=?", -1,
          &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int(stmt, 1, paused ? 1 : 0);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_resume_media_session(uint32_t id) {
  const char *sql = "UPDATE downloads SET status='QUEUED',schedule_paused=0,"
                    "requires_browser_context=1,last_error='' WHERE id=?";
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) == 1;
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_resume_scheduled_download(uint32_t id) {
  if (!db_ready() || !id)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
          "UPDATE downloads SET schedule_paused=0,status='QUEUED' "
          "WHERE id=? AND schedule_paused=1 AND status='PAUSED'", -1,
          &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int step = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return step == SQLITE_DONE && changed == 1 ? 0 : -1;
}

/* Download persistence */

static int insert_download(uint32_t id, const char *url,
                           const char *dest_path, const RequestOptions *opts,
                           bool reserved, bool auto_filename,
                           const void *identity, int identity_size) {
  if (!db_ready() || !url || !dest_path)
    return -1;

  Category category = {0};
  if (!category_resolve(path_last_component(dest_path),
                        opts ? opts->category_mime : NULL,
                        opts ? opts->category_id : 0, &category))
    return -1;

  const char *sql =
      "INSERT OR REPLACE INTO downloads "
      "(id, url, dest_path, status, created_at, cookie, referrer, "
      "extra_headers, expected_sha256, speed_limit_bps, reserved_file, "
      "auto_filename, auth_user, auth_password, queue_id, category_id, "
      "requires_browser_context, media_kind, site_grab, site_format_id, "
      "site_format_has_audio, site_grab_public, windows_file_identity, strict_stream, stream_layout, "
      "category_manual, auto_category_directory, negotiated_auth) "
      "VALUES (?, ?, ?, 'QUEUED', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, (int)id);
  sqlite3_bind_text(stmt, 2, url, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, dest_path, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)time(NULL));
  bool ephemeral = opts && opts->browser_context;
  sqlite3_bind_text(stmt, 5, opts && !ephemeral ? opts->cookie : "", -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 6, opts && !ephemeral ? opts->referrer : "", -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 7, opts && !ephemeral ? opts->extra_headers : "", -1,
                    SQLITE_STATIC);
  sqlite3_bind_text(stmt, 8, opts ? opts->expected_sha256 : "", -1,
                    SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 9,
                     (sqlite3_int64)(opts ? opts->speed_limit_bps : 0));
  sqlite3_bind_int(stmt, 10, reserved ? 1 : 0);
  sqlite3_bind_int(stmt, 11, auto_filename ? 1 : 0);
  sqlite3_bind_text(stmt, 12, opts ? opts->auth_user : "", -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 13, opts ? opts->auth_password : "", -1,
                    SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 14,
                     opts && opts->queue_id ? (sqlite3_int64)opts->queue_id : 1);
  sqlite3_bind_int64(stmt, 15, (sqlite3_int64)category.id);
  sqlite3_bind_int(stmt, 16, ephemeral ? 1 : 0);
  sqlite3_bind_int(stmt, 17, opts ? (int)opts->media_kind : 0);
  sqlite3_bind_int(stmt, 18, opts && opts->site_grab ? 1 : 0);
  sqlite3_bind_text(stmt, 19, opts ? opts->site_format_id : "", -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 20, opts && opts->site_format_has_audio ? 1 : 0);
  sqlite3_bind_int(stmt, 21, opts && opts->site_grab_public ? 1 : 0);
  sqlite3_bind_blob(stmt, 22, identity, identity_size, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 23, opts && opts->strict_stream);
  sqlite3_bind_text(stmt, 24, opts && opts->strict_stream ? opts->stream_layout : "", -1, SQLITE_STATIC);

  sqlite3_bind_int(stmt, 25, opts && opts->category_id != 0);
  sqlite3_bind_int(stmt, 26, opts && opts->auto_category_directory);
  sqlite3_bind_int(stmt, 27, opts && opts->negotiated_auth);

  bool mirrors = opts && opts->initial_mirror_count;
  sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
  if (mirrors) {
    sqlite3_mutex_enter(mutex);
    if (sqlite3_exec(g_db, "SAVEPOINT add_mirrors", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_finalize(stmt);
      sqlite3_mutex_leave(mutex);
      return -1;
    }
  }
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (mirrors) {
    for (unsigned i = 0; rc == SQLITE_DONE && i < opts->initial_mirror_count; ++i)
      if (db_add_mirror(id, opts->initial_mirrors[i]) != 0)
        rc = SQLITE_ERROR;
    if (rc != SQLITE_DONE ||
        sqlite3_exec(g_db, "RELEASE add_mirrors", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_exec(g_db, "ROLLBACK TO add_mirrors; RELEASE add_mirrors", NULL, NULL, NULL);
      rc = SQLITE_ERROR;
    }
    sqlite3_mutex_leave(mutex);
  }
  if (rc != SQLITE_DONE) {
    LOG_ERROR("insert failed for id=%u: %s", id, sqlite3_errmsg(g_db));
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_insert_download(uint32_t id, const char *url, const char *dest_path,
                       const RequestOptions *opts) {
  return insert_download(id, url, dest_path, opts, false, false, NULL, 0);
}

int db_insert_reserved_download(uint32_t id, const char *url,
                                const char *dest_path,
                                const RequestOptions *opts) {
  return insert_download(id, url, dest_path, opts, true, false, NULL, 0);
}

int db_insert_reserved_download_auto(uint32_t id, const char *url,
                                     const char *dest_path,
                                     const RequestOptions *opts) {
  return insert_download(id, url, dest_path, opts, true, true, NULL, 0);
}

#ifdef _WIN32
/* Windows x64 and ARM64 store the NTFS volume ID in little-endian order,
 * followed by the 16 identifier bytes. This BLOB stays local to SQLite. */
_Static_assert(sizeof(FileIdentity) == 24 && offsetof(FileIdentity, id) == 8,
               "unexpected Windows file identity layout");

int db_insert_owned_download(uint32_t id, const char *url, const char *path,
                             const RequestOptions *opts, bool auto_filename,
                             const FileIdentity *identity) {
  return insert_download(id, url, path, opts, true, auto_filename,
                         identity, sizeof(*identity));
}

int db_set_owned_output(uint32_t id, const char *path,
                        const FileIdentity *identity) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || !path || !identity ||
      sqlite3_prepare_v2(g_db,
          "UPDATE downloads SET dest_path=?, auto_filename=0, reserved_file=1, "
          "windows_file_identity=? WHERE id=?", -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
  sqlite3_bind_blob(stmt, 2, identity, sizeof(*identity), SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)id);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? 0 : -1;
}

static bool read_media_text(sqlite3_stmt *stmt, int column, char *out, size_t capacity) {
  const char *text = (const char *)sqlite3_column_text(stmt, column);
  int bytes = sqlite3_column_bytes(stmt, column);
  if (!text || bytes < 0 || (size_t)bytes >= capacity ||
      memchr(text, 0, (size_t)bytes))
    return false;
  memcpy(out, text, (size_t)bytes + 1);
  return true;
}

static bool read_media_identity(sqlite3_stmt *stmt, int column,
                                FileIdentity *out, bool *present) {
  *present = sqlite3_column_type(stmt, column) != SQLITE_NULL;
  if (!*present)
    return true;
  const void *bytes = sqlite3_column_blob(stmt, column);
  if (!bytes || sqlite3_column_bytes(stmt, column) != sizeof(*out))
    return false;
  memcpy(out, bytes, sizeof(*out));
  return true;
}

static bool read_owned_media(sqlite3_stmt *stmt, int first, DbOwnedMedia *out) {
  sqlite3_int64 length = sqlite3_column_int64(stmt, first + 4);
  if (length < 0 ||
      !read_media_text(stmt, first, out->path, sizeof(out->path)) ||
      !read_media_text(stmt, first + 1, out->companion, sizeof(out->companion)) ||
      !read_media_identity(stmt, first + 2, &out->primary_identity, &out->has_primary_identity) ||
      !read_media_identity(stmt, first + 3, &out->companion_identity, &out->has_companion_identity))
    return false;
  out->size = (uint64_t)length;
  return true;
}

int db_get_owned_media(uint32_t id, DbOwnedMedia *out) {
  sqlite3_stmt *stmt = NULL;
  if (!out || !db_ready() || sqlite3_prepare_v2(g_db,
      "SELECT dest_path,companion_path,windows_file_identity,windows_companion_identity,total_size"
      " FROM downloads WHERE id=?", -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  *out = (DbOwnedMedia){0};
  bool ok = sqlite3_step(stmt) == SQLITE_ROW && read_owned_media(stmt, 0, out);
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

static bool valid_owned_media(const DbOwnedMedia *output) {
  return output && output->path[0] && output->has_primary_identity &&
      memchr(output->path, 0, sizeof(output->path)) &&
      memchr(output->companion, 0, sizeof(output->companion)) &&
      output->has_companion_identity == (output->companion[0] != 0) &&
      output->size > 0 && output->size <= INT64_MAX;
}

static bool bind_owned_media(sqlite3_stmt *stmt, int first, const DbOwnedMedia *out) {
  return sqlite3_bind_text(stmt, first, out->path, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, first + 1, out->companion, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_blob(stmt, first + 2, &out->primary_identity,
                        sizeof(out->primary_identity), SQLITE_STATIC) == SQLITE_OK &&
      (out->has_companion_identity
          ? sqlite3_bind_blob(stmt, first + 3, &out->companion_identity,
                               sizeof(out->companion_identity), SQLITE_STATIC)
          : sqlite3_bind_null(stmt, first + 3)) == SQLITE_OK &&
      sqlite3_bind_int64(stmt, first + 4, (sqlite3_int64)out->size) == SQLITE_OK;
}

static bool change_one_media_row(sqlite3_stmt *stmt) {
  /* Other workers share this connection. Keep step and changes together. */
  sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
  sqlite3_mutex_enter(mutex);
  bool changed = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) == 1;
  sqlite3_mutex_leave(mutex);
  return changed;
}

int db_save_media_publication(uint32_t id, const DbMediaPublication *p) {
  sqlite3_stmt *stmt = NULL;
  if (!p || !p->reservation[0] || !p->primary_name[0] ||
      !memchr(p->reservation, 0, sizeof(p->reservation)) ||
      !memchr(p->primary_name, 0, sizeof(p->primary_name)) ||
      !memchr(p->companion_name, 0, sizeof(p->companion_name)) ||
      !valid_owned_media(&p->output) ||
      p->output.has_companion_identity != (p->companion_name[0] != 0) ||
      !db_ready() || sqlite3_prepare_v2(g_db,
      "INSERT INTO windows_media_publications"
      " (download_id,reservation,reservation_id,primary_name,companion_name,"
      " primary_path,companion_path,primary_id,companion_id,total_size)"
      " SELECT ?1,?2,?3,?4,?5,?6,?7,?8,?9,?10 FROM downloads"
      " WHERE id=?1 AND dest_path=?2 AND windows_file_identity=?3"
      " AND status!='DONE' AND status!='CANCELED'"
      " ON CONFLICT(download_id) DO UPDATE SET"
      " primary_path=excluded.primary_path,companion_path=excluded.companion_path"
      " WHERE reservation_id=excluded.reservation_id AND reservation=excluded.reservation"
      " AND primary_name=excluded.primary_name AND companion_name=excluded.companion_name"
      " AND primary_id=excluded.primary_id AND companion_id IS excluded.companion_id"
      " AND total_size=excluded.total_size",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 2, p->reservation, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_blob(stmt, 3, &p->reservation_identity,
                        sizeof(p->reservation_identity), SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 4, p->primary_name, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 5, p->companion_name, -1, SQLITE_STATIC) == SQLITE_OK &&
      bind_owned_media(stmt, 6, &p->output) &&
      change_one_media_row(stmt);
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_load_media_publication(uint32_t id, DbMediaPublication *p) {
  sqlite3_stmt *stmt = NULL;
  if (!p || !db_ready() || sqlite3_prepare_v2(g_db,
      "SELECT reservation,reservation_id,primary_name,companion_name,"
      " primary_path,companion_path,primary_id,companion_id,total_size,scan_error"
      " FROM windows_media_publications WHERE download_id=?", -1, &stmt,
      NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  *p = (DbMediaPublication){0};
  int result = sqlite3_step(stmt);
  bool present;
  bool ok = result == SQLITE_ROW &&
      read_media_text(stmt, 0, p->reservation, sizeof(p->reservation)) &&
      read_media_identity(stmt, 1, &p->reservation_identity, &present) && present &&
      read_media_text(stmt, 2, p->primary_name, sizeof(p->primary_name)) &&
      read_media_text(stmt, 3, p->companion_name, sizeof(p->companion_name)) &&
      read_owned_media(stmt, 4, &p->output) && valid_owned_media(&p->output) &&
      read_media_text(stmt, 9, p->output.scan_error, sizeof(p->output.scan_error));
  sqlite3_finalize(stmt);
  return result == SQLITE_DONE ? 0 : ok ? 1 : -1;
}

int db_delete_media_publication(uint32_t id) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
      "DELETE FROM windows_media_publications WHERE download_id=?",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  int result = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return result == SQLITE_DONE ? 0 : -1;
}

int db_complete_media_outputs_owned(uint32_t id, const DbOwnedMedia *out) {
  sqlite3_stmt *stmt = NULL;
  if (!valid_owned_media(out) || !db_ready() || sqlite3_prepare_v2(g_db,
      "UPDATE downloads SET dest_path=?1,companion_path=?2,windows_file_identity=?3,"
      " windows_companion_identity=?4,total_size=?5,auto_filename=0,reserved_file=1"
      " WHERE id=?6 AND status!='DONE' AND status!='CANCELED'"
      " AND EXISTS(SELECT 1 FROM windows_media_publications p WHERE p.download_id=?6"
      " AND p.reservation=downloads.dest_path AND p.reservation_id=downloads.windows_file_identity"
      " AND p.primary_path=?1 AND p.companion_path=?2 AND p.primary_id=?3"
      " AND p.companion_id IS ?4 AND p.total_size=?5)",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = bind_owned_media(stmt, 1, out) && sqlite3_bind_int64(stmt, 6, id) == SQLITE_OK &&
      change_one_media_row(stmt);
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_record_media_scan_failure(uint32_t id, const char *error) {
  sqlite3_stmt *stmt = NULL;
  if (!error || !*error || strlen(error) >= sizeof(((DbOwnedMedia *)0)->scan_error) ||
      !db_ready() || sqlite3_prepare_v2(g_db,
      "UPDATE windows_media_publications SET scan_error=?1 WHERE download_id=?2"
      " AND primary_id=(SELECT windows_file_identity FROM downloads WHERE id=?2)",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_text(stmt, 1, error, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}
#endif

int db_complete_media_outputs(uint32_t id, const char *path, const char *companion, uint64_t size) {
  if (!db_ready() || !path || !companion || strlen(path) >= 1024 || strlen(companion) >= 1024 || size > INT64_MAX) return -1;
  /* Publication is not completion: the scheduler marks DONE after scanning. */
  const char *sql = "UPDATE downloads SET dest_path=?, companion_path=?, total_size=?, auto_filename=0 WHERE id=?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, companion, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)size);
  sqlite3_bind_int64(stmt, 4, (sqlite3_int64)id);
  int result = sqlite3_step(stmt), changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return result == SQLITE_DONE && changed == 1 ? 0 : -1;
}
int db_get_companion_path(uint32_t id, char *out, size_t out_size) {
  if (!db_ready() || !out || out_size == 0)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, "SELECT companion_path FROM downloads WHERE id=?",
                         -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
  int rc = sqlite3_step(stmt);
  const unsigned char *value = rc == SQLITE_ROW ? sqlite3_column_text(stmt, 0) : NULL;
  size_t len = value ? strlen((const char *)value) : 0;
  if (rc != SQLITE_ROW || len >= out_size) {
    sqlite3_finalize(stmt);
    return -1;
  }
  memcpy(out, value, len + 1);
  sqlite3_finalize(stmt);
  return 0;
}
int db_update_output_paths(uint32_t id, const char *path, const char *companion) {
  if (!db_ready() || !path || !companion || strlen(path) >= 1024 ||
      strlen(companion) >= 1024)
    return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
      "UPDATE downloads SET dest_path=?, companion_path=? WHERE id=?",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, companion, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)id);
  int rc = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE && changed == 1 ? 0 : -1;
}
int db_update_site_error(uint32_t id, const char *redacted_error) {
 if (!db_ready() || !redacted_error || strlen(redacted_error)>=256) return -1;
 sqlite3_stmt *stmt=NULL;
 if(sqlite3_prepare_v2(g_db,"UPDATE downloads SET last_error=? WHERE id=?",-1,&stmt,NULL)!=SQLITE_OK)return -1;
 sqlite3_bind_text(stmt,1,redacted_error,-1,SQLITE_STATIC);
 sqlite3_bind_int64(stmt,2,(sqlite3_int64)id);
 int rc=sqlite3_step(stmt),changed=sqlite3_changes(g_db);sqlite3_finalize(stmt);
 return rc==SQLITE_DONE&&changed==1?0:-1;
}
int db_update_media_output(uint32_t id, const char *path, uint64_t size) {
  return db_complete_media_outputs(id, path, "", size);
}

int db_update_resolved_destination(uint32_t id, const char *dest_path) {
  if (!db_ready() || !dest_path)
    return -1;
  const char *sql = "UPDATE downloads SET dest_path = ?, auto_filename = 0 "
                    "WHERE id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, dest_path, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, (int)id);
  int rc = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE && changed == 1 ? 0 : -1;
}

bool db_destination_exists(const char *dest_path) {
  if (!db_ready() || !dest_path)
    return false;

  const char *sql = "SELECT 1 FROM downloads WHERE dest_path = ? "
#ifdef _WIN32
                    "COLLATE NOCASE "
#endif
                    "AND http_output != 0 AND status NOT IN ('DONE','CANCELED') LIMIT 1";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, dest_path, -1, SQLITE_STATIC);
  bool exists = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return exists;
}

int db_set_http_output(uint32_t id, int state) {
  sqlite3_stmt *stmt = NULL;
  const char *sql = state == HTTP_OUTPUT_DIRECT
      ? "UPDATE downloads SET http_output=?1, reserved_file=0, "
        "posix_file_identity=NULL, windows_file_identity=NULL WHERE id=?2"
      : "UPDATE downloads SET http_output=?1 WHERE id=?2";
  if (!db_ready() || sqlite3_prepare_v2(g_db, sql,
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_int(stmt, 1, state) == SQLITE_OK &&
            sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_update_status(uint32_t id, const char *status) {
  if (!db_ready() || !status)
    return -1;
  const char *sql = "UPDATE downloads SET status = ? WHERE id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, (int)id);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("update failed for id=%u (%s)", id, status);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

#ifndef _WIN32
_Static_assert(sizeof(FileIdentity) == 16, "unexpected POSIX file identity layout");

int db_set_posix_output(uint32_t id, const FileIdentity *identity) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
        "UPDATE downloads SET reserved_file=1,posix_file_identity=?1 WHERE id=?2",
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_blob(stmt, 1, identity, sizeof(*identity), SQLITE_STATIC) == SQLITE_OK &&
            sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_get_posix_output(uint32_t id, FileIdentity *identity) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
        "SELECT posix_file_identity FROM downloads WHERE id=?",
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  int result = -1;
  if (sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK) {
    int step = sqlite3_step(stmt);
    if (step == SQLITE_DONE ||
        (step == SQLITE_ROW && sqlite3_column_type(stmt, 0) == SQLITE_NULL)) {
      result = 0;
    } else if (step == SQLITE_ROW && sqlite3_column_bytes(stmt, 0) == sizeof(*identity)) {
      const void *value = sqlite3_column_blob(stmt, 0);
      if (value) {
        memcpy(identity, value, sizeof(*identity));
        result = 1;
      }
    }
  }
  sqlite3_finalize(stmt);
  return result;
}
#endif

int db_update_total_size(uint32_t id, uint64_t total_size) {
  if (!db_ready() || total_size > INT64_MAX)
    return -1;
  const char *sql = "UPDATE downloads SET total_size = ? WHERE id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)total_size);
  sqlite3_bind_int(stmt, 2, (int)id);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("update failed for id=%u", id);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

/* Keep the staged file identity. An explicit restart drops its interval map;
 * prepare_http_output truncates only after reopening the owned file. */
int db_replace_address(uint32_t id, const char *url, uint64_t size, const char *etag,
                       const char *modified, const RequestOptions *options, bool restart) {
  if (!db_ready() || size > INT64_MAX || !options)
    return -1;
  sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
  sqlite3_mutex_enter(mutex);
  bool begun = sqlite3_get_autocommit(g_db) &&
      sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
  sqlite3_stmt *stmt = NULL;
  /* An empty fingerprint makes the resume engine bind its ranges to url. */
  const char *sql = "UPDATE downloads SET url=?,total_size=?,etag=?,last_modified=?,"
      "verified_address=1,http_resume_fingerprint='',cookie=?,referrer=?,extra_headers=?,requires_browser_context=?,"
      "source_page=CASE WHEN ?6<>'' THEN ?6 WHEN source_page='' THEN COALESCE(referrer,'') ELSE source_page END,"
      "auth_user='',auth_password='',negotiated_auth=0,status='QUEUED',schedule_paused=0,last_error='' "
      "WHERE id=?9 AND status IN ('PAUSED','ERROR')";
  bool ephemeral = options->browser_context;
  bool ok = begun && sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 1, url, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_int64(stmt, 2, (sqlite3_int64)size) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 3, etag, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 4, modified, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 5, ephemeral ? "" : options->cookie, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 6, ephemeral ? "" : options->referrer, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_text(stmt, 7, ephemeral ? "" : options->extra_headers, -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_int(stmt, 8, ephemeral) == SQLITE_OK &&
      sqlite3_bind_int64(stmt, 9, id) == SQLITE_OK &&
      sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) == 1;
  sqlite3_finalize(stmt);
  if (ok && restart)
    ok = db_delete_chunks(id) == 0;
  if (ok)
    ok = sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
  if (begun && !ok)
    sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
  sqlite3_mutex_leave(mutex);
  return ok ? 0 : -1;
}

int db_refresh_download(uint32_t id, const char *url, uint64_t total_size,
                         const char *etag, const char *last_modified) {
  if (!db_ready() || !url || !etag || !last_modified || total_size > INT64_MAX)
    return -1;
  const char *sql = "UPDATE downloads SET url=?, total_size=?, etag=?, "
                    "last_modified=?, http_strong_date=0 WHERE id=? AND status<>'ACTIVE'";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, url, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)total_size);
  sqlite3_bind_text(stmt, 3, etag, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 4, last_modified, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 5, id);
  int rc = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_update_http_validators(uint32_t id, const char *etag,
                              const char *last_modified, bool strong_last_modified) {
  if (!db_ready() || !etag || !last_modified)
    return -1;
  const char *sql = "UPDATE downloads SET etag = ?, last_modified = ?, http_strong_date = ? "
                    "WHERE id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, etag, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, last_modified, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 3, strong_last_modified);
  sqlite3_bind_int64(stmt, 4, id);
  int rc = sqlite3_step(stmt);
  int changed = sqlite3_changes(g_db);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE && changed == 1 ? 0 : -1;
}

int db_update_validators(uint32_t id, const char *etag, const char *last_modified) {
  return db_update_http_validators(id, etag, last_modified, false);
}

bool db_http_has_strong_date(uint32_t id) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
        "SELECT http_strong_date FROM downloads WHERE id=?", -1, &stmt, NULL) != SQLITE_OK)
    return false;
  bool strong = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
                sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1;
  sqlite3_finalize(stmt);
  return strong;
}

/* Chunk persistence */

int db_insert_chunk(uint32_t download_id, uint64_t range_start,
                    uint64_t range_end) {
  if (!db_ready() || range_start > range_end || range_end > INT64_MAX)
    return -1;
  const char *sql =
      "INSERT INTO chunks (download_id, range_start, range_end, bytes_done) "
      "VALUES (?, ?, ?, 0)";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, (int)download_id);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)range_start);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)range_end);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("insert failed for download_id=%u", download_id);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_update_chunk_progress(uint32_t download_id, uint64_t range_start,
                             uint64_t bytes_done) {
  if (!db_ready() || range_start > INT64_MAX || bytes_done > INT64_MAX)
    return -1;
  const char *sql = "UPDATE chunks SET bytes_done = ? "
                    "WHERE download_id = ? AND range_start = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)bytes_done);
  sqlite3_bind_int(stmt, 2, (int)download_id);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)range_start);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("update failed for download_id=%u", download_id);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_update_chunk_range(uint32_t download_id, uint64_t range_start,
                          uint64_t new_range_end) {
  if (!db_ready() || range_start > new_range_end || new_range_end > INT64_MAX)
    return -1;
  const char *sql = "UPDATE chunks SET range_end = ? "
                    "WHERE download_id = ? AND range_start = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)new_range_end);
  sqlite3_bind_int(stmt, 2, (int)download_id);
  sqlite3_bind_int64(stmt, 3, (sqlite3_int64)range_start);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("update failed for download_id=%u", download_id);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_delete_chunks(uint32_t download_id) {
  if (!db_ready())
    return -1;
  const char *sql = "DELETE FROM chunks WHERE download_id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, (int)download_id);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    LOG_WARN("delete failed for download_id=%u", download_id);
  }
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_save_intervals(uint32_t id, const ByteInterval *intervals, size_t count,
                      const char *fingerprint) {
  if (!db_ready())
    return -1;
  for (size_t i = 0; i < count; i++)
    if (intervals[i].start >= intervals[i].end || intervals[i].end > INT64_MAX)
      return -1;

  sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
  sqlite3_mutex_enter(mutex);
  bool begun = sqlite3_get_autocommit(g_db) &&
      sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
  bool ok = begun && db_delete_chunks(id) == 0;
  sqlite3_stmt *stmt = NULL;
  if (ok && count)
    ok = sqlite3_prepare_v2(g_db, "INSERT INTO chunks "
        "(download_id,range_start,range_end,bytes_done) VALUES (?1,?2,?3,?4)",
        -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK;
  for (size_t i = 0; ok && i < count; i++) {
    ByteInterval interval = intervals[i];
    ok = sqlite3_bind_int64(stmt, 2, (sqlite3_int64)interval.start) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)(interval.end - 1)) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)(interval.end - interval.start)) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK;
  }
  sqlite3_finalize(stmt);
  if (ok && fingerprint) {
    stmt = NULL;
    ok = strlen(fingerprint) == DB_HTTP_FINGERPRINT_SIZE - 1 &&
        sqlite3_prepare_v2(g_db, "UPDATE downloads SET http_resume_fingerprint=?1 "
            "WHERE id=?2", -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 1, fingerprint, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (ok)
    ok = sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
  if (begun && !ok)
    sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
  sqlite3_mutex_leave(mutex);
  return ok ? 0 : -1;
}

int db_load_http_fingerprint(uint32_t id, char out[DB_HTTP_FINGERPRINT_SIZE]) {
  sqlite3_stmt *stmt = NULL;
  out[0] = '\0';
  if (!db_ready() ||
      sqlite3_prepare_v2(g_db, "SELECT http_resume_fingerprint FROM downloads WHERE id=?",
                         -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  bool ok = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW;
  if (ok) {
    const unsigned char *value = sqlite3_column_text(stmt, 0);
    int size = sqlite3_column_bytes(stmt, 0);
    ok = value && (size == 0 || size == DB_HTTP_FINGERPRINT_SIZE - 1);
    if (ok)
      memcpy(out, value, (size_t)size + 1);
  }
  sqlite3_finalize(stmt);
  return ok ? 0 : -1;
}

int db_load_intervals(uint32_t id, uint64_t total, uint64_t on_disk,
                      ByteInterval **out, size_t *count) {
  *out = NULL;
  *count = 0;
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() ||
      sqlite3_prepare_v2(g_db, "SELECT range_start, range_end, bytes_done "
          "FROM chunks WHERE download_id=? ORDER BY range_start",
          -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  if (sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK) {
    sqlite3_finalize(stmt);
    return -1;
  }
  ByteInterval *intervals = NULL;
  size_t length = 0, capacity = 0;
  int step, result = 0;
  while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
    uint64_t start = (uint64_t)sqlite3_column_int64(stmt, 0);
    uint64_t end = (uint64_t)sqlite3_column_int64(stmt, 1);
    uint64_t done = (uint64_t)sqlite3_column_int64(stmt, 2);
    /* Old code also recorded an empty placeholder for unknown lengths. */
    if (!done)
      continue;
    if (end >= total || start > end || done > end - start + 1 ||
        start + done > on_disk) {
      result = 1;
      break;
    }
    uint64_t committed = start + done;
    if (length && start <= intervals[length - 1].end) {
      if (committed > intervals[length - 1].end)
        intervals[length - 1].end = committed;
      continue;
    }
    if (length == capacity) {
      size_t next = capacity ? capacity * 2 : 8;
      ByteInterval *grown = next > capacity && next <= SIZE_MAX / sizeof(*grown)
                                ? realloc(intervals, next * sizeof(*grown)) : NULL;
      if (!grown) {
        result = -1;
        break;
      }
      intervals = grown;
      capacity = next;
    }
    intervals[length++] = (ByteInterval){start, committed};
  }
  sqlite3_finalize(stmt);
  if (result == 0 && step != SQLITE_DONE)
    result = -1;
  if (result) {
    free(intervals);
    return result;
  }
  *out = intervals;
  *count = length;
  return 0;
}

/* Bulk queries / restore */

int db_load_chunks(uint32_t download_id, DbChunkRow *out, int max) {
  if (!db_ready() || !out || max <= 0)
    return 0;
  const char *sql = "SELECT range_start, range_end, bytes_done FROM chunks "
                    "WHERE download_id = ? ORDER BY range_start";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_WARN("prepare failed for download_id=%u: %s", download_id,
             sqlite3_errmsg(g_db));
    return 0;
  }
  sqlite3_bind_int(stmt, 1, (int)download_id);

  int n = 0;
  while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
    out[n].range_start = (uint64_t)sqlite3_column_int64(stmt, 0);
    out[n].range_end = (uint64_t)sqlite3_column_int64(stmt, 1);
    out[n].bytes_done = (uint64_t)sqlite3_column_int64(stmt, 2);
    n++;
  }
  sqlite3_finalize(stmt);
  return n;
}

int db_list_all_downloads(DbDownloadRow *out, int max) {
  if (!db_ready() || !out || max <= 0)
    return 0;
  const char *sql = "SELECT id, url, dest_path, status, total_size, category_id FROM downloads "
                    "ORDER BY id DESC LIMIT ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return 0;
  }
  sqlite3_bind_int(stmt, 1, max);

  int n = 0;
  while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
    out[n].id = (uint32_t)sqlite3_column_int(stmt, 0);
    const char *url = (const char *)sqlite3_column_text(stmt, 1);
    const char *path = (const char *)sqlite3_column_text(stmt, 2);
    const char *stat = (const char *)sqlite3_column_text(stmt, 3);

    strncpy(out[n].url, url ? url : "", sizeof(out[n].url) - 1);
    out[n].url[sizeof(out[n].url) - 1] = '\0';
    strncpy(out[n].dest_path, path ? path : "", sizeof(out[n].dest_path) - 1);
    out[n].dest_path[sizeof(out[n].dest_path) - 1] = '\0';
    strncpy(out[n].status, stat ? stat : "", sizeof(out[n].status) - 1);
    out[n].status[sizeof(out[n].status) - 1] = '\0';
    out[n].total_size = (uint64_t)sqlite3_column_int64(stmt, 4);
    out[n].category_id = (uint32_t)sqlite3_column_int64(stmt, 5);
    n++;
  }
  sqlite3_finalize(stmt);
  return n;
}

int db_count_downloads(int max) {
  if (max < 0)
    return -1;
  int64_t total = db_count_downloads_total();
  if (total < 0)
    return -1;
  return total > max ? max : (int)total;
}

int64_t db_count_downloads_total(void) {
  if (!db_ready())
    return -1;
  const char *sql = "SELECT COUNT(*) FROM downloads";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;

  int64_t count = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW)
    count = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return count;
}

int db_visit_downloads(DbDownloadVisitor visitor, void *ctx, int max) {
  if (max <= 0)
    return -1;
  return db_visit_downloads_page(visitor, ctx, 0, (uint32_t)max);
}

int db_visit_downloads_page(DbDownloadVisitor visitor, void *ctx,
                            uint32_t offset, uint32_t limit) {
  if (!db_ready() || !visitor || limit == 0)
    return -1;

  const char *sql = "SELECT id, url, dest_path, status, total_size, category_id, "
                    "media_kind, site_grab, requires_browser_context, last_error FROM downloads "
                    "ORDER BY id DESC LIMIT ? OFFSET ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, (sqlite3_int64)limit);
  sqlite3_bind_int64(stmt, 2, (sqlite3_int64)offset);

  int visited = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    DbDownloadRow row = {0};
    row.id = (uint32_t)sqlite3_column_int(stmt, 0);

    const char *url = (const char *)sqlite3_column_text(stmt, 1);
    const char *path = (const char *)sqlite3_column_text(stmt, 2);
    const char *status = (const char *)sqlite3_column_text(stmt, 3);
    strncpy(row.url, url ? url : "", sizeof(row.url) - 1);
    strncpy(row.dest_path, path ? path : "", sizeof(row.dest_path) - 1);
    strncpy(row.status, status ? status : "", sizeof(row.status) - 1);
    row.total_size = (uint64_t)sqlite3_column_int64(stmt, 4);
    row.category_id = (uint32_t)sqlite3_column_int64(stmt, 5);
    const char *error = (const char *)sqlite3_column_text(stmt, 9);
    snprintf(row.last_error, sizeof(row.last_error), "%s", error ? error : "");
    row.media_kind = (uint32_t)sqlite3_column_int(stmt, 6);
    row.site_grab = (uint32_t)sqlite3_column_int(stmt, 7);
    row.requires_browser_context = (uint32_t)sqlite3_column_int(stmt, 8);

    if (visitor(&row, ctx) != 0)
      break;
    visited++;
  }
  sqlite3_finalize(stmt);
  return visited;
}

int db_list_mirrors(uint32_t id, DbMirror **out, size_t *count) {
  sqlite3_stmt *stmt = NULL;
  if (!out || !count)
    return -1;
  *out = NULL;
  *count = 0;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
        "SELECT url,status,last_error FROM job_mirrors WHERE job_id=? ORDER BY rowid",
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    DbMirror *rows = realloc(*out, (*count + 1) * sizeof(*rows));
    if (!rows)
      break;
    *out = rows;
    DbMirror *row = &rows[(*count)++];
    snprintf(row->url, sizeof(row->url), "%s", sqlite3_column_text(stmt, 0));
    snprintf(row->status, sizeof(row->status), "%s", sqlite3_column_text(stmt, 1));
    snprintf(row->last_error, sizeof(row->last_error), "%s", sqlite3_column_text(stmt, 2));
  }
  sqlite3_finalize(stmt);
  if (rc == SQLITE_DONE)
    return 0;
  free(*out);
  *out = NULL;
  *count = 0;
  return -1;
}

int db_remove_mirror(uint32_t id, const char *url) {
  char normalized[IPC_MAX_URL_LEN];
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || !url_normalize(url, normalized, sizeof(normalized)) ||
      sqlite3_prepare_v2(g_db,
        "DELETE FROM job_mirrors WHERE job_id=? AND normalized_url=?",
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_bind_text(stmt, 2, normalized, -1, SQLITE_STATIC);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? 0 : -1;
}

int db_mirror_status(uint32_t id, const char *url, const char *status, const char *error) {
  sqlite3_stmt *stmt = NULL;
  if (!db_ready() || sqlite3_prepare_v2(g_db,
      "UPDATE job_mirrors SET status=?, last_error=? WHERE job_id=? AND (? IS NULL OR url=?)",
      -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, error, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 3, id);
  sqlite3_bind_text(stmt, 4, url, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 5, url, -1, SQLITE_STATIC);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE ? 0 : -1;
}

int db_add_mirror(uint32_t id, const char *url) {
  char normalized[IPC_MAX_URL_LEN];
  if (!db_ready() || !url || strlen(url) >= sizeof(normalized) ||
      !url_normalize(url, normalized, sizeof(normalized)))
    return -1;

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db,
        "SELECT url, (SELECT count(*) FROM job_mirrors WHERE job_id=?1), "
        "EXISTS(SELECT 1 FROM job_mirrors WHERE job_id=?1 AND normalized_url=?2) "
        "FROM downloads WHERE id=?1 AND media_kind=0 AND site_grab=0",
        -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_bind_text(stmt, 2, normalized, -1, SQLITE_STATIC);
  char primary[IPC_MAX_URL_LEN];
  bool valid = sqlite3_step(stmt) == SQLITE_ROW &&
               url_normalize((const char *)sqlite3_column_text(stmt, 0), primary, sizeof(primary));
  bool duplicate = valid && (!strcmp(primary, normalized) || sqlite3_column_int(stmt, 2));
  bool full = valid && sqlite3_column_int(stmt, 1) >= IPC_MAX_MIRRORS;
  sqlite3_finalize(stmt);
  if (duplicate)
    return 0;
  if (!valid || full)
    return -1;

  if (sqlite3_prepare_v2(g_db,
        "INSERT INTO job_mirrors(job_id,url,normalized_url) VALUES(?,?,?) "
        "ON CONFLICT(job_id,normalized_url) DO NOTHING", -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_bind_text(stmt, 2, url, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, normalized, -1, SQLITE_STATIC);
  int result = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return result == SQLITE_DONE ? 0 : -1;
}

int db_find_active_by_url(const char *normalized, uint32_t *out_id) {
  if (!db_ready() || !normalized || !out_id)
    return -1;
  *out_id = 0;
  const char *sql =
      "SELECT id, url FROM downloads "
      "WHERE status IN ('QUEUED', 'ACTIVE', 'PAUSED') OR "
      "(status='ERROR' AND requires_browser_context=1) ORDER BY id DESC";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return -1;

  int found = 0;
  int step;
  while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *url = (const char *)sqlite3_column_text(stmt, 1);
    char candidate[sizeof(((Download *)0)->url)];
    if (url && url_normalize(url, candidate, sizeof(candidate)) &&
        strcmp(candidate, normalized) == 0) {
      *out_id = (uint32_t)sqlite3_column_int(stmt, 0);
      found = 1;
      break;
    }
  }
  if (!found && step != SQLITE_DONE)
    found = -1;
  sqlite3_finalize(stmt);
  return found;
}

int db_get_download_details(uint32_t id, IpcDownloadDetails *out) {
  if (!db_ready() || !out)
    return -1;
  const char *sql = "SELECT cookie, referrer, extra_headers, expected_sha256, "
                    "speed_limit_bps, auth_user, auth_password != '' "
                    "FROM downloads WHERE id = ?";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }
  sqlite3_bind_int(stmt, 1, (int)id);

  int rc = -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *cookie = (const char *)sqlite3_column_text(stmt, 0);
    const char *referrer = (const char *)sqlite3_column_text(stmt, 1);
    const char *headers = (const char *)sqlite3_column_text(stmt, 2);
    const char *sha256 = (const char *)sqlite3_column_text(stmt, 3);
    out->speed_limit_bps = (uint64_t)sqlite3_column_int64(stmt, 4);
    const char *auth_user = (const char *)sqlite3_column_text(stmt, 5);
    out->has_password = sqlite3_column_int(stmt, 6) != 0;
    strncpy(out->auth_user, auth_user ? auth_user : "",
            sizeof(out->auth_user) - 1);
    out->auth_user[sizeof(out->auth_user) - 1] = '\0';

    strncpy(out->cookie, cookie ? cookie : "", sizeof(out->cookie) - 1);
    out->cookie[sizeof(out->cookie) - 1] = '\0';
    strncpy(out->referrer, referrer ? referrer : "", sizeof(out->referrer) - 1);
    out->referrer[sizeof(out->referrer) - 1] = '\0';
    strncpy(out->extra_headers, headers ? headers : "",
            sizeof(out->extra_headers) - 1);
    out->extra_headers[sizeof(out->extra_headers) - 1] = '\0';
    strncpy(out->expected_sha256, sha256 ? sha256 : "",
            sizeof(out->expected_sha256) - 1);
    out->expected_sha256[sizeof(out->expected_sha256) - 1] = '\0';
    rc = 0;
  }
  sqlite3_finalize(stmt);
  return rc;
}

uint32_t db_get_max_id(void) {
  if (!db_ready())
    return 0;
  const char *sql = "SELECT MAX(id) FROM downloads";
  sqlite3_stmt *stmt = NULL;
  uint32_t max_id = 0;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return 0;
  }
  if (sqlite3_step(stmt) == SQLITE_ROW)
    max_id = (uint32_t)sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return max_id;
}

int db_restore_queue(void) {
  if (!db_ready())
    return -1;
  const char *sql = "SELECT id, url, dest_path, total_size, status, priority, "
                    "cookie, referrer, extra_headers, expected_sha256, "
                    "speed_limit_bps, reserved_file, auto_filename, etag, "
                    "last_modified, auth_user, auth_password, "
                    "COALESCE(queue_id,1), created_at, schedule_paused, "
                    "requires_browser_context, media_kind, site_grab, last_error, "
                    "site_format_id, site_format_has_audio, site_grab_public, windows_file_identity, "
                    "EXISTS(SELECT 1 FROM windows_media_publications p WHERE p.download_id=downloads.id "
                    "AND p.primary_id=downloads.windows_file_identity), http_output, strict_stream, stream_layout, verified_address, "
                    "COALESCE(NULLIF(source_page,''),referrer), negotiated_auth "
                    "FROM downloads WHERE status != 'DONE'";

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    LOG_ERROR("prepare failed: %s", sqlite3_errmsg(g_db));
    return -1;
  }

  int restored = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    if (queue_manager_find_by_id((uint32_t)sqlite3_column_int(stmt, 0)))
      continue;
    Download *d = calloc(1, sizeof(Download));
    if (!d)
      continue;

    d->id = (uint32_t)sqlite3_column_int(stmt, 0);
    d->total_size = (uint64_t)sqlite3_column_int64(stmt, 3);
    d->priority = sqlite3_column_int(stmt, 5);
    d->queue_id = (uint32_t)sqlite3_column_int(stmt, 17);
    d->created_at = (time_t)sqlite3_column_int64(stmt, 18);
    d->schedule_paused = sqlite3_column_int(stmt, 19) != 0;
    const char *source_page = (const char *)sqlite3_column_text(stmt, 33);
    if (source_page && strlen(source_page) < sizeof(d->source_page))
      strcpy(d->source_page, source_page);
    d->verified_address = sqlite3_column_int(stmt, 32) != 0;
    d->requires_browser_context = sqlite3_column_int(stmt, 20) != 0;
    d->media_kind = (DownloadMediaKind)sqlite3_column_int(stmt, 21);
    d->site_grab = sqlite3_column_int(stmt, 22) != 0;
    const char *stored_error = (const char *)sqlite3_column_text(stmt, 23);
    if (stored_error) strncpy(d->last_error, stored_error, sizeof(d->last_error)-1);
    const char *site_format_id = (const char *)sqlite3_column_text(stmt, 24);
    if (site_format_id && strlen(site_format_id) < sizeof(d->site_format_id))
      strcpy(d->site_format_id, site_format_id);
    d->site_format_has_audio = sqlite3_column_int(stmt, 25) != 0;
    d->site_grab_public = sqlite3_column_int(stmt, 26) != 0;
    d->http_output = sqlite3_column_int(stmt, 29);
    d->strict_stream = sqlite3_column_int(stmt, 30) != 0;
    const char *stream_layout = (const char *)sqlite3_column_text(stmt, 31);
    if (d->strict_stream && stream_layout && strlen(stream_layout) == sizeof(d->stream_layout) - 1)
      strcpy(d->stream_layout, stream_layout);
#ifdef _WIN32
    d->media_pending_scan = sqlite3_column_int(stmt, 28) != 0;
    if (sqlite3_column_type(stmt, 27) == SQLITE_BLOB &&
        sqlite3_column_bytes(stmt, 27) == sizeof(d->file_identity)) {
      const void *identity = sqlite3_column_blob(stmt, 27);
      if (identity) {
        memcpy(&d->file_identity, identity, sizeof(d->file_identity));
        d->has_file_identity = true;
      }
    }
#endif

    const char *url = (const char *)sqlite3_column_text(stmt, 1);
    const char *path = (const char *)sqlite3_column_text(stmt, 2);
    const char *stat = (const char *)sqlite3_column_text(stmt, 4);
    const char *cookie = (const char *)sqlite3_column_text(stmt, 6);
    const char *referrer = (const char *)sqlite3_column_text(stmt, 7);
    const char *headers = (const char *)sqlite3_column_text(stmt, 8);
    const char *sha256 = (const char *)sqlite3_column_text(stmt, 9);
    uint64_t speed_limit = (uint64_t)sqlite3_column_int64(stmt, 10);
    d->reserved_file = sqlite3_column_int(stmt, 11) != 0;
    atomic_store(&d->auto_filename, sqlite3_column_int(stmt, 12) != 0);
    const char *etag = (const char *)sqlite3_column_text(stmt, 13);
    const char *last_modified = (const char *)sqlite3_column_text(stmt, 14);
    const char *auth_user = (const char *)sqlite3_column_text(stmt, 15);
    const char *auth_password = (const char *)sqlite3_column_text(stmt, 16);

    strncpy(d->url, url ? url : "", sizeof(d->url) - 1);
    strncpy(d->dest_path, path ? path : "", sizeof(d->dest_path) - 1);
    strncpy(d->etag, etag ? etag : "", sizeof(d->etag) - 1);
    strncpy(d->last_modified, last_modified ? last_modified : "",
            sizeof(d->last_modified) - 1);
    RequestOptions options = {0};
    strncpy(options.cookie, cookie ? cookie : "", sizeof(options.cookie) - 1);
    strncpy(options.referrer, referrer ? referrer : "",
            sizeof(options.referrer) - 1);
    strncpy(options.extra_headers, headers ? headers : "",
            sizeof(options.extra_headers) - 1);
    strncpy(options.expected_sha256, sha256 ? sha256 : "",
            sizeof(options.expected_sha256) - 1);
    atomic_init(&d->speed_limit, speed_limit);
    atomic_init(&d->bandwidth.next_us, 0);
    atomic_init(&d->bandwidth.received, 0);
    options.negotiated_auth = sqlite3_column_int(stmt, 34) != 0;
    options.speed_limit_bps = speed_limit;
    strncpy(options.auth_user, auth_user ? auth_user : "",
            sizeof(options.auth_user) - 1);
    strncpy(options.auth_password, auth_password ? auth_password : "",
            sizeof(options.auth_password) - 1);

    if (!d->requires_browser_context &&
        (options.cookie[0] != '\0' || options.referrer[0] != '\0' ||
        options.extra_headers[0] != '\0' ||
        options.expected_sha256[0] != '\0' || options.speed_limit_bps != 0 ||
        options.negotiated_auth || options.auth_user[0] != '\0' || options.auth_password[0] != '\0')) {
      d->request = malloc(sizeof(*d->request));
      if (!d->request) {
        free(d);
        continue;
      }
      *d->request = options;
    }

    /* Map status string to enum. */
    if (strcmp(stat, "QUEUED") == 0)
      d->status = DOWNLOAD_QUEUED;
    else if (strcmp(stat, "ACTIVE") == 0)
      d->status = DOWNLOAD_QUEUED; // re‑queue with resume data
    else if (strcmp(stat, "PAUSED") == 0)
      d->status = DOWNLOAD_PAUSED;
    else if (strcmp(stat, "ERROR") == 0)
      d->status = DOWNLOAD_ERROR;
    else if (strcmp(stat, "CANCELED") == 0)
      d->status = DOWNLOAD_CANCELED;
    else
      d->status = DOWNLOAD_QUEUED;

    if (d->requires_browser_context && d->status != DOWNLOAD_CANCELED &&
        !sqlite3_column_int(stmt, 28)) {
      d->status = DOWNLOAD_PAUSED;
      db_update_status(d->id, "PAUSED");
    }

    /* Restore chunk information so resume can continue. */
    DbChunkRow rows[QM_MAX_CHUNKS];
    int n_chunks = db_load_chunks(d->id, rows, QM_MAX_CHUNKS);
    for (int i = 0; i < n_chunks; i++) {
      d->chunks[i].range_start = rows[i].range_start;
      d->chunks[i].range_end = rows[i].range_end;
      d->chunks[i].bytes_done = rows[i].bytes_done;
    }
    d->chunk_count = n_chunks;

    queue_manager_add_existing(d);
    restored++;
  }

  sqlite3_finalize(stmt);
  LOG_INFO("restored %d download(s) from database", restored);
  return 0;
}

static bool write_import_backup(const char *path, void *context) {
  sqlite3 *source = context, *destination = NULL;
  int rc = sqlite3_open_v2(path, &destination, SQLITE_OPEN_READWRITE, NULL);
  if (rc == SQLITE_OK)
    rc = sqlite3_exec(destination, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL;",
                      NULL, NULL, NULL);
  sqlite3_backup *backup = rc == SQLITE_OK
                               ? sqlite3_backup_init(destination, "main", source,
                                                     "main")
                               : NULL;
  int copied = backup ? sqlite3_backup_step(backup, -1) : SQLITE_ERROR;
  int finished = backup ? sqlite3_backup_finish(backup) : SQLITE_ERROR;
  int closed = sqlite3_close(destination);
  return copied == SQLITE_DONE && finished == SQLITE_OK && closed == SQLITE_OK;
}

static int create_import_backup(void) {
  const char *source = sqlite3_db_filename(g_db, "main");
  if (!source || !source[0])
    return -1;
  char path[1200];
  time_t timestamp = time(NULL);
  for (unsigned attempt = 0; attempt < 100; attempt++) {
    int n = snprintf(path, sizeof(path), "%s.backup.%lld.%u", source,
                     (long long)timestamp, attempt);
    if (n < 0 || (size_t)n >= sizeof(path))
      return -1;
    if (file_path_exists(path))
      continue;
    int result = file_write_new_path(path, write_import_backup, g_db);
    if (result != -2)
      return result;
  }
  return -1;
}

static int import_history(const DbImportRow *rows, size_t count, bool replace,
                          bool (*apply_settings)(void *), void *context) {
  if (!db_ready() || (!rows && count))
    return -1;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  if (queue_manager_has_workers_locked()) {
    dm_mutex_unlock(mutex);
    return -2;
  }
  sqlite3_stmt *old = NULL;
  uint32_t *old_ids = NULL;
  size_t old_count = 0, old_capacity = 0;
  int result = -1;
  if (replace && sqlite3_prepare_v2(g_db, "SELECT id FROM downloads",
                                    -1, &old, NULL) != SQLITE_OK)
    goto finish;
  int step = SQLITE_DONE;
  while (replace && (step = sqlite3_step(old)) == SQLITE_ROW) {
    if (old_count == old_capacity) {
      size_t next = old_capacity ? old_capacity * 2 : 64;
      if (next < old_capacity || next > SIZE_MAX / sizeof(*old_ids))
        goto finish;
      uint32_t *grown = realloc(old_ids, next * sizeof(*old_ids));
      if (!grown)
        goto finish;
      old_ids = grown;
      old_capacity = next;
    }
    old_ids[old_count++] = (uint32_t)sqlite3_column_int64(old, 0);
  }
  if (replace && step != SQLITE_DONE)
    goto finish;
  sqlite3_finalize(old);
  old = NULL;
  if (replace && create_import_backup() != 0)
    goto finish;
  if (sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    goto finish;
  if (replace &&
      sqlite3_exec(g_db, "DELETE FROM downloads", NULL, NULL, NULL) !=
          SQLITE_OK)
    goto rollback;
  sqlite3_stmt *insert = NULL;
  const char *sql =
      "INSERT OR IGNORE INTO downloads"
      "(id,url,dest_path,status,total_size,created_at,cookie,referrer,"
      "extra_headers,auth_user,media_kind,site_grab,requires_browser_context) "
      "VALUES(?,?,?,?,?,strftime('%s','now'),?,?,?,?,?,?,?)";
  if (sqlite3_prepare_v2(g_db, sql, -1, &insert, NULL) != SQLITE_OK)
    goto rollback;
  for (size_t i = 0; i < count; i++) {
    sqlite3_bind_int64(insert, 1, (sqlite3_int64)rows[i].id);
    sqlite3_bind_text(insert, 2, rows[i].url, -1, SQLITE_STATIC);
    sqlite3_bind_text(insert, 3, rows[i].dest_path, -1, SQLITE_STATIC);
    sqlite3_bind_text(insert, 4, rows[i].status, -1, SQLITE_STATIC);
    sqlite3_bind_int64(insert, 5, (sqlite3_int64)rows[i].total_size);
    sqlite3_bind_text(insert, 6, rows[i].cookie ? rows[i].cookie : "", -1,
                      SQLITE_STATIC);
    sqlite3_bind_text(insert, 7, rows[i].referrer ? rows[i].referrer : "", -1,
                      SQLITE_STATIC);
    sqlite3_bind_text(insert, 8,
                      rows[i].extra_headers ? rows[i].extra_headers : "", -1,
                      SQLITE_STATIC);
    sqlite3_bind_text(insert, 9, rows[i].auth_user ? rows[i].auth_user : "", -1,
                      SQLITE_STATIC);
    sqlite3_bind_int(insert, 10, (int)rows[i].media_kind);
    sqlite3_bind_int(insert, 11, rows[i].site_grab ? 1 : 0);
    sqlite3_bind_int(insert, 12, rows[i].requires_browser_context ? 1 : 0);
    if (sqlite3_step(insert) != SQLITE_DONE) {
      sqlite3_finalize(insert);
      goto rollback;
    }
    sqlite3_reset(insert);
    sqlite3_clear_bindings(insert);
  }
  sqlite3_finalize(insert);
  if (apply_settings && !apply_settings(context))
    goto rollback;
  if (sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)
    goto rollback;
  if (replace)
    for (size_t i = 0; i < old_count; i++)
      queue_manager_forget_locked(old_ids[i]);
  result = 0;
  goto finish;
rollback:
  sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
finish:
  sqlite3_finalize(old);
  free(old_ids);
  dm_mutex_unlock(mutex);
  if (result == 0) {
    db_restore_queue();
    queue_manager_seed_next_id(db_get_max_id() + 1);
  }
  return result;
}

int db_import_history(const DbImportRow *rows, size_t count, bool replace) {
  return import_history(rows, count, replace, NULL, NULL);
}

int db_replace_history(const DbImportRow *rows, size_t count,
                       bool (*apply_settings)(void *), void *context) {
  return import_history(rows, count, true, apply_settings, context);
}
