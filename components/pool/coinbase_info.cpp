// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file coinbase_info.cpp
 * @brief Block height, scriptSig text and network difficulty of a pool job
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/coinbase_info.h"

#include <cmath>
#include <cstring>

namespace PMPool
{

namespace
{

/// version(4) + input count(1) + previous outpoint hash(32) and index(4).
static constexpr size_t kScriptSigLengthOffset = 41U;
/// A BIP34 height push is 1 to 4 bytes for every height a pool will send (up to 2^31).
static constexpr uint8_t kMaxHeightPushBytes = 4U;
/// Single-byte varint only: a coinbase scriptSig is at most 100 bytes (consensus).
static constexpr uint8_t kMaxSingleByteVarint = 0xFCU;

bool isPrintable(uint8_t byte)
{
    return (byte >= 0x20U) && (byte <= 0x7EU);
}

/// Byte i of the scriptSig text: from the prefix, then (after the extranonce) the suffix.
bool tagByte(const uint8_t *prefix, size_t prefix_len, size_t text_start, const uint8_t *suffix,
             size_t suffix_len, size_t extranonce_len, size_t index, uint8_t *out)
{
    const size_t in_prefix = prefix_len - text_start;
    if (index < in_prefix)
    {
        *out = prefix[text_start + index];
        return true;
    }
    const size_t after_prefix = index - in_prefix;
    if (after_prefix < extranonce_len)
    {
        return false; // extranonce bytes: not part of the tag
    }
    const size_t in_suffix = after_prefix - extranonce_len;
    if ((suffix == nullptr) || (in_suffix >= suffix_len))
    {
        return false;
    }
    *out = suffix[in_suffix];
    return true;
}

/** A Bitcoin varint at @p data[*at], within @p len; false past the end. */
bool readVarint(const uint8_t *data, size_t len, size_t *at, uint64_t *out)
{
    if (*at >= len)
    {
        return false;
    }
    const uint8_t first = data[*at];
    const size_t width = (first < 0xFDU) ? 0U : ((first == 0xFDU) ? 2U : ((first == 0xFEU) ? 4U : 8U));
    if ((width == 0U) || ((len - *at - 1U) < width))
    {
        *out = first;
        *at += 1U;
        return width == 0U;
    }
    uint64_t v = 0U;
    for (size_t i = 0U; i < width; i++)
    {
        v |= static_cast<uint64_t>(data[*at + 1U + i]) << (8U * i);
    }
    *out = v;
    *at += 1U + width;
    return true;
}

/**
 * The largest output of a coinbase whose outputs start at @p suffix[at] (after the input's
 * sequence): 0 unless every output lies inside the suffix.
 */
uint64_t largestOutput(const uint8_t *suffix, size_t suffix_len, size_t at)
{
    uint64_t count = 0U;
    if (!readVarint(suffix, suffix_len, &at, &count) || (count == 0U))
    {
        return 0U;
    }
    uint64_t largest = 0U;
    for (uint64_t o = 0U; o < count; o++)
    {
        if ((suffix_len - at) < 8U)
        {
            return 0U;
        }
        uint64_t value = 0U;
        for (size_t i = 0U; i < 8U; i++)
        {
            value |= static_cast<uint64_t>(suffix[at + i]) << (8U * i);
        }
        at += 8U;
        uint64_t script_len = 0U;
        if (!readVarint(suffix, suffix_len, &at, &script_len) || (script_len > (suffix_len - at)))
        {
            return 0U;
        }
        at += static_cast<size_t>(script_len);
        largest = (value > largest) ? value : largest;
    }
    return largest;
}

} // namespace

bool decodeCoinbase(const uint8_t *prefix, size_t prefix_len, const uint8_t *suffix,
                    size_t suffix_len, size_t extranonce_len, PoolJobSummary *out)
{
    if (out == nullptr)
    {
        return false;
    }
    out->block_height = 0U;
    out->coinbase_tag[0] = '\0';
    out->reward_sats = 0U;
    if ((prefix == nullptr) || (prefix_len < (kScriptSigLengthOffset + 2U)))
    {
        return false;
    }

    const uint8_t script_len = prefix[kScriptSigLengthOffset];
    const uint8_t push_len = prefix[kScriptSigLengthOffset + 1U];
    const size_t height_start = kScriptSigLengthOffset + 2U;
    if ((script_len > kMaxSingleByteVarint) || (push_len == 0U) || (push_len > kMaxHeightPushBytes) ||
        (static_cast<size_t>(push_len) + 1U > static_cast<size_t>(script_len)) ||
        ((height_start + push_len) > prefix_len))
    {
        return false;
    }

    uint32_t height = 0U;
    for (uint8_t i = 0U; i < push_len; i++)
    {
        height |= static_cast<uint32_t>(prefix[height_start + i]) << (8U * static_cast<uint32_t>(i));
    }
    out->block_height = height;

    // The scriptSig after the height push, extranonce bytes excluded, printable or '.'.
    const size_t text_start = height_start + push_len;
    const size_t text_len = static_cast<size_t>(script_len) - 1U - static_cast<size_t>(push_len);
    char text[kMaxCoinbaseTagLength] = {};
    size_t written = 0U;
    for (size_t i = 0U; (i < text_len) && (written < (kMaxCoinbaseTagLength - 1U)); i++)
    {
        uint8_t byte = 0U;
        if (!tagByte(prefix, prefix_len, text_start, suffix, suffix_len, extranonce_len, i, &byte))
        {
            continue;
        }
        text[written] = isPrintable(byte) ? static_cast<char>(byte) : '.';
        written++;
    }

    size_t first = 0U;
    while ((first < written) && ((text[first] == '.') || (text[first] == ' ')))
    {
        first++;
    }
    size_t last = written;
    while ((last > first) && ((text[last - 1U] == '.') || (text[last - 1U] == ' ')))
    {
        last--;
    }
    const size_t kept = last - first;
    if (kept > 0U)
    {
        std::memcpy(out->coinbase_tag, &text[first], kept);
    }
    out->coinbase_tag[kept] = '\0';

    // The outputs follow the scriptSig's last bytes and the input's 4-byte sequence, in the
    // suffix: the scriptSig runs from the prefix through the extranonce into it.
    const size_t script_in_prefix = prefix_len - (kScriptSigLengthOffset + 1U);
    const size_t script_before_suffix = script_in_prefix + extranonce_len;
    if ((suffix != nullptr) && (script_before_suffix <= static_cast<size_t>(script_len)))
    {
        const size_t outputs_at = (static_cast<size_t>(script_len) - script_before_suffix) + 4U;
        if (outputs_at <= suffix_len)
        {
            out->reward_sats = largestOutput(suffix, suffix_len, outputs_at);
        }
    }
    return true;
}

double networkDifficultyFromNbits(uint32_t nbits)
{
    const uint32_t exponent = nbits >> 24U;
    const uint32_t mantissa = nbits & 0x007FFFFFU;
    if ((mantissa == 0U) || ((nbits & 0x00800000U) != 0U))
    {
        return 0.0;
    }
    // difficulty-1 target is 0xFFFF * 256^(0x1D - 3).
    const double ratio = 65535.0 / static_cast<double>(mantissa);
    return ratio * std::pow(256.0, static_cast<double>(0x1D) - static_cast<double>(exponent));
}

} // namespace PMPool
