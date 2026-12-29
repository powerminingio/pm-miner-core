// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file coinbase_info.h
 * @brief What a pool job says about the block being mined, for the status screens
 *
 * The block height (BIP34: the first push of the coinbase scriptSig), the text the pool
 * put in that scriptSig after it (its "tag", shown as Bitaxe shows it) and the network
 * difficulty of the job's nbits. Pure functions over the job's bytes; no state.
 *
 * Coinbase layout read here (Stratum V1 coinb1, Stratum V2 coinbase_tx_prefix):
 *   version(4) | input count(1) | previous outpoint(36) | scriptSig length(varint)
 *   | height push: n(1) + height(n, little-endian) | rest of scriptSig ...
 * The scriptSig continues past the prefix into the extranonce bytes and then into the
 * suffix (coinb2 / coinbase_tx_suffix).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMPool
{

/// Characters kept of the scriptSig text (a 4-line 128x32 screen shows two lines of it).
static constexpr size_t kMaxCoinbaseTagLength = 48U;

/// The job summary the status screens draw.
struct PoolJobSummary
{
    uint32_t block_height;                  ///< BIP34 height; 0 when unknown
    uint32_t nbits;                         ///< Network target, compact; 0 when unknown
    char coinbase_tag[kMaxCoinbaseTagLength]; ///< scriptSig text after the height; "" when none
    /// The coinbase's largest output, in the coin's smallest unit: on a solo pool what the miner
    /// gets for this block (subsidy and fees, after the pool's cut and any dev fund outputs), on
    /// a shared pool what the pool gets. 0 when unknown (a truncated or standard-channel job).
    uint64_t reward_sats;
};

/**
 * @brief Decode the block height and the scriptSig text of a coinbase
 *
 * Non-printable bytes of the text become '.', as Bitaxe shows them; leading and trailing
 * dots are dropped, so a tag padded with binary reads cleanly. The extranonce bytes are
 * skipped when the scriptSig runs past the prefix.
 *
 * @param prefix Coinbase bytes before the extranonce
 * @param prefix_len Length of prefix
 * @param suffix Coinbase bytes after the extranonce; may be nullptr when suffix_len is 0
 * @param suffix_len Length of suffix
 * @param extranonce_len Bytes of extranonce between prefix and suffix
 * @param out Summary whose block_height, coinbase_tag and reward_sats are written (nbits untouched)
 * @return true when the height was found; false leaves height 0 and the tag empty
 */
bool decodeCoinbase(const uint8_t *prefix, size_t prefix_len, const uint8_t *suffix,
                    size_t suffix_len, size_t extranonce_len, PoolJobSummary *out);

/**
 * @brief Network difficulty of a compact target: difficulty-1 target / target
 *
 * @param nbits Compact target from the job
 * @return The difficulty; 0.0 for an invalid or zero target
 */
double networkDifficultyFromNbits(uint32_t nbits);

} // namespace PMPool
