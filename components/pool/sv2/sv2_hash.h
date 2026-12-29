// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_hash.h
 * @brief SHA-256 helpers for the Stratum V2 Noise handshake
 *
 * Small wrappers over the PSA hash API plus the HMAC and HKDF constructions the
 * Noise protocol needs. Building HMAC directly on top of the hash primitive
 * avoids importing a PSA key for every derivation step, which matters because
 * the handshake derives several keys in a row.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMPool
{
namespace Sv2
{

/// SHA-256 digest length
static constexpr size_t kSha256Bytes = 32U;

/// SHA-256 block length, the HMAC key padding width
static constexpr size_t kSha256BlockBytes = 64U;

/**
 * @brief Compute SHA-256 over one buffer
 *
 * @param data Input bytes
 * @param len Input length
 * @param out Receives the 32-byte digest
 * @return true on success
 */
bool sha256(const uint8_t *data, size_t len, uint8_t out[kSha256Bytes]);

/**
 * @brief Compute SHA-256 over two concatenated buffers
 *
 * Saves a scratch copy for the very common `H(h || data)` pattern.
 *
 * @param a First input, may be null when a_len is 0
 * @param a_len First input length
 * @param b Second input, may be null when b_len is 0
 * @param b_len Second input length
 * @param out Receives the 32-byte digest
 * @return true on success
 */
bool sha256Concat(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                  uint8_t out[kSha256Bytes]);

/**
 * @brief Compute HMAC-SHA256
 *
 * @param key HMAC key
 * @param key_len Key length
 * @param data Message bytes, may be null when data_len is 0
 * @param data_len Message length
 * @param out Receives the 32-byte MAC
 * @return true on success
 */
bool hmacSha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len,
                uint8_t out[kSha256Bytes]);

/**
 * @brief Noise HKDF with two outputs
 *
 * temp = HMAC(chaining_key, input); out1 = HMAC(temp, 0x01);
 * out2 = HMAC(temp, out1 || 0x02).
 *
 * @param chaining_key 32-byte chaining key
 * @param input Input key material, may be null when input_len is 0
 * @param input_len Input key material length
 * @param out1 Receives the first output
 * @param out2 Receives the second output
 * @return true on success
 */
bool noiseHkdf2(const uint8_t chaining_key[kSha256Bytes], const uint8_t *input, size_t input_len,
                uint8_t out1[kSha256Bytes], uint8_t out2[kSha256Bytes]);

} // namespace Sv2
} // namespace PMPool
