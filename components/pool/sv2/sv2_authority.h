// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_authority.h
 * @brief Pool authority public key decoding for Stratum V2 Noise
 *
 * A Stratum V2 pool publishes its authority public key as a base58-check string,
 * carried in the mining URL. The Noise handshake verifies the server's
 * certificate against that key, which is what stops a man in the middle from
 * redirecting hashrate to a different pool.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"

namespace PMPool
{
namespace Sv2
{

/// Length of an x-only secp256k1 public key (BIP340)
static constexpr size_t kAuthorityKeyBytes = 32U;

/**
 * @brief Decode a base58-check encoded authority public key
 *
 * Verifies the 4-byte double-SHA256 checksum. Accepts both payload shapes seen
 * in practice: the bare 32-byte x-only key the specification describes, and the
 * reference implementation's form, which prefixes a two-byte little-endian type
 * tag of 1.
 *
 * @param text Base58-check string
 * @param out_key Receives the 32-byte x-only public key
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on a null argument,
 *         ESP_ERR_INVALID_SIZE when the payload is not 32 bytes,
 *         ESP_ERR_INVALID_CRC when the checksum does not match
 */
esp_err_t decodeAuthorityKey(const char *text, uint8_t out_key[kAuthorityKeyBytes]);

/**
 * @brief Decode a base58 string into bytes
 *
 * Exposed for testing; callers normally want decodeAuthorityKey().
 *
 * @param text Base58 string
 * @param out Destination buffer
 * @param out_cap Capacity of out
 * @param out_len Receives the decoded byte count
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on an invalid character,
 *         ESP_ERR_NO_MEM when the result does not fit
 */
esp_err_t base58Decode(const char *text, uint8_t *out, size_t out_cap, size_t *out_len);

} // namespace Sv2
} // namespace PMPool
