// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "signature.h"

#include "../platform/sha256.h"

#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

#ifndef CDM_UPDATE_PUBLIC_KEY_HEX
#define CDM_UPDATE_PUBLIC_KEY_HEX ""
#endif

static void set_error(char *error, size_t error_size, const char *message) {
  if (error && error_size)
    snprintf(error, error_size, "%s", message);
}

const char *cdm_update_public_key_hex(void) {
  return CDM_UPDATE_PUBLIC_KEY_HEX;
}

static int hex_value(unsigned char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

static bool decode_hex(const char *text, unsigned char *out, size_t out_size,
                       size_t *out_length) {
  if (!text || !out || !out_length)
    return false;
  size_t length = strlen(text);
  if (length % 2 != 0 || length / 2 != out_size)
    return false;
  for (size_t i = 0; i < out_size; i++) {
    int high = hex_value((unsigned char)text[i * 2]);
    int low = hex_value((unsigned char)text[i * 2 + 1]);
    if (high < 0 || low < 0)
      return false;
    out[i] = (unsigned char)((high << 4) | low);
  }
  *out_length = out_size;
  return true;
}

static int base64_value(unsigned char c) {
  if (c >= 'A' && c <= 'Z')
    return c - 'A';
  if (c >= 'a' && c <= 'z')
    return c - 'a' + 26;
  if (c >= '0' && c <= '9')
    return c - '0' + 52;
  if (c == '+')
    return 62;
  if (c == '/')
    return 63;
  return -1;
}

/** Strict base64 (standard alphabet, optional padding, whitespace ignored). */
static bool decode_base64(const char *text, unsigned char *out, size_t out_size,
                          size_t *out_length) {
  if (!text || !out || !out_length)
    return false;
  size_t used = 0;
  int accumulator = 0;
  int bits = 0;
  size_t padding = 0;
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      continue;
    if (*p == '=') {
      padding++;
      if (padding > 2)
        return false;
      continue;
    }
    if (padding > 0)
      return false;
    int value = base64_value(*p);
    if (value < 0)
      return false;
    accumulator = ((accumulator << 6) | value) & 0xffff;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (used >= out_size)
        return false;
      out[used++] = (unsigned char)((accumulator >> bits) & 0xff);
      accumulator &= (1 << bits) - 1;
    }
  }
  if (bits > 0 && (bits != 2 && bits != 4))
    return false;
  if (padding > 0) {
    size_t encoded = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
      if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
        encoded++;
    }
    if (encoded % 4 != 0)
      return false;
  }
  *out_length = used;
  return true;
}

bool cdm_update_verify_signature(const unsigned char digest[32],
                                 const char *signature, char *error,
                                 size_t error_size) {
  if (!signature || !signature[0])
    return true;
  return cdm_update_verify_signature_with_key(
      cdm_update_public_key_hex(), digest, signature, error, error_size);
}

bool cdm_update_verify_signature_with_key(const char *public_key_hex,
                                          const unsigned char digest[32],
                                          const char *signature, char *error,
                                          size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!signature || !signature[0])
    return true;
  if (!digest) {
    set_error(error, error_size, "missing digest");
    return false;
  }

  const char *key_hex = public_key_hex;
  if (!key_hex || !key_hex[0]) {
    set_error(error, error_size,
              "the update manifest is signed, but this build has no "
              "verification key");
    return false;
  }

#if OPENSSL_VERSION_NUMBER < 0x10101000L
  set_error(error, error_size, "Ed25519 verification needs OpenSSL 1.1.1+");
  return false;
#else
  unsigned char key[32];
  size_t key_length = 0;
  if (!decode_hex(key_hex, key, sizeof(key), &key_length)) {
    set_error(error, error_size, "the embedded update key is invalid");
    return false;
  }

  unsigned char decoded[256];
  size_t decoded_length = 0;
  if (!decode_base64(signature, decoded, sizeof(decoded), &decoded_length) ||
      decoded_length != 64) {
    set_error(error, error_size, "the update signature is not valid base64");
    return false;
  }

  EVP_PKEY *public_key =
      EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, key, key_length);
  if (!public_key) {
    set_error(error, error_size, "could not load the update public key");
    return false;
  }
  EVP_MD_CTX *context = EVP_MD_CTX_new();
  bool verified = false;
  if (context && EVP_DigestVerifyInit(context, NULL, NULL, NULL, public_key) ==
                     1) {
    verified = EVP_DigestVerify(context, decoded, decoded_length, digest, 32) ==
               1;
  }
  EVP_MD_CTX_free(context);
  EVP_PKEY_free(public_key);
  if (!verified)
    set_error(error, error_size, "the update signature does not match");
  return verified;
#endif
}

bool cdm_update_verify_digest_hex(const char *digest, const char *signature,
                                  char *error, size_t error_size) {
  unsigned char raw[SHA256_BLOCK_SIZE];
  size_t length;
  if (!decode_hex(digest, raw, sizeof(raw), &length)) {
    set_error(error, error_size, "the update digest is invalid");
    return false;
  }
  return cdm_update_verify_signature(raw, signature, error, error_size);
}

bool cdm_update_verify_feed(const char *body, size_t body_size,
                            const char *signature, char *error, size_t error_size) {
  if (!signature || !*signature) {
    set_error(error, error_size, "the update feed has no signature");
    return false;
  }
  /* Use a different signing domain from the raw release asset digests. */
  static const unsigned char domain[] = "cdm-update-manifest-v1\n";
  SHA256_CTX hash;
  unsigned char digest[SHA256_BLOCK_SIZE];
  sha256_init(&hash);
  sha256_update(&hash, domain, sizeof(domain) - 1);
  sha256_update(&hash, (const unsigned char *)body, body_size);
  sha256_final(&hash, digest);
  return cdm_update_verify_signature(digest, signature, error, error_size);
}
