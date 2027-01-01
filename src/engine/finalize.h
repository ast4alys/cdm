// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef ENGINE_FINALIZE_H
#define ENGINE_FINALIZE_H

#include <stdint.h>
#include <stddef.h>
#include "../platform/file_io.h"

#ifdef __cplusplus
extern "C" {
#endif

bool engine_checksum_stream(FILE *file, const char *expected, uint64_t *bytes);

/**
 * Verify the downloaded file against expected size and/or checksum.
 *
 * If expected_size is non‑zero, the actual file size must match exactly.
 * If expected_sha256_hex is non‑empty, the file’s digest (selected by hex length) is
 * computed and compared (case‑insensitive).
 *
 * @param dest_path            Path to the downloaded file.
 * @param expected_size        Expected file size (0 = skip size check).
 * @param expected_sha256_hex  Expected hex digest (empty = skip hash check).
 * @return  0 on success, -1 on mismatch or I/O error.
 */
int engine_finalize(const char *dest_path, uint64_t expected_size,
                    const char *expected_sha256_hex);
enum { ENGINE_DIGEST_MISMATCH = -2 };
int engine_verify_http(const char *partial, const FileIdentity *identity,
                       uint64_t size, const char *sha256);
int engine_publish_http(const char *partial, const char *destination,
                        const FileIdentity *identity, uint64_t size);
#ifdef _WIN32
int engine_finalize_owned(const char *dest_path, uint64_t expected_size,
                          const char *expected_sha256_hex,
                          const FileIdentity *identity);
#endif

/* Move a rejected published output into its destination's private
 * .quarantine directory without replacing an existing entry. */
int engine_quarantine_output(const char *path, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* ENGINE_FINALIZE_H */
