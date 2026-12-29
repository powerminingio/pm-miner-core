// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_work.cpp
 * @brief Stratum V1 Work Construction implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "stratum_work.h"
#include "esp_log.h"
#include "helpers/crypto/sha256d.h"
#include <cstring>
#include <cstdio>
#include <cmath>
#include <limits>
#include <type_traits>

static const char *const TAG = "StratumWork";

namespace PMPool
{

/// Largest extranonce1 (V1) or extranonce prefix (V2) a coinbase is built with
static constexpr size_t kMaxExtranonce1Bytes = 32U;

// ============================================================================
// Hex Utilities
// ============================================================================

static int hexCharToNibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int hexDecode(const char *hex, uint8_t *out, size_t out_len)
{
    if (hex == nullptr || out == nullptr)
    {
        return -1;
    }
    return hexDecodeSpan(hex, strlen(hex), out, out_len);
}

int hexDecodeSpan(const char *hex, size_t hex_len, uint8_t *out, size_t out_len)
{
    if (hex == nullptr || out == nullptr)
    {
        return -1;
    }

    if (hex_len % 2 != 0)
    {
        return -1;
    }

    size_t byte_count = hex_len / 2;
    if (byte_count > out_len)
    {
        return -1;
    }

    for (size_t i = 0; i < byte_count; i++)
    {
        int hi = hexCharToNibble(hex[i * 2]);
        int lo = hexCharToNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
        {
            return -1;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }

    return static_cast<int>(byte_count);
}

void hexEncode(const uint8_t *data, size_t len, char *hex_out)
{
    static const char K_HEX_CHARS[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++)
    {
        hex_out[i * 2] = K_HEX_CHARS[(data[i] >> 4) & 0x0F];
        hex_out[i * 2 + 1] = K_HEX_CHARS[data[i] & 0x0F];
    }
    hex_out[len * 2] = '\0';
}

// ============================================================================
// SHA256 Internals (for midstate extraction)
// ============================================================================

static const uint32_t K_SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static const uint32_t K_SHA256_H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

static inline uint32_t rotr32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static inline uint32_t readBE32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

static inline void writeBE32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

static inline void writeLE32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

/// SHA256 compression function: process one 64-byte block
static void sha256Transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];

    // Prepare message schedule from big-endian input words
    for (int i = 0; i < 16; i++)
    {
        w[i] = readBE32(block + i * 4);
    }
    for (int i = 16; i < 64; i++)
    {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; i++)
    {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + K_SHA256_K[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

/**
 * @brief Compute SHA256 midstate from first 64 bytes of block header
 *
 * Returns the internal SHA256 state after processing one 64-byte block.
 * Output is 32 bytes in big-endian word order (natural SHA256 state).
 */
static void sha256Midstate(const uint8_t data[64], uint8_t midstate[32])
{
    uint32_t state[8];
    memcpy(state, K_SHA256_H0, sizeof(state));
    sha256Transform(state, data);

    for (int i = 0; i < 8; i++)
    {
        writeBE32(midstate + i * 4, state[i]);
    }
}

// Double SHA-256 and the merkle fold: PMHelpers (helpers/crypto/sha256d.h), shared with Stratum V2
// and the A3197 work-header rebuild.

// ============================================================================
// Byte-Order Utilities
// ============================================================================

/**
 * @brief Swap endianness within each 4-byte word of a buffer
 *
 * Stratum V1 sends prevhash with each 32-bit word byte-swapped relative to
 * the block header format. This function reverses that transformation.
 *
 * Example: [AB CD EF 01  23 45 67 89] → [01 EF CD AB  89 67 45 23]
 */
static void swapEndianWords(uint8_t *data, size_t len)
{
    for (size_t i = 0; i + 3 < len; i += 4)
    {
        uint32_t word;
        memcpy(&word, data + i, 4);
        word = __builtin_bswap32(word);
        memcpy(data + i, &word, 4);
    }
}

// ============================================================================
// Work Construction Pipeline
// ============================================================================

/**
 * @brief Build 80-byte block header
 *
 * Layout:
 *   [0:4]   version     (little-endian uint32)
 *   [4:36]  prevhash    (32 bytes, as received from pool)
 *   [36:68] merkle_root (32 bytes)
 *   [68:72] ntime       (little-endian uint32)
 *   [72:76] nbits       (little-endian uint32)
 *   [76:80] nonce       (4 bytes, zeroed — ASIC varies this)
 */
static void buildBlockHeader(uint32_t version, const uint8_t prevhash[32],
                             const uint8_t merkle_root[32], uint32_t ntime, uint32_t nbits,
                             uint8_t header[80])
{
    writeLE32(header + 0, version);
    memcpy(header + 4, prevhash, 32);
    memcpy(header + 36, merkle_root, 32);
    writeLE32(header + 68, ntime);
    writeLE32(header + 72, nbits);
    memset(header + 76, 0, 4); // nonce = 0
}

// ============================================================================
// Public API
// ============================================================================

void nbitsToTarget(uint32_t nbits, uint8_t target[32])
{
    memset(target, 0, 32);

    // Mirror Bitcoin Core SetCompact() exactly.
    uint32_t n_size = (nbits >> 24) & 0xFF;
    uint32_t n_word = nbits & 0x007FFFFF;

    // Negative flag (bit 23 set) → target is zero
    if (nbits & 0x00800000)
    {
        return;
    }

    // Zero mantissa → target is zero
    if (n_word == 0)
    {
        return;
    }

    // Overflow check (mirrors Bitcoin Core):
    // value overflows 256 bits when n_size is too large for the mantissa
    bool overflow = (n_word != 0) && ((n_size > 34) || (n_word > 0xFF && n_size > 33) ||
                                      (n_word > 0xFFFF && n_size > 32));
    if (overflow)
    {
        return;
    }

    // Place 3-byte mantissa at byte position determined by n_size.
    // target = n_word * 256^(n_size - 3)
    if (n_size < 3)
    {
        // Right-shift
        n_word >>= 8 * (3 - n_size);
        if (n_word == 0)
            return;
        target[31] = static_cast<uint8_t>(n_word & 0xFF);
        target[30] = static_cast<uint8_t>((n_word >> 8) & 0xFF);
        target[29] = static_cast<uint8_t>((n_word >> 16) & 0xFF);
    }
    else
    {
        // Left-shift: place 3-byte mantissa starting at byte (32 - n_size)
        int start = 32 - static_cast<int>(n_size);
        if (start >= 0 && start < 32)
        {
            target[start] = static_cast<uint8_t>((n_word >> 16) & 0xFF);
        }
        if (start + 1 >= 0 && start + 1 < 32)
        {
            target[start + 1] = static_cast<uint8_t>((n_word >> 8) & 0xFF);
        }
        if (start + 2 >= 0 && start + 2 < 32)
        {
            target[start + 2] = static_cast<uint8_t>(n_word & 0xFF);
        }
    }
}

/**
 * @brief Right-shift a big-endian 256-bit integer by n bits, in place
 */
static void bigRightShift(uint8_t buf[32], int n)
{
    if (n <= 0)
        return;
    int byte_shift = n / 8;
    int bit_shift = n % 8;

    // Shift by whole bytes first
    if (byte_shift > 0)
    {
        for (int i = 31; i >= 0; i--)
        {
            buf[i] = (i - byte_shift >= 0) ? buf[i - byte_shift] : 0;
        }
    }

    // Shift remaining bits
    if (bit_shift > 0)
    {
        for (int i = 31; i >= 0; i--)
        {
            uint8_t prev = (i > 0) ? buf[i - 1] : 0;
            buf[i] = (buf[i] >> bit_shift) | (prev << (8 - bit_shift));
        }
    }
}

/**
 * @brief Left-shift a big-endian buffer by n bits, in place
 *
 * @param buf  Big-endian byte array
 * @param len  Buffer length
 * @param n    Number of bits to shift
 */
static void bigLeftShift(uint8_t *buf, int len, int n)
{
    if (n <= 0)
        return;
    int byte_shift = n / 8;
    int bit_shift = n % 8;

    if (byte_shift > 0)
    {
        for (int i = 0; i < len; i++)
        {
            buf[i] = (i + byte_shift < len) ? buf[i + byte_shift] : 0;
        }
    }

    if (bit_shift > 0)
    {
        for (int i = 0; i < len; i++)
        {
            uint8_t next = (i + 1 < len) ? buf[i + 1] : 0;
            buf[i] = (buf[i] << bit_shift) | (next >> (8 - bit_shift));
        }
    }
}

/**
 * @brief Long-divide a big-endian numerator by a uint64_t divisor
 *
 * @param num      Numerator bytes (big-endian), length num_len
 * @param num_len  Numerator byte count
 * @param divisor  64-bit divisor
 * @param quot     Output quotient (big-endian), length quot_len
 * @param quot_len Quotient byte count
 */
static void bigDivide(const uint8_t *num, int num_len, uint64_t divisor, uint8_t *quot,
                      int quot_len)
{
    memset(quot, 0, static_cast<size_t>(quot_len));
    uint64_t remainder = 0;

    for (int i = 0; i < num_len; i++)
    {
        remainder = (remainder << 8) | num[i];
        uint8_t q = static_cast<uint8_t>(remainder / divisor);
        remainder = remainder % divisor;
        if (i < quot_len)
        {
            quot[i] = q;
        }
    }
}

void difficultyToTarget(double difficulty, uint8_t target[32])
{
    memset(target, 0, 32);

    if (difficulty <= 0.0)
    {
        memset(target, 0xFF, 32);
        return;
    }

    // Exact computation: target = floor(diff1 / difficulty)
    //
    // Decompose difficulty into exact integer parts using frexp():
    //   difficulty = mantissa * 2^shift
    // where mantissa is a 53-bit integer (no precision loss).
    //
    // Then: target = floor(diff1 / (mantissa * 2^shift))
    //
    // Case A (shift >= 0): target = floor(floor(diff1 / mantissa) >> shift)
    // Case B (shift < 0):  target = floor((diff1 << -shift) / mantissa)

    // Extract mantissa and exponent from IEEE 754 double
    int exp;
    double frac = frexp(difficulty, &exp);
    // frac is in [0.5, 1.0), so frac * 2^53 is a 53-bit integer
    uint64_t mantissa = static_cast<uint64_t>(frac * 9007199254740992.0); // 2^53
    int shift = exp - 53; // difficulty = mantissa * 2^shift

    // Strip trailing zero bits from mantissa to reduce shift magnitude
    if (mantissa != 0)
    {
        int tz = __builtin_ctzll(mantissa);
        mantissa >>= tz;
        shift += tz;
    }

    if (mantissa == 0)
    {
        memset(target, 0xFF, 32);
        return;
    }

    // diff1 = 0x00000000FFFF0000...00 (32 bytes big-endian)
    static const uint8_t K_DIFF1[32] = {0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    if (shift >= 0)
    {
        // target = floor(diff1 / mantissa) >> shift
        bigDivide(K_DIFF1, 32, mantissa, target, 32);
        bigRightShift(target, shift);
    }
    else
    {
        // target = floor((diff1 << -shift) / mantissa)
        // Need extra bytes for the left-shifted diff1
        int extra_bytes = (-shift + 7) / 8;
        int num_len = 32 + extra_bytes;
        // Cap to prevent excessive allocation (difficulty would be < 2^-256)
        if (num_len > 64)
        {
            memset(target, 0xFF, 32);
            return;
        }
        uint8_t num[64];
        memset(num, 0, sizeof(num));
        memcpy(num + extra_bytes, K_DIFF1, 32);
        bigLeftShift(num, num_len, -shift);
        // Quotient goes into a buffer of num_len, we only need last 32 bytes
        uint8_t quot[64];
        bigDivide(num, num_len, mantissa, quot, num_len);
        // Check for overflow (quotient bytes before the last 32)
        bool overflow = false;
        for (int i = 0; i < num_len - 32; i++)
        {
            if (quot[i] != 0)
            {
                overflow = true;
                break;
            }
        }
        if (overflow)
        {
            memset(target, 0xFF, 32);
        }
        else
        {
            memcpy(target, quot + (num_len - 32), 32);
        }
    }
}

void incrementBigEndianCounter(uint8_t *counter, size_t len)
{
    for (size_t i = len; i > 0U; i--)
    {
        counter[i - 1U]++;
        if (counter[i - 1U] != 0U)
        {
            break;
        }
    }
}

void swapStratumWordOrder(uint8_t *data, size_t len)
{
    swapEndianWords(data, len);
}

esp_err_t buildMiningWorkFromHeaderFields(uint32_t version, const uint8_t prevhash_header[32],
                                          const uint8_t merkle_root[32], uint32_t ntime,
                                          uint32_t nbits, double pool_difficulty,
                                          const char *job_id_str, PMAsic::MiningWork *out_work)
{
    if (out_work == nullptr || prevhash_header == nullptr || merkle_root == nullptr ||
        job_id_str == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t job_id_len = strnlen(job_id_str, PMAsic::kMaxJobIdStringLength);
    if (job_id_len == 0 || job_id_len >= PMAsic::kMaxJobIdStringLength)
    {
        ESP_LOGE(TAG, "Invalid job_id length (%zu)", job_id_len);
        return ESP_ERR_INVALID_ARG;
    }

    // Build the 80-byte block header.
    uint8_t header[80];
    buildBlockHeader(version, prevhash_header, merkle_root, ntime, nbits, header);

    // Midstate is SHA256 over the first 64 bytes; the ASIC finishes the rest.
    sha256Midstate(header, out_work->midstate);

    // Bytes 64-75 of header (last 4 bytes of merkle_root + ntime + nbits).
    memcpy(out_work->data, header + 64, 12);

    // Share target comes from pool difficulty, not from nbits: nbits only
    // matters for block-found detection.
    difficultyToTarget(pool_difficulty, out_work->target);

    memcpy(out_work->prevhash, prevhash_header, 32);
    memcpy(out_work->merkle_root, merkle_root, 32);
    out_work->version = version;

    // Numeric job_id from string hash
    uint32_t hash = 0;
    for (size_t i = 0; i < job_id_len; i++)
    {
        hash = hash * 31 + static_cast<uint32_t>(job_id_str[i]);
    }
    out_work->job_id = hash;

    std::memcpy(out_work->job_id_str, job_id_str, job_id_len);
    out_work->job_id_str[job_id_len] = '\0';

    out_work->ntime = ntime;
    out_work->nbits = nbits;
    out_work->pool_difficulty = pool_difficulty;

    return ESP_OK;
}

esp_err_t buildMiningWork(const StratumJob &job, const char *extranonce1_hex,
                          const uint8_t *extranonce2, int extranonce2_size, double pool_difficulty,
                          PMAsic::MiningWork *out_work)
{
    if (out_work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out_work, 0, sizeof(PMAsic::MiningWork));

    // Validate extranonce2 size (Stratum allows server-defined lengths)
    if (extranonce2_size < 0 || extranonce2_size > 32)
    {
        ESP_LOGE(TAG, "Unsupported extranonce2_size: %d (max 32)", extranonce2_size);
        return ESP_ERR_INVALID_ARG;
    }
    if (extranonce2_size > 0 && extranonce2 == nullptr)
    {
        ESP_LOGE(TAG, "extranonce2 is null while extranonce2_size=%d", extranonce2_size);
        return ESP_ERR_INVALID_ARG;
    }

    // --- Steps 1-2: double-SHA256(coinb1 || extranonce1 || extranonce2 || coinb2) ---
    // Hashed in parts: coinb2 can be tens of KB and is never copied.
    if ((job.coinb1_len > sizeof(job.coinb1)) || ((job.coinb2 == nullptr) && (job.coinb2_len > 0U)))
    {
        ESP_LOGE(TAG, "Invalid coinbase parts (coinb1 %u bytes)",
                 static_cast<unsigned int>(job.coinb1_len));
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t extranonce1_bin[kMaxExtranonce1Bytes] = {};
    int extranonce1_bin_len = 0;
    if (extranonce1_hex != nullptr && extranonce1_hex[0] != '\0')
    {
        extranonce1_bin_len = hexDecode(extranonce1_hex, extranonce1_bin, sizeof(extranonce1_bin));
        if (extranonce1_bin_len < 0)
        {
            ESP_LOGE(TAG, "Failed to decode extranonce1");
            return ESP_ERR_INVALID_ARG;
        }
    }
    const PMHelpers::ByteSpan coinbase_parts[4] = {
        {job.coinb1, job.coinb1_len},
        {extranonce1_bin, static_cast<size_t>(extranonce1_bin_len)},
        {extranonce2, static_cast<size_t>(extranonce2_size)},
        {job.coinb2, job.coinb2_len},
    };
    uint8_t coinbase_hash[32];
    if (!PMHelpers::doubleSha256Parts(coinbase_parts, 4U, coinbase_hash))
    {
        ESP_LOGE(TAG, "Failed to hash coinbase");
        return ESP_FAIL;
    }

    // --- Step 3: Compute merkle root ---
    uint8_t merkle_root[32];
    if (!PMHelpers::computeMerkleRoot(coinbase_hash, job.merkle_branches, job.merkle_branch_count,
                                      merkle_root))
    {
        ESP_LOGE(TAG, "Failed to compute merkle root");
        return ESP_FAIL;
    }

    // --- Step 4: Fix prevhash byte order ---
    // Stratum sends prevhash with each 4-byte word byte-swapped compared to
    // the block header format. Reverse that for the SHA256 block header.
    uint8_t prevhash_header[32];
    memcpy(prevhash_header, job.prevhash, 32);
    swapEndianWords(prevhash_header, 32);

    // --- Steps 5-9: header, midstate, target and metadata ---
    const esp_err_t header_err =
        buildMiningWorkFromHeaderFields(job.version, prevhash_header, merkle_root, job.ntime,
                                        job.nbits, pool_difficulty, job.job_id, out_work);
    if (header_err != ESP_OK)
    {
        return header_err;
    }

    if (extranonce2 != nullptr && extranonce2_size > 0)
    {
        memcpy(out_work->extranonce2, extranonce2, static_cast<size_t>(extranonce2_size));
    }
    out_work->extranonce2_len = static_cast<uint8_t>(extranonce2_size);

    // Optional rebuild context for ASIC drivers that need coinbase/merkle
    // regeneration at dispatch time (for nonce2-tag coherence).
    out_work->rebuild_context_valid = false;
    out_work->coinbase_prefix_len = 0U;
    out_work->coinbase_suffix_len = 0U;
    out_work->merkle_branch_count = 0U;
    std::memset(out_work->coinbase_prefix, 0, sizeof(out_work->coinbase_prefix));
    std::memset(out_work->coinbase_suffix, 0, sizeof(out_work->coinbase_suffix));
    std::memset(out_work->merkle_branches, 0, sizeof(out_work->merkle_branches));

    /* A coinb2 too big for the context (OCEAN, P2Pool) is offered by reference instead
     * (coinbase_suffix_ext, rebuild_context_valid false): a driver may copy and check it,
     * or mine the merkle root built here. */
    const size_t prefix_len = job.coinb1_len + static_cast<size_t>(extranonce1_bin_len);
    const bool suffix_inline = (job.coinb2_len <= PMAsic::kWorkCoinbaseSuffixMax);
    if ((prefix_len <= PMAsic::kWorkCoinbasePrefixMax) &&
        (job.coinb2_len <= PMAsic::kWorkCoinbaseSuffixExtMax) &&
        (job.merkle_branch_count <= PMAsic::kWorkMerkleBranchMax))
    {
        std::memcpy(out_work->coinbase_prefix, job.coinb1, job.coinb1_len);
        if (extranonce1_bin_len > 0)
        {
            std::memcpy(out_work->coinbase_prefix + job.coinb1_len, extranonce1_bin,
                        static_cast<size_t>(extranonce1_bin_len));
        }
        if (!suffix_inline)
        {
            out_work->coinbase_suffix_ext = job.coinb2;
            out_work->coinbase_suffix_ext_len = static_cast<uint32_t>(job.coinb2_len);
        }
        else if (job.coinb2_len > 0U)
        {
            std::memcpy(out_work->coinbase_suffix, job.coinb2, job.coinb2_len);
        }
        else
        {
            // No coinb2 at all.
        }
        for (size_t i = 0; i < job.merkle_branch_count; i++)
        {
            std::memcpy(out_work->merkle_branches[i], job.merkle_branches[i], 32U);
        }

        out_work->coinbase_prefix_len = static_cast<uint16_t>(prefix_len);
        out_work->coinbase_suffix_len = suffix_inline ? static_cast<uint16_t>(job.coinb2_len) : 0U;
        out_work->merkle_branch_count = static_cast<uint8_t>(job.merkle_branch_count);
        out_work->rebuild_context_valid = suffix_inline;
    }

    ESP_LOGD(TAG, "Work built: job=%s ntime=%08lx nbits=%08lx", out_work->job_id_str,
             static_cast<unsigned long>(out_work->ntime),
             static_cast<unsigned long>(out_work->nbits));

    return ESP_OK;
}

// ============================================================================
// Nonce Validation
// ============================================================================

static int compareUint256LeWords(const uint32_t lhs[8], const uint32_t rhs[8])
{
    for (int i = 7; i >= 0; i--)
    {
        if (lhs[i] < rhs[i])
        {
            return -1;
        }
        if (lhs[i] > rhs[i])
        {
            return 1;
        }
    }
    return 0;
}

static void hashToUint256LeWords(const uint8_t hash[32], uint32_t out_words[8])
{
    for (size_t i = 0U; i < 8U; i++)
    {
        const size_t offset = i * 4U;
        out_words[i] = static_cast<uint32_t>(hash[offset]) |
                       (static_cast<uint32_t>(hash[offset + 1U]) << 8U) |
                       (static_cast<uint32_t>(hash[offset + 2U]) << 16U) |
                       (static_cast<uint32_t>(hash[offset + 3U]) << 24U);
    }
}

static bool isUint256ZeroWords(const uint32_t words[8])
{
    for (size_t i = 0U; i < 8U; i++)
    {
        if (words[i] != 0U)
        {
            return false;
        }
    }
    return true;
}

static bool hashTimesFactorLeqDiff1(const uint32_t hash_words[8], uint64_t factor)
{
    // diff1 target in uint256 little-endian words:
    // 0x00000000FFFF0000000000000000000000000000000000000000000000000000
    static const uint32_t K_DIFF1_LE_WORDS[8] = {
        0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
        0x00000000U, 0x00000000U, 0xFFFF0000U, 0x00000000U};

    // 256-bit hash x 64-bit factor = up to 320 bits (10 words). Schoolbook
    // multiply with the factor split into two 32-bit limbs.
    const uint32_t factor_words[2] = {static_cast<uint32_t>(factor & 0xFFFFFFFFULL),
                                      static_cast<uint32_t>(factor >> 32U)};
    uint32_t product_words[10] = {};
    for (size_t j = 0U; j < 2U; j++)
    {
        uint64_t carry = 0U;
        for (size_t i = 0U; i < 8U; i++)
        {
            const uint64_t term =
                (static_cast<uint64_t>(hash_words[i]) * static_cast<uint64_t>(factor_words[j])) +
                static_cast<uint64_t>(product_words[i + j]) + carry;
            product_words[i + j] = static_cast<uint32_t>(term & 0xFFFFFFFFULL);
            carry = (term >> 32U);
        }
        product_words[j + 8U] = static_cast<uint32_t>(carry);
    }

    // 257+ bit product cannot be <= 256-bit diff1.
    if ((product_words[8] != 0U) || (product_words[9] != 0U))
    {
        return false;
    }

    return (compareUint256LeWords(product_words, K_DIFF1_LE_WORDS) <= 0);
}

/**
 * @brief floor(diff1 / hash) by binary search, saturating at the type's maximum
 *
 * One search for both widths: validateNonce() and targetToDifficulty() need the
 * 32-bit result, hashToDifficulty64() the 64-bit one. Each instance searches only
 * its own range, so the 32-bit callers keep their 32 steps.
 *
 * @tparam Floor uint32_t or uint64_t
 * @param hash 256-bit little-endian value (a double-SHA256 digest as computed)
 */
template <typename Floor>
static Floor computeDifficultyFloorFromHash(const uint8_t hash[32])
{
    static_assert(std::is_same<Floor, uint32_t>::value || std::is_same<Floor, uint64_t>::value,
                  "difficulty floor is 32 or 64 bits");
    constexpr Floor kMax = std::numeric_limits<Floor>::max();

    uint32_t hash_words[8] = {};
    hashToUint256LeWords(hash, hash_words);

    // Hash of zero implies infinite difficulty; saturate to the type's maximum.
    if (isUint256ZeroWords(hash_words))
    {
        return kMax;
    }

    Floor low = 0U;
    Floor high = kMax;
    Floor best = 0U;

    while (low <= high)
    {
        const Floor mid = low + ((high - low) >> 1U);
        if (hashTimesFactorLeqDiff1(hash_words, static_cast<uint64_t>(mid)))
        {
            best = mid;
            if (mid == kMax)
            {
                break;
            }
            low = mid + 1U;
        }
        else
        {
            if (mid == 0U)
            {
                break;
            }
            high = mid - 1U;
        }
    }

    return best;
}

bool hashMeetsTarget(const uint8_t hash[32], const uint8_t target[32])
{
    if ((hash == nullptr) || (target == nullptr))
    {
        return false;
    }
    for (size_t i = 0U; i < 32U; i++)
    {
        const uint8_t hash_byte = hash[31U - i];   // digest is little-endian, target big-endian
        if (hash_byte != target[i])
        {
            return hash_byte < target[i];
        }
    }
    return true;
}

uint64_t hashToDifficulty64(const uint8_t hash[32])
{
    if (hash == nullptr)
    {
        return 0U;
    }
    return computeDifficultyFloorFromHash<uint64_t>(hash);
}

uint32_t targetToDifficulty(const uint8_t target[32])
{
    if (target == nullptr)
    {
        return 0U;
    }

    // computeDifficultyFloorFromHash() reads a 256-bit little-endian value, the
    // byte order a double-SHA256 digest already has. Targets are stored
    // big-endian, so reverse before reusing the same exact integer division.
    uint8_t target_le[32];
    for (size_t i = 0U; i < 32U; i++)
    {
        target_le[i] = target[31U - i];
    }

    return computeDifficultyFloorFromHash<uint32_t>(target_le);
}

uint32_t rolledVersionBits(uint16_t version_bits, uint32_t version_mask)
{
    if (version_mask == 0U)
    {
        return 0U;
    }
    const uint32_t shift = static_cast<uint32_t>(__builtin_ctz(version_mask));
    return (static_cast<uint32_t>(version_bits) << shift) & version_mask;
}

uint32_t applyRolledVersionBits(uint32_t base_version, uint16_t version_bits,
                                uint32_t version_mask)
{
    if (version_mask == 0U)
    {
        return base_version;
    }
    return (base_version & ~version_mask) | rolledVersionBits(version_bits, version_mask);
}

bool validateNonce(const PMAsic::MiningWork &work, uint32_t nonce, uint16_t version_bits,
                   uint32_t version_mask, uint32_t *out_difficulty,
                   NonceValidationTrace *out_trace)
{
    if (out_difficulty != nullptr)
    {
        *out_difficulty = 0U;
    }
    if (out_trace != nullptr)
    {
        std::memset(out_trace, 0, sizeof(NonceValidationTrace));
    }

    // Compute effective version (apply rolled bits when version rolling is active).
    // BIP-310: nVersion = (job_version & ~mask) | (version_bits & mask).
    // Must apply even when version_bits == 0 - the ASIC chose to zero those bits.
    const uint32_t effective_version =
        applyRolledVersionBits(work.version, version_bits, version_mask);

    // Reconstruct 80-byte block header
    uint8_t header[80];
    writeLE32(header + 0, effective_version);
    memcpy(header + 4, work.prevhash, 32);
    memcpy(header + 36, work.merkle_root, 32);
    writeLE32(header + 68, work.ntime);
    writeLE32(header + 72, work.nbits);
    writeLE32(header + 76, nonce);

    // Double-SHA256 the header
    uint8_t hash[32];
    if (!PMHelpers::doubleSha256(header, 80, hash))
    {
        return false;
    }

    if (out_difficulty != nullptr)
    {
        *out_difficulty = computeDifficultyFloorFromHash<uint32_t>(hash);
    }
    if (out_trace != nullptr)
    {
        out_trace->effective_version = effective_version;
        std::memcpy(out_trace->hash, hash, sizeof(out_trace->hash));
        out_trace->first_diff_index = 0xFFU;
    }

    bool meets_target = true;
    uint8_t first_diff_index = 0xFFU;
    uint8_t cmp_hash = 0U;
    uint8_t cmp_target = 0U;
    for (uint8_t i = 0U; i < 32U; i++)
    {
        const uint8_t hash_byte = hash[31U - i];
        const uint8_t target_byte = work.target[i];
        if (hash_byte < target_byte)
        {
            first_diff_index = i;
            cmp_hash = hash_byte;
            cmp_target = target_byte;
            meets_target = true;
            break;
        }
        if (hash_byte > target_byte)
        {
            first_diff_index = i;
            cmp_hash = hash_byte;
            cmp_target = target_byte;
            meets_target = false;
            break;
        }
    }

    if (out_trace != nullptr)
    {
        out_trace->meets_target = meets_target;
        out_trace->first_diff_index = first_diff_index;
        out_trace->hash_cmp_byte = cmp_hash;
        out_trace->target_cmp_byte = cmp_target;
    }

    return meets_target;
}

} // namespace PMPool
