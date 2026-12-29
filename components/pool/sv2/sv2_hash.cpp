// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_hash.cpp
 * @brief SHA-256 helpers for the Stratum V2 Noise handshake
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/sv2/sv2_hash.h"

#include <cstring>

// PSA Crypto on ESP-IDF 6.x / Mbed TLS v4, matching the rest of the pool code.
#include "psa/crypto.h"

namespace PMPool
{
namespace Sv2
{

namespace
{

/// Largest single buffer the concatenating helper will stage
constexpr size_t kConcatScratchBytes = 256U;

} // namespace

bool sha256(const uint8_t *data, size_t len, uint8_t out[kSha256Bytes])
{
    if (out == nullptr || (data == nullptr && len > 0U))
    {
        return false;
    }

    size_t hash_len = 0U;
    const psa_status_t status =
        psa_hash_compute(PSA_ALG_SHA_256, data, len, out, kSha256Bytes, &hash_len);

    return (status == PSA_SUCCESS) && (hash_len == kSha256Bytes);
}

bool sha256Concat(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                  uint8_t out[kSha256Bytes])
{
    if (out == nullptr)
    {
        return false;
    }
    if ((a_len + b_len) > kConcatScratchBytes)
    {
        return false;
    }

    uint8_t scratch[kConcatScratchBytes];
    if (a_len > 0U)
    {
        if (a == nullptr)
        {
            return false;
        }
        std::memcpy(scratch, a, a_len);
    }
    if (b_len > 0U)
    {
        if (b == nullptr)
        {
            return false;
        }
        std::memcpy(&scratch[a_len], b, b_len);
    }

    return sha256(scratch, a_len + b_len, out);
}

bool hmacSha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len,
                uint8_t out[kSha256Bytes])
{
    if (out == nullptr || (key == nullptr && key_len > 0U) || (data == nullptr && data_len > 0U))
    {
        return false;
    }
    if (data_len > kConcatScratchBytes)
    {
        return false;
    }

    // RFC 2104: keys longer than the block are hashed down first.
    uint8_t block_key[kSha256BlockBytes] = {};
    if (key_len > kSha256BlockBytes)
    {
        uint8_t hashed[kSha256Bytes] = {};
        if (!sha256(key, key_len, hashed))
        {
            return false;
        }
        std::memcpy(block_key, hashed, sizeof(hashed));
    }
    else if (key_len > 0U)
    {
        std::memcpy(block_key, key, key_len);
    }

    uint8_t inner_pad[kSha256BlockBytes];
    uint8_t outer_pad[kSha256BlockBytes];
    for (size_t i = 0U; i < kSha256BlockBytes; i++)
    {
        inner_pad[i] = static_cast<uint8_t>(block_key[i] ^ 0x36U);
        outer_pad[i] = static_cast<uint8_t>(block_key[i] ^ 0x5CU);
    }

    uint8_t inner_hash[kSha256Bytes] = {};
    if (!sha256Concat(inner_pad, sizeof(inner_pad), data, data_len, inner_hash))
    {
        return false;
    }

    return sha256Concat(outer_pad, sizeof(outer_pad), inner_hash, sizeof(inner_hash), out);
}

bool noiseHkdf2(const uint8_t chaining_key[kSha256Bytes], const uint8_t *input, size_t input_len,
                uint8_t out1[kSha256Bytes], uint8_t out2[kSha256Bytes])
{
    if (chaining_key == nullptr || out1 == nullptr || out2 == nullptr)
    {
        return false;
    }

    uint8_t temp_key[kSha256Bytes] = {};
    if (!hmacSha256(chaining_key, kSha256Bytes, input, input_len, temp_key))
    {
        return false;
    }

    const uint8_t one = 0x01U;
    if (!hmacSha256(temp_key, sizeof(temp_key), &one, 1U, out1))
    {
        return false;
    }

    uint8_t second_input[kSha256Bytes + 1U] = {};
    std::memcpy(second_input, out1, kSha256Bytes);
    second_input[kSha256Bytes] = 0x02U;

    return hmacSha256(temp_key, sizeof(temp_key), second_input, sizeof(second_input), out2);
}

} // namespace Sv2
} // namespace PMPool
