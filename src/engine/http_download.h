// SPDX-License-Identifier: MIT
#ifndef CDM_HTTP_DOWNLOAD_H
#define CDM_HTTP_DOWNLOAD_H

#include "../core/queue_manager.h"
#include "../platform/curl_client.h"
#include "../platform/file_io.h"
#include "segmenter.h"

typedef int (*HttpPrepareOutput)(Download *, const FileInfo *, FileHandle *);

/* Returns a strong ETag, a usable Last-Modified value, or an empty string. */
const char *http_download_validator(const char *etag, const char *last_modified,
                                    bool strong_last_modified);

/* Takes ownership of the optional open resume file and completed intervals. */
int http_download_run(Download *download, const RequestContext *request,
                      FileHandle file, ByteInterval *complete, size_t count,
                      HttpPrepareOutput prepare);

#endif
