// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_SIGNATURE_H
#define UPDATE_SIGNATURE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Verify an Ed25519 signature over a raw SHA-256 digest. */
bool cdm_update_verify_signature(const unsigned char digest[32],
                                 const char *signature, char *error,
                                 size_t error_size);

/**
 * Same as cdm_update_verify_signature(), with an explicit 64-character hex
 * public key. Exposed for tests and for callers that manage their own key.
 */
bool cdm_update_verify_signature_with_key(const char *public_key_hex,
                                          const unsigned char digest[32],
                                          const char *signature, char *error,
                                          size_t error_size);

/** The embedded update signing key in hex, or an empty string. */
const char *cdm_update_public_key_hex(void);

bool cdm_update_verify_digest_hex(const char *digest, const char *signature,
                                  char *error, size_t error_size);

/* Require and verify the detached signature over the exact feed bytes. */
bool cdm_update_verify_feed(const char *body, size_t body_size,
                            const char *signature, char *error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_SIGNATURE_H */
