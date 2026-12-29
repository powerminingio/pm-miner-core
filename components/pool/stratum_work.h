// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_work.h
 * @brief Mining work construction and share validation for both pool protocols
 *
 * Builds MiningWork from a pool job: Stratum V1 mining.notify parameters, or a
 * Stratum V2 extended/standard job (Sv2Client fills a StratumJob or calls
 * buildMiningWorkFromHeaderFields()). Implements the full pipeline: coinbase
 * assembly, merkle root computation, block header construction, SHA256
 * midstate extraction, and target computation from nbits. Also holds the
 * difficulty/target conversions and nonce validation.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "esp_err.h"
#include <cstdint>
#include <cstddef>

namespace PMPool
{

/// Maximum job ID string length
static constexpr size_t kMaxJobIdLength = PMAsic::kMaxJobIdStringLength;

/// Maximum coinb1 binary size (the transaction head up to extranonce1; small on every pool)
static constexpr size_t kMaxCoinbase1Size = 512;

/// Maximum coinb2 binary size: the payout outputs. OCEAN (TIDES) and P2Pool pay many
/// miners in the coinbase, so this is half the 64 KB V1 line, not a typical size.
static constexpr size_t kMaxCoinbase2Size = 32768;
static_assert(kMaxCoinbase2Size <= PMAsic::kWorkCoinbaseSuffixExtMax,
              "a coinb2 the pool takes must fit the work's external suffix");

/// Maximum merkle branches (Bitcoin practical limit)
static constexpr size_t kMaxMerkleBranches = 16;

/**
 * @brief Pool job data in Stratum V1 form
 *
 * Parsed from mining.notify by the V1 client, or filled from a
 * NewExtendedMiningJob by the V2 client. All binary fields are stored as raw
 * bytes (decoded from hex for V1).
 */
struct StratumJob
{
    char job_id[kMaxJobIdLength];                    ///< Original job ID string
    uint8_t prevhash[32];                            ///< Previous block hash (32 bytes)
    uint8_t coinb1[kMaxCoinbase1Size];               ///< Coinbase part 1 (binary)
    size_t coinb1_len;                               ///< Coinbase part 1 length
    /// Coinbase part 2 (binary). It can be tens of KB, so it stays in the producer's
    /// storage, which must hold it unchanged while work is built from the job.
    const uint8_t *coinb2;
    size_t coinb2_len;                               ///< Coinbase part 2 length
    uint8_t merkle_branches[kMaxMerkleBranches][32]; ///< Merkle branch hashes
    size_t merkle_branch_count;                      ///< Number of merkle branches
    uint32_t version;                                ///< Block version
    uint32_t nbits;                                  ///< Compact target
    uint32_t ntime;                                  ///< Block timestamp
    bool clean_jobs;                                 ///< Discard previous jobs
};

/**
 * @brief Build MiningWork from a StratumJob and pool parameters
 *
 * Full pipeline:
 *   1. coinb1 + extranonce1 + extranonce2 + coinb2 -> coinbase transaction
 *   2. double-SHA256(coinbase) -> coinbase hash
 *   3. coinbase_hash + merkle_branches -> merkle root
 *   4. version + prevhash + merkle_root + ntime + nbits + nonce(0) -> 80-byte header
 *   5. SHA256_transform(header[0:64]) -> midstate
 *   6. header[64:76] -> data (12 bytes, nonce excluded)
 *   7. nbits -> target (32 bytes)
 *
 * @param job Parsed stratum job data
 * @param extranonce1_hex Extranonce1 hex string from pool subscription
 * @param extranonce2 Extranonce2 byte array (exactly extranonce2_size bytes used)
 * @param extranonce2_size Extranonce2 size in bytes (from pool)
 * @param pool_difficulty Current pool difficulty
 * @param out_work Output MiningWork structure
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t buildMiningWork(const StratumJob &job, const char *extranonce1_hex,
                          const uint8_t *extranonce2, int extranonce2_size, double pool_difficulty,
                          PMAsic::MiningWork *out_work);

/**
 * @brief Compute target hash from nbits compact format
 *
 * Converts Bitcoin compact target representation to a 32-byte
 * big-endian target hash.
 *
 * @param nbits Compact target from block header
 * @param target Output 32-byte target (big-endian)
 */
void nbitsToTarget(uint32_t nbits, uint8_t target[32]);

/**
 * @brief True when a block hash is at or below a target
 *
 * @param hash Double-SHA256 digest as computed (little-endian, byte 31 most significant)
 * @param target Big-endian target, as nbitsToTarget() writes it
 */
bool hashMeetsTarget(const uint8_t hash[32], const uint8_t target[32]);

/**
 * @brief Build MiningWork directly from finished block-header fields
 *
 * The header-assembly half of buildMiningWork(): everything from the 80-byte
 * header onward, with no coinbase or merkle stage. Stratum V2 standard channels
 * receive a precomputed merkle root and use this directly; buildMiningWork()
 * calls it once it has derived the merkle root itself, so there is exactly one
 * header assembly path.
 *
 * Does not populate extranonce2 or the coinbase rebuild context: a caller with
 * extranonce space fills those in afterwards.
 *
 * @param version Block header version
 * @param prevhash_header Previous block hash, already in block-header byte order
 * @param merkle_root Merkle root in natural SHA256 output byte order
 * @param ntime Block timestamp
 * @param nbits Compact network target
 * @param pool_difficulty Share difficulty used to derive MiningWork::target
 * @param job_id_str Pool's job identifier as text
 * @param out_work Output MiningWork structure
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t buildMiningWorkFromHeaderFields(uint32_t version, const uint8_t prevhash_header[32],
                                          const uint8_t merkle_root[32], uint32_t ntime,
                                          uint32_t nbits, double pool_difficulty,
                                          const char *job_id_str, PMAsic::MiningWork *out_work);

/**
 * @brief Convert a share target to the equivalent integer difficulty
 *
 * Computes floor(diff1_target / target) with the same exact 256-bit integer
 * arithmetic used for per-share difficulty, so no floating point is involved.
 * Stratum V2 sets targets directly and never sends a difficulty, but the ASIC
 * ticket-mask logic is driven by a scalar difficulty.
 *
 * @param target 32-byte big-endian target
 * @return Integer difficulty, saturating at UINT32_MAX
 */
uint32_t targetToDifficulty(const uint8_t target[32]);

/**
 * @brief Compute pool share target from pool difficulty
 *
 * Computes target = diff1_target / pool_difficulty where diff1_target is
 * 0x00000000FFFF0000...0 (the Bitcoin difficulty-1 target).
 *
 * @param difficulty Pool difficulty from mining.set_difficulty
 * @param target Output 32-byte target (big-endian)
 */
void difficultyToTarget(double difficulty, uint8_t target[32]);

/**
 * @brief Diagnostic detail from one validateNonce() call
 *
 * Filled when validateNonce() is given a trace pointer. The mining coordinator
 * reads only the hash (block-target check, exact best-share difficulty); the
 * comparison fields are for debugging.
 */
struct NonceValidationTrace
{
    uint32_t effective_version; ///< Header version after applying the rolled version bits
    uint8_t hash[32];           ///< Double-SHA256 of the header, digest byte order
    bool meets_target;          ///< Same result validateNonce() returns
    uint8_t first_diff_index;   ///< First big-endian byte where hash and target differ, 0xFF if equal
    uint8_t hash_cmp_byte;      ///< Hash byte at first_diff_index
    uint8_t target_cmp_byte;    ///< Target byte at first_diff_index
};

/**
 * @brief Exact share difficulty of a block hash, without the uint32 ceiling
 *
 * floor(diff1_target / hash) as uint64. validateNonce() reports difficulty as
 * uint32 and therefore saturates at ~4.29 G; use this on
 * NonceValidationTrace::hash when the full value matters (best-share tracking).
 *
 * @param hash Double-SHA256 block hash in digest byte order (little-endian value)
 * @return Difficulty, UINT64_MAX for an all-zero hash, 0 for nullptr
 */
uint64_t hashToDifficulty64(const uint8_t hash[32]);

/// BIP320 version bits a device may roll: the mask V1 asks for in mining.configure
/// and V2 applies when a job allows rolling
static constexpr uint32_t kBip320VersionRollingMask = 0x1FFFE000UL;

/**
 * @brief Place an ASIC's packed version bits under the rolling mask (BIP 310/320)
 *
 * The chip reports the rolled bits packed from bit 0; they belong at the mask's
 * lowest set bit: (bits << ctz(mask)) & mask.
 *
 * @param version_bits Rolled bits as the ASIC reports them
 * @param version_mask Rolling mask in force (0 if disabled)
 * @return The rolled bits in header position; 0 when the mask is 0
 */
uint32_t rolledVersionBits(uint16_t version_bits, uint32_t version_mask);

/**
 * @brief Header version after rolling: (base & ~mask) | rolledVersionBits(bits, mask)
 *
 * Applies even when the bits are 0 (the ASIC chose to zero them).
 *
 * @param base_version Job version
 * @param version_bits Rolled bits as the ASIC reports them
 * @param version_mask Rolling mask in force (0 if disabled)
 * @return The effective version; base_version when the mask is 0
 */
uint32_t applyRolledVersionBits(uint32_t base_version, uint16_t version_bits,
                                uint32_t version_mask);

/**
 * @brief Validate a nonce against the pool target
 *
 * Reconstructs the 80-byte block header with the given nonce (and optional
 * rolled version), double-SHA256 hashes it, and checks if hash <= target.
 *
 * @param work Mining work containing prevhash, merkle_root, version, ntime, nbits, target
 * @param nonce Found nonce to validate
 * @param version_bits Rolled version bits from ASIC (0 if no version rolling)
 * @param version_mask Version rolling mask (0 if disabled)
 * @param out_difficulty Optional output for exact nonce difficulty
 *        floor(diff1_target / hash) computed from reconstructed block hash
 * @return true if hash meets pool difficulty target
 */
bool validateNonce(const PMAsic::MiningWork &work, uint32_t nonce, uint16_t version_bits = 0,
                   uint32_t version_mask = 0, uint32_t *out_difficulty = nullptr,
                   NonceValidationTrace *out_trace = nullptr);

/**
 * @brief Reverse the byte order within each 4-byte word of a buffer
 *
 * Stratum V1 sends prevhash with every 4-byte word byte-swapped relative to the
 * block header. buildMiningWork() undoes that internally, so a caller holding a
 * hash already in block-header order (Stratum V2 does) must pre-apply this to
 * cancel it out. The transform is its own inverse.
 *
 * @param data Buffer to transform in place
 * @param len Buffer length, must be a multiple of 4
 */
void swapStratumWordOrder(uint8_t *data, size_t len);

/**
 * @brief Decode hex string to binary bytes
 *
 * @param hex Hex string (must have even length)
 * @param out Output buffer
 * @param out_len Output buffer size
 * @return Number of bytes decoded, or -1 on error
 */
int hexDecode(const char *hex, uint8_t *out, size_t out_len);

/**
 * @brief Decode hex text that is not NUL-terminated (a span of a received line)
 *
 * @param hex Hex characters
 * @param hex_len Number of characters (must be even)
 * @param out Output buffer
 * @param out_len Output buffer size
 * @return Number of bytes decoded, or -1 on error
 */
int hexDecodeSpan(const char *hex, size_t hex_len, uint8_t *out, size_t out_len);

/**
 * @brief Encode binary bytes to hex string (lowercase, null-terminated)
 *
 * @param data Input bytes
 * @param len Number of bytes
 * @param hex_out Output buffer (must be at least len*2 + 1 bytes)
 */
void hexEncode(const uint8_t *data, size_t len, char *hex_out);

/**
 * @brief Add one to a big-endian counter (extranonce2 rolling)
 *
 * The carry runs from the last byte towards the first and wraps to zero after
 * all-0xFF. A zero length leaves the counter unchanged.
 *
 * @param counter Counter bytes, most significant first
 * @param len Number of bytes that roll
 */
void incrementBigEndianCounter(uint8_t *counter, size_t len);

} // namespace PMPool
