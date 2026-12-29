// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_authority.cpp
 * @brief Pool authority public key decoding for Stratum V2 Noise
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/sv2/sv2_authority.h"
#include "helpers/crypto/sha256d.h"

#include <cstring>

namespace PMPool
{
namespace Sv2
{

namespace
{

/// Bitcoin base58 alphabet: no 0, O, I or l, so transcription cannot go wrong.
const char *const kBase58Alphabet =
    "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

/// Largest base58 payload this decoder accepts (key plus checksum, with slack)
constexpr size_t kMaxDecodedBytes = 64U;

/// Longest base58 string that can produce kMaxDecodedBytes
constexpr size_t kMaxBase58Chars = 96U;

/// Length of the reference implementation's key type tag
constexpr size_t kTypeTagBytes = 2U;

/**
 * @brief Map a base58 character to its value
 * @param c Character to map
 * @return Value in [0,57], or -1 when the character is not in the alphabet
 */
int base58Value(char c)
{
    for (int i = 0; i < 58; i++)
    {
        if (kBase58Alphabet[i] == c)
        {
            return i;
        }
    }
    return -1;
}

} // namespace

esp_err_t base58Decode(const char *text, uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (text == nullptr || out == nullptr || out_len == nullptr || out_cap == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t text_len = strnlen(text, kMaxBase58Chars + 1U);
    if (text_len == 0U || text_len > kMaxBase58Chars)
    {
        return ESP_ERR_INVALID_ARG;
    }

    /* Classic base58: repeatedly multiply a big-endian accumulator by 58 and add
     * the next digit. The accumulator is a fixed buffer, so a string that would
     * overflow it is rejected rather than wrapping. */
    uint8_t accumulator[kMaxDecodedBytes] = {};
    size_t high_water = 0U;

    for (size_t i = 0U; i < text_len; i++)
    {
        const int digit = base58Value(text[i]);
        if (digit < 0)
        {
            return ESP_ERR_INVALID_ARG;
        }

        uint32_t carry = static_cast<uint32_t>(digit);
        for (size_t j = 0U; j < kMaxDecodedBytes; j++)
        {
            const size_t idx = kMaxDecodedBytes - 1U - j;
            const uint32_t value = (static_cast<uint32_t>(accumulator[idx]) * 58U) + carry;
            accumulator[idx] = static_cast<uint8_t>(value & 0xFFU);
            carry = value >> 8U;
            if (accumulator[idx] != 0U && j > high_water)
            {
                high_water = j;
            }
        }

        if (carry != 0U)
        {
            return ESP_ERR_NO_MEM;
        }
    }

    // Leading '1' characters encode leading zero bytes.
    size_t leading_zeros = 0U;
    while (leading_zeros < text_len && text[leading_zeros] == kBase58Alphabet[0])
    {
        leading_zeros++;
    }

    // Find the first significant byte of the accumulator.
    size_t first = 0U;
    while (first < kMaxDecodedBytes && accumulator[first] == 0U)
    {
        first++;
    }

    const size_t significant = kMaxDecodedBytes - first;
    const size_t total = leading_zeros + significant;
    if (total > out_cap)
    {
        return ESP_ERR_NO_MEM;
    }

    std::memset(out, 0, leading_zeros);
    if (significant > 0U)
    {
        std::memcpy(out + leading_zeros, &accumulator[first], significant);
    }
    *out_len = total;

    return ESP_OK;
}

esp_err_t decodeAuthorityKey(const char *text, uint8_t out_key[kAuthorityKeyBytes])
{
    if (text == nullptr || out_key == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t decoded[kMaxDecodedBytes] = {};
    size_t decoded_len = 0U;

    const esp_err_t err = base58Decode(text, decoded, sizeof(decoded), &decoded_len);
    if (err != ESP_OK)
    {
        return err;
    }

    // base58-check: the last four bytes are the first four of the double-SHA256
    // of everything before them.
    if (decoded_len < 5U)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t payload_len = decoded_len - 4U;

    uint8_t checksum[32] = {};
    if (!PMHelpers::doubleSha256(decoded, payload_len, checksum))
    {
        return ESP_FAIL;
    }

    if (std::memcmp(checksum, &decoded[payload_len], 4U) != 0)
    {
        return ESP_ERR_INVALID_CRC;
    }

    /* Two payload shapes occur in the wild. The specification describes PUBKEY as
     * the bare 32-byte x-only key, and that is what a hand-made key string
     * contains. The reference implementation's key-utils crate, which is what
     * pools actually publish, prefixes a two-byte little-endian type tag of 1:
     * its own test authority key decodes to 01 00 followed by the 32-byte key.
     * Accept both and reject anything else rather than guessing. */
    if (payload_len == kAuthorityKeyBytes)
    {
        std::memcpy(out_key, decoded, kAuthorityKeyBytes);
        return ESP_OK;
    }

    if (payload_len == (kAuthorityKeyBytes + kTypeTagBytes))
    {
        if (decoded[0] != 0x01U || decoded[1] != 0x00U)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        std::memcpy(out_key, &decoded[kTypeTagBytes], kAuthorityKeyBytes);
        return ESP_OK;
    }

    return ESP_ERR_INVALID_SIZE;
}

} // namespace Sv2
} // namespace PMPool
