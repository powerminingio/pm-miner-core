// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sha256d.h
 * @brief Bitcoin double SHA-256 and the merkle-root fold, one implementation for the firmware
 *
 * The chip's SHA engine where it has a resumable one (ESP32-S3), checked against PSA Crypto at
 * first use; PSA (software) everywhere else. The pool's work builder, the Stratum V2 code and the
 * A3197 work-header rebuild all use these.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMHelpers
{

static constexpr size_t kSha256Bytes = 32U;

/// out = SHA256(SHA256(data)); false when the hash engine fails or an argument is invalid.
bool doubleSha256(const uint8_t *data, size_t len, uint8_t out[kSha256Bytes]);

/// One piece of a message hashed in parts
struct ByteSpan
{
    const uint8_t *data; ///< May be nullptr when len is 0
    size_t len;
};

/**
 * @brief out = SHA256(SHA256(parts[0] || parts[1] || ...)) without joining the parts
 *
 * Lets a coinbase of any size be hashed straight from where its pieces are kept.
 * @return false when hashing fails or an argument is invalid
 */
bool doubleSha256Parts(const ByteSpan *parts, size_t part_count, uint8_t out[kSha256Bytes]);

/**
 * @brief Fold a coinbase hash over the merkle branches
 *
 * root = coinbase_hash; for each branch: root = dSHA256(root || branch).
 * @return false when hashing fails or an argument is invalid
 */
bool computeMerkleRoot(const uint8_t coinbase_hash[kSha256Bytes],
                       const uint8_t branches[][kSha256Bytes], size_t branch_count,
                       uint8_t merkle_root[kSha256Bytes]);

} // namespace PMHelpers
