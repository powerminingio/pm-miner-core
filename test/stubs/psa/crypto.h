// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "mbedtls/sha256.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t psa_status_t;
typedef uint32_t psa_algorithm_t;

#define PSA_SUCCESS ((psa_status_t)0)
#define PSA_ERROR_INVALID_ARGUMENT ((psa_status_t)-135)
#define PSA_ERROR_NOT_SUPPORTED ((psa_status_t)-134)
#define PSA_ERROR_BUFFER_TOO_SMALL ((psa_status_t)-138)

#define PSA_ALG_SHA_256 ((psa_algorithm_t)0x02000009U)

static inline psa_status_t psa_hash_compute(psa_algorithm_t alg, const uint8_t *input,
                                            size_t input_length, uint8_t *hash,
                                            size_t hash_size, size_t *hash_length)
{
    if (hash == NULL || hash_length == NULL || (input == NULL && input_length > 0U))
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }

    if (alg != PSA_ALG_SHA_256)
    {
        *hash_length = 0U;
        return PSA_ERROR_NOT_SUPPORTED;
    }

    if (hash_size < 32U)
    {
        *hash_length = 0U;
        return PSA_ERROR_BUFFER_TOO_SMALL;
    }

    if (mbedtls_sha256(input, input_length, hash, 0) != 0)
    {
        *hash_length = 0U;
        return PSA_ERROR_INVALID_ARGUMENT;
    }

    *hash_length = 32U;
    return PSA_SUCCESS;
}


/* ---- Multi-part hash (SHA-256 only) ------------------------------------- */

typedef struct
{
    mbedtls_sha256_context ctx;
    int active;
} psa_hash_operation_t;

#define PSA_HASH_OPERATION_INIT {{0}, 0}
#define PSA_ERROR_BAD_STATE ((psa_status_t)-137)

static inline psa_status_t psa_hash_setup(psa_hash_operation_t *operation, psa_algorithm_t alg)
{
    if (operation == NULL || operation->active != 0)
    {
        return PSA_ERROR_BAD_STATE;
    }
    if (alg != PSA_ALG_SHA_256)
    {
        return PSA_ERROR_NOT_SUPPORTED;
    }
    mbedtls_sha256_init(&operation->ctx);
    if (mbedtls_sha256_starts(&operation->ctx, 0) != 0)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    operation->active = 1;
    return PSA_SUCCESS;
}

static inline psa_status_t psa_hash_update(psa_hash_operation_t *operation, const uint8_t *input,
                                           size_t input_length)
{
    if (operation == NULL || operation->active == 0)
    {
        return PSA_ERROR_BAD_STATE;
    }
    return (mbedtls_sha256_update(&operation->ctx, input, input_length) == 0)
               ? PSA_SUCCESS
               : PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_hash_finish(psa_hash_operation_t *operation, uint8_t *hash,
                                           size_t hash_size, size_t *hash_length)
{
    if (operation == NULL || operation->active == 0 || hash == NULL || hash_length == NULL)
    {
        return PSA_ERROR_BAD_STATE;
    }
    if (hash_size < 32U)
    {
        return PSA_ERROR_BUFFER_TOO_SMALL;
    }
    const int ret = mbedtls_sha256_finish(&operation->ctx, hash);
    mbedtls_sha256_free(&operation->ctx);
    operation->active = 0;
    *hash_length = (ret == 0) ? 32U : 0U;
    return (ret == 0) ? PSA_SUCCESS : PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_hash_abort(psa_hash_operation_t *operation)
{
    if (operation != NULL && operation->active != 0)
    {
        mbedtls_sha256_free(&operation->ctx);
        operation->active = 0;
    }
    return PSA_SUCCESS;
}

/* ---- AEAD (ChaCha20-Poly1305) ----------------------------------------------
 * Implemented in chachapoly_stub.cpp; declared here so sv2_noise.cpp compiles
 * unchanged on the host. */

typedef uint32_t psa_key_id_t;
typedef uint32_t psa_key_type_t;
typedef uint32_t psa_key_usage_t;

#define PSA_KEY_ID_NULL ((psa_key_id_t)0)
#define PSA_ERROR_NOT_PERMITTED ((psa_status_t)-133)
#define PSA_ERROR_INSUFFICIENT_MEMORY ((psa_status_t)-141)
#define PSA_ERROR_INVALID_SIGNATURE ((psa_status_t)-149)

#define PSA_ALG_CHACHA20_POLY1305 ((psa_algorithm_t)0x05100500U)
#define PSA_KEY_TYPE_CHACHA20 ((psa_key_type_t)0x2004U)

#define PSA_KEY_USAGE_ENCRYPT ((psa_key_usage_t)0x00000100U)
#define PSA_KEY_USAGE_DECRYPT ((psa_key_usage_t)0x00000200U)

typedef struct
{
    psa_key_usage_t usage;
    psa_algorithm_t alg;
    psa_key_type_t type;
    size_t bits;
} psa_key_attributes_t;

#define PSA_KEY_ATTRIBUTES_INIT {0U, 0U, 0U, 0U}

static inline void psa_set_key_usage_flags(psa_key_attributes_t *attr, psa_key_usage_t usage)
{
    attr->usage = usage;
}

static inline void psa_set_key_algorithm(psa_key_attributes_t *attr, psa_algorithm_t alg)
{
    attr->alg = alg;
}

static inline void psa_set_key_type(psa_key_attributes_t *attr, psa_key_type_t type)
{
    attr->type = type;
}

static inline void psa_set_key_bits(psa_key_attributes_t *attr, size_t bits)
{
    attr->bits = bits;
}

psa_status_t psa_import_key(const psa_key_attributes_t *attributes, const uint8_t *data,
                            size_t data_length, psa_key_id_t *key);

psa_status_t psa_destroy_key(psa_key_id_t key);

psa_status_t psa_aead_encrypt(psa_key_id_t key, psa_algorithm_t alg, const uint8_t *nonce,
                              size_t nonce_length, const uint8_t *ad, size_t ad_length,
                              const uint8_t *plaintext, size_t plaintext_length,
                              uint8_t *ciphertext, size_t ciphertext_size,
                              size_t *ciphertext_length);

psa_status_t psa_aead_decrypt(psa_key_id_t key, psa_algorithm_t alg, const uint8_t *nonce,
                              size_t nonce_length, const uint8_t *ad, size_t ad_length,
                              const uint8_t *ciphertext, size_t ciphertext_length,
                              uint8_t *plaintext, size_t plaintext_size,
                              size_t *plaintext_length);

#ifdef __cplusplus
}
#endif
