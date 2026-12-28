// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_CHECKER_H
#define UPDATE_CHECKER_H

#include <stdbool.h>
#include <stddef.h>

#include "../utils/config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  CDM_UPDATE_FETCH_OK = 0,
  CDM_UPDATE_FETCH_NOT_MODIFIED = 1,
  CDM_UPDATE_FETCH_ERROR = -1,
  CDM_UPDATE_FETCH_TOO_LARGE = -2,
  CDM_UPDATE_FETCH_INSECURE = -3,
  CDM_UPDATE_FETCH_NOT_FOUND = -4,
} CdmUpdateFetchResult;

/**
 * True for https URLs and for http URLs whose host is loopback.
 *
 * Loopback HTTP is allowed so the test suite can use a local server; every
 * non-loopback request must be HTTPS.
 */
bool cdm_update_url_allowed(const char *url);

/** Build the built-in channel feed URL. */
void cdm_update_default_url(const char *channel, char *out, size_t out_size);
void cdm_update_platform_url(const char *channel, const char *os, const char *arch,
                             char *out, size_t out_size);

/**
 * Perform one conditional GET.
 *
 * Follows at most five redirects using allowed schemes. Redirects stay on the
 * same host, with an HTTPS exception for the GitHub release feed's
 * asset host. The body is capped at `body_capacity - 1` bytes
 * (and never more than 256 KiB); a larger response is rejected. `body` is
 * always NUL-terminated on success or on `NOT_MODIFIED`.
 *
 * @param url          Manifest URL.
 * @param etag         Previous ETag (or NULL/empty).
 * @param user_agent   User-Agent header (or NULL for a generic value).
 * @param config       Optional config snapshot for proxy settings.
 * @param body         Caller buffer.
 * @param body_capacity Total buffer size, including the NUL.
 * @param body_size    Receives the body length on OK, 0 otherwise.
 * @param new_etag     Receives the response ETag (may be empty).
 * @param new_etag_size Size of `new_etag`.
 * @param error        Receives a human-readable failure message.
 */
CdmUpdateFetchResult cdm_update_fetch(
    const char *url, const char *etag, const char *user_agent,
    const DownloadManagerConfig *config, char *body, size_t body_capacity,
    size_t *body_size, char *new_etag, size_t new_etag_size, char *error,
    size_t error_size);

bool cdm_update_fetch_signature(const char *url, const char *user_agent,
                                const DownloadManagerConfig *config,
                                const char *body, size_t body_size,
                                char *error, size_t error_size);

/**
 * Download a release asset to `destination`.
 *
 * Uses the same URL policy as the manifest fetch: HTTPS, or loopback HTTP for
 * tests; at most five redirects under the feed redirect policy; a 5-second connect timeout and a
 * five-minute total timeout. The body is streamed to a same-directory
 * temporary file capped at `expected_size` (or 2 GiB when 0), made mode 0600,
 * fsynced, and renamed into place only after the whole body arrived.
 *
 * Returns OK when the server answered 200 and exactly `expected_size` bytes
 * were stored. Checksums are verified by the caller.
 */
CdmUpdateFetchResult cdm_update_download(
    const char *url, const char *destination, unsigned long long expected_size,
    const DownloadManagerConfig *config, char *error, size_t error_size);

typedef void (*CdmUpdateDownloadProgress)(unsigned long long bytes, void *context);

CdmUpdateFetchResult cdm_update_download_with_progress(
    const char *url, const char *destination, unsigned long long expected_size,
    const DownloadManagerConfig *config, char *error, size_t error_size,
    CdmUpdateDownloadProgress progress, void *context);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_CHECKER_H */
