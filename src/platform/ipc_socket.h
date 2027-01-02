// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_IPC_SOCKET_H
#define PLATFORM_IPC_SOCKET_H

#include "../core/download_record.h"
#include "ipc_protocol.h"
#include <stdbool.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/types.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
typedef struct IpcWinPipe *IpcConnection;
typedef struct IpcWinEndpoint *IpcDaemonLock;
#define IPC_INVALID_CONNECTION NULL
#define IPC_INVALID_DAEMON_LOCK NULL
#else
typedef int IpcConnection;
typedef int IpcDaemonLock;
#define IPC_INVALID_CONNECTION (-1)
#define IPC_INVALID_DAEMON_LOCK (-1)
#endif

static inline bool ipc_connection_valid(IpcConnection connection) {
#ifdef _WIN32
  return connection != NULL;
#else
  return connection >= 0;
#endif
}

#define IPC_LIST_ALL_MAX 200
#define IPC_LIST_PAGE_MAX 500
#define IPC_BROWSER_REQUEST_ID_MAX 128
#define IPC_BROWSER_FILENAME_MAX 512
#define IPC_BROWSER_MIME_MAX 128

typedef enum {
  IPC_BROWSER_WAITING = 0,
  IPC_BROWSER_CONFIRMED = 1,
  IPC_BROWSER_DISMISSED = 2,
} IpcBrowserOfferState;

typedef struct {
  uint32_t offer_id;
  uint32_t download_id;
  uint64_t total_bytes;
  IpcBrowserOfferState state;
  char request_id[IPC_BROWSER_REQUEST_ID_MAX];
  char url[IPC_MAX_URL_LEN];
  char filename[IPC_BROWSER_FILENAME_MAX];
  char mime[IPC_BROWSER_MIME_MAX];
  char referrer[IPC_MAX_URL_LEN];
} IpcBrowserOffer;

typedef struct {
  uint32_t download_id;
  uint64_t bytes_received;
  uint64_t total_bytes;
  float progress;
  char status[24];
  char error[256];
  char dest_path[IPC_MAX_PATH_LEN];
} IpcBrowserProgress;

/* Data structures for list‑all responses */
typedef DownloadListRecord IpcDownloadRecord;

/* Version 13 export page carries media dispatch/context metadata. */
int ipc_send_export_page_v1(IpcConnection sock, uint32_t offset, uint32_t limit,
                            IpcDownloadRecord *out, int max,
                            uint32_t *total_out);

typedef struct {
  char cookie[1024];
  char referrer[2048];
  char extra_headers[4096];
  char expected_sha256[129];
  uint64_t speed_limit_bps;
  char auth_user[128];
  bool has_password;
} IpcDownloadDetails;

/* Options sent with an MSG_ADD_DOWNLOAD request */
typedef struct {
  const char *cookie;
  const char *referrer;
  const char *extra_headers;
  const char *expected_sha256;
  uint64_t speed_limit_bps;
  const char *auth_user;
  const char *auth_password;
  bool negotiated_auth;
  uint32_t queue_id; // 0 = default queue; MSG_ADD_DOWNLOAD_V2 only
  const char *mirrors[IPC_MAX_MIRRORS];
  unsigned mirror_count;
  bool auto_directory; // v3 JSON only; no explicit destination folder
} IpcDownloadOptions;

/* Response to MSG_ADD_DOWNLOAD_V2 and MSG_BROWSER_CONFIRM_V2. */
typedef struct {
  uint32_t result; // IpcResult
  uint32_t id; // new ID, or existing ID when result is REJECTED
} IpcAddResponse;

typedef struct {
  const char *video;
  const char *audio;
  const char *subtitle;
} IpcManifestSelection;

/* Server operations. */
/* 0: acquired; 1: another daemon holds it; -1: error. */
int ipc_daemon_lock_acquire(IpcDaemonLock *lock_out);
#ifdef _WIN32
/* Instance zero is the normal user endpoint. Nonzero instances let a fixture
 * exercise the dispatcher without acquiring the user's daemon singleton. */
int ipc_win_daemon_lock_acquire(uint32_t instance, IpcDaemonLock *lock_out);
#endif
void ipc_daemon_lock_release(IpcDaemonLock lock);
bool ipc_daemon_shutdown_requested(void);
int ipc_server_request_shutdown(void);
bool ipc_server_is_running(void);
#ifdef _WIN32
typedef uint32_t IpcProcessId;
#else
typedef pid_t IpcProcessId;
#endif
/* 1: running with PID, 0: no listener, -1: probe error (errno set). */
int ipc_server_get_pid(IpcProcessId *pid_out);
/* Write the user-isolated IPC socket path used by the daemon and clients. */
void ipc_socket_path(char *out, size_t out_size);
int ipc_server_start(void);
void ipc_server_poll(int timeout_ms);
void ipc_server_stop(void);

/* Client operations. */
IpcConnection ipc_client_connect(void);
void ipc_client_disconnect(IpcConnection sock);
/* Nonblocking stream read: bytes received, 0 if idle, -1 if closed or failed. */
int ipc_client_try_read(IpcConnection sock, void *buf, size_t len);
IpcConnection ipc_client_connect_timeout(int timeout_ms);
/* Negotiates v2 on the v1 framing; reconnects in v1 mode for old daemons.
 * timeout_ms < 0 restores blocking I/O after a bounded HELLO exchange. */
IpcConnection ipc_client_connect_compatible(int timeout_ms, uint16_t *daemon_version);
int ipc_client_hello(IpcConnection sock, uint16_t *daemon_version);

/* High-level requests and responses. */
uint32_t ipc_send_add_download(IpcConnection sock, const char *url, const char *dest_path,
                               const IpcDownloadOptions *options);
uint32_t ipc_send_add_download_auto(IpcConnection sock, const char *url,
                                    const char *dest_path,
                                    const IpcDownloadOptions *options);
int ipc_send_add_download_v2(IpcConnection sock, const char *url, const char *dest_path,
                             const IpcDownloadOptions *options,
                             bool auto_filename, IpcAddResponse *out);
int ipc_send_add_download_v3(IpcConnection sock, const char *url, const char *dest_path,
                             const IpcDownloadOptions *options,
                             bool auto_filename, IpcAddResponse *out);
int ipc_probe_manifest(IpcConnection sock, const char *url,
                       const IpcDownloadOptions *options, const IpcManifestSelection *selection,
                       char reply[IPC_MAX_FRAME_SIZE + 1]);
int ipc_add_manifest(IpcConnection sock, const char *url, const char *dest_path,
                     const IpcDownloadOptions *options, const IpcManifestSelection *selection,
                     IpcAddResponse *out);
int ipc_send_pause(IpcConnection sock, uint32_t id);
int ipc_send_resume(IpcConnection sock, uint32_t id);
int ipc_send_refresh_url(IpcConnection sock, uint32_t id);
int ipc_send_cancel(IpcConnection sock, uint32_t id);
/* Transport 0 on success; out is OK, NOT_FOUND, REJECTED, or ERROR. */
int ipc_send_remove_download(IpcConnection sock, uint32_t id, bool delete_file,
                             IpcResult *out);
/* Queue commands require IPC protocol v5. List returns rows copied or -1.
 * Queue records use the native ABI, consistent with existing raw IPC structs. */
int ipc_send_queue_list(IpcConnection sock, bool v2, Queue *out, int max);
int ipc_send_queue_create(IpcConnection sock, bool v2, const Queue *queue,
                          uint32_t *out_id);
int ipc_send_speed_limit(IpcConnection sock, uint32_t id, uint64_t cap);
int ipc_send_queue_update(IpcConnection sock, bool v2, const Queue *queue);
int ipc_send_queue_delete(IpcConnection sock, uint32_t id);
int ipc_send_queue_reorder(IpcConnection sock, uint32_t id, int priority);
int ipc_send_category_list_v1(IpcConnection sock, IpcCategoryV1 *out, int max);
int ipc_send_category_create_v1(IpcConnection sock, const IpcCategoryV1 *category,
                                uint32_t *out_id);
int ipc_send_category_update_v1(IpcConnection sock, const IpcCategoryV1 *category);
int ipc_send_category_delete_v1(IpcConnection sock, uint32_t id);
int ipc_send_list_all(IpcConnection sock, IpcDownloadRecord *out, int max);
/* Returns rows copied to out, -1 on I/O error. The daemon caps limit at 500.
 * total_out is the full database count, before offset/limit. */
int ipc_send_list_page(IpcConnection sock, uint32_t offset, uint32_t limit,
                       IpcDownloadRecord *out, int max, uint32_t *total_out);
/* Type 36 has the same page header plus uint64_t total_size per row. */
int ipc_send_list_page_with_size(IpcConnection sock, uint32_t offset, uint32_t limit,
                                  IpcDownloadRecord *out, int max,
                                  uint32_t *total_out);
/* Type 55 adds uint64_t total_size and uint32_t category_id per row. */
int ipc_send_list_page_with_category_v1(IpcConnection sock, uint32_t offset,
                                         uint32_t limit, IpcDownloadRecord *out,
                                         int max, uint32_t *total_out);

int ipc_send_list_page_with_category_v2(IpcConnection sock, uint32_t offset,
                                         uint32_t limit, IpcDownloadRecord *out,
                                         int max, uint32_t *total_out);
int ipc_send_get_details(IpcConnection sock, uint32_t id, IpcDownloadDetails *out);
/* v2 adds auth_user and has_password after the legacy details payload. */
int ipc_send_get_details_v2(IpcConnection sock, uint32_t id, IpcDownloadDetails *out);
int ipc_send_reload_config(IpcConnection sock);
int ipc_send_import_json_v1(IpcConnection sock, const char *path, bool replace,
                            IpcResult *result);
void ipc_send_subscribe(IpcConnection sock);
int ipc_send_subscribe_v2(IpcConnection sock);
int ipc_browser_offer(IpcConnection sock, const IpcBrowserOffer *offer,
                      IpcBrowserOffer *out);
int ipc_browser_get_offer(IpcConnection sock, uint32_t offer_id, IpcBrowserOffer *out);
int ipc_browser_kind_info_v1(IpcConnection sock, uint32_t offer_id, uint32_t *kind);
int ipc_browser_site_capability_v1(IpcConnection sock, uint32_t offer_id, bool *eligible);
int ipc_browser_site_format_info_v1(IpcConnection sock, uint32_t offer_id,
                                    IpcBrowserSiteFormatV1 *out);
int ipc_browser_context_info_v1(IpcConnection sock, uint32_t offer_id, uint32_t *flags);
int ipc_browser_confirm(IpcConnection sock, uint32_t offer_id, const char *dest_path,
                        uint32_t *download_id);
int ipc_browser_confirm_v2(IpcConnection sock, uint32_t offer_id, const char *dest_path,
                           IpcAddResponse *out);
int ipc_browser_confirm_site_v1(IpcConnection sock, uint32_t offer_id,
                                const char *dest_path, IpcAddResponse *out);
int ipc_browser_dismiss(IpcConnection sock, uint32_t offer_id);
int ipc_browser_subscribe_progress(IpcConnection sock, uint32_t download_id,
                                   IpcBrowserProgress *initial);
bool ipc_request_youtube_context(const IpcYoutubeContextChallenge *request);

/* Low-level I/O for external event listeners. */
int ipc_read_exact(IpcConnection sock, void *buf, size_t len);
int ipc_write_exact(IpcConnection sock, const void *buf, size_t len);

/* Daemon-to-client status updates. */
void ipc_broadcast_status(uint32_t download_id, const char *status,
                          float progress);

/** Notify subscribed clients that the configuration changed. */
void ipc_broadcast_config_changed(void);

/** Notify subscribed clients that a release is available (type 76). */
void ipc_broadcast_update_available(const char *json);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_IPC_SOCKET_H */
