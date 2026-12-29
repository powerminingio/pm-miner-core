// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_stratum_work.cpp
 * @brief Host-based unit tests for stratum work algorithms
 *
 * Tests nbitsToTarget, difficultyToTarget, hashToDifficulty64 (against
 * targetToDifficulty), buildMiningWork and validateNonce against known
 * Bitcoin reference values.
 */

#include "pool/stratum_work.h"
#include "helpers/crypto/sha256d.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <mbedtls/sha256.h>
#include "host_test.h"

// Hex dump helper
static void hexdump(const uint8_t *data, size_t len, char *out)
{
    for (size_t i = 0; i < len; i++)
    {
        sprintf(out + i * 2, "%02x", data[i]);
    }
    out[len * 2] = '\0';
}

#define ASSERT_TARGET_EQ(target, expected_hex)                                                     \
    do                                                                                             \
    {                                                                                              \
        char hex[65];                                                                              \
        hexdump(target, 32, hex);                                                                  \
        if (strcmp(hex, expected_hex) != 0)                                                        \
        {                                                                                          \
            fprintf(stderr, "  FAIL: %s:%d: target mismatch\n    got:    %s\n    expect: %s\n",    \
                    __FILE__, __LINE__, hex, expected_hex);                                        \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

static void writeLE32(uint8_t *out, uint32_t value)
{
    out[0] = static_cast<uint8_t>(value & 0xFF);
    out[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
    out[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
    out[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

static void swapEndianWords32(uint8_t *data, size_t len)
{
    for (size_t i = 0U; i + 3U < len; i += 4U)
    {
        const uint32_t word = static_cast<uint32_t>(data[i]) |
                              (static_cast<uint32_t>(data[i + 1U]) << 8U) |
                              (static_cast<uint32_t>(data[i + 2U]) << 16U) |
                              (static_cast<uint32_t>(data[i + 3U]) << 24U);
        const uint32_t swapped = ((word & 0x000000FFU) << 24U) | ((word & 0x0000FF00U) << 8U) |
                                 ((word & 0x00FF0000U) >> 8U) |
                                 ((word & 0xFF000000U) >> 24U);
        data[i] = static_cast<uint8_t>(swapped & 0xFFU);
        data[i + 1U] = static_cast<uint8_t>((swapped >> 8U) & 0xFFU);
        data[i + 2U] = static_cast<uint8_t>((swapped >> 16U) & 0xFFU);
        data[i + 3U] = static_cast<uint8_t>((swapped >> 24U) & 0xFFU);
    }
}

static void doubleSha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint8_t first[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, data, len);
    mbedtls_sha256_finish(&ctx, first);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, first, sizeof(first));
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

static void hashHeader(const PMAsic::MiningWork &work, uint32_t version, uint32_t nonce,
                       uint8_t hash[32])
{
    uint8_t header[80];
    writeLE32(header + 0, version);
    memcpy(header + 4, work.prevhash, 32);
    memcpy(header + 36, work.merkle_root, 32);
    writeLE32(header + 68, work.ntime);
    writeLE32(header + 72, work.nbits);
    writeLE32(header + 76, nonce);
    doubleSha256(header, sizeof(header), hash);
}

static int compareHashLeToTargetBe(const uint8_t hash[32], const uint8_t target[32])
{
    // Return -1 if hash < target, 0 if equal, +1 if hash > target
    for (int i = 0; i < 32; i++)
    {
        uint8_t h = hash[31 - i];
        if (h < target[i])
            return -1;
        if (h > target[i])
            return 1;
    }
    return 0;
}

static void nbitsToTargetReference(uint32_t nbits, uint8_t target[32])
{
    memset(target, 0, 32);

    uint32_t n_size = (nbits >> 24) & 0xFF;
    uint32_t n_word = nbits & 0x007FFFFF;
    bool negative = (nbits & 0x00800000) != 0;
    bool overflow = (n_word != 0) && ((n_size > 34) || (n_word > 0xFF && n_size > 33) ||
                                      (n_word > 0xFFFF && n_size > 32));

    if (negative || overflow || n_word == 0)
    {
        return;
    }

    if (n_size <= 3)
    {
        n_word >>= 8 * (3 - n_size);
        target[29] = static_cast<uint8_t>((n_word >> 16) & 0xFF);
        target[30] = static_cast<uint8_t>((n_word >> 8) & 0xFF);
        target[31] = static_cast<uint8_t>(n_word & 0xFF);
        return;
    }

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

// ============================================================================
// nbitsToTarget tests
// ============================================================================

TEST(nbits_genesis)
{
    // Genesis block: nbits=0x1d00ffff
    // Expected target: 00000000ffff00000000000000000000...0
    uint8_t target[32];
    PMPool::nbitsToTarget(0x1d00ffff, target);
    ASSERT_TARGET_EQ(target, "00000000ffff0000000000000000000000000000000000000000000000000000");
}

TEST(block_hash_meets_its_nbits_target)
{
    // Genesis block hash 000000000019d668...8ce26f, as the digest bytes come out of SHA256d.
    uint8_t digest[32] = {0x6f, 0xe2, 0x8c, 0x0a, 0xb6, 0xf1, 0xb3, 0x72, 0xc1, 0xa6, 0xa2,
                          0x46, 0xae, 0x63, 0xf7, 0x4f, 0x93, 0x1e, 0x83, 0x65, 0xe1, 0x5a,
                          0x08, 0x9c, 0x68, 0xd6, 0x19, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t target[32];
    PMPool::nbitsToTarget(0x1d00ffff, target);
    ASSERT_TRUE(PMPool::hashMeetsTarget(digest, target));
    digest[31] = 0x01;   // the most significant byte: far above the target
    ASSERT_FALSE(PMPool::hashMeetsTarget(digest, target));
}

TEST(nbits_exponent_3)
{
    // exponent=3, mantissa placed at bytes [29..31]
    // nbits = 0x03123456 → mantissa = 0x123456, exponent = 3
    // target[29]=0x12, target[30]=0x34, target[31]=0x56
    uint8_t target[32];
    PMPool::nbitsToTarget(0x03123456, target);
    ASSERT_EQ(target[29], 0x12);
    ASSERT_EQ(target[30], 0x34);
    ASSERT_EQ(target[31], 0x56);
    ASSERT_EQ(target[28], 0x00);
}

TEST(nbits_exponent_2)
{
    // nbits=0x02008000: exponent=2, mantissa=0x008000
    // Right-shift 8 bits → 0x0080 = 128
    // target[31]=0x80, all else 0
    uint8_t target[32];
    PMPool::nbitsToTarget(0x02008000, target);
    ASSERT_EQ(target[31], 0x80);
    ASSERT_EQ(target[30], 0x00);
    // Verify rest is zero
    for (int i = 0; i < 30; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(nbits_exponent_1)
{
    // nbits=0x01003456: exponent=1, mantissa=0x003456
    // Right-shift 16 bits → 0x00 (truncated)
    // target should be all zeros
    uint8_t target[32];
    PMPool::nbitsToTarget(0x01003456, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(nbits_exponent_1_high_mantissa)
{
    // nbits=0x01700000: exponent=1, mantissa=0x700000
    // mantissa = 0x700000 & 0x7FFFFF = 0x700000
    // Right-shift 16 bits → 0x70 = 112
    // target[31]=0x70
    uint8_t target[32];
    PMPool::nbitsToTarget(0x01700000, target);
    ASSERT_EQ(target[31], 0x70);
}

TEST(nbits_large_exponent)
{
    // nbits=0x20000100: exponent=32, mantissa=0x000100
    // start = 32 - 32 = 0, target[0]=0x00, target[1]=0x01, target[2]=0x00
    uint8_t target[32];
    PMPool::nbitsToTarget(0x20000100, target);
    ASSERT_EQ(target[0], 0x00);
    ASSERT_EQ(target[1], 0x01);
    ASSERT_EQ(target[2], 0x00);
}

TEST(nbits_negative_rejected)
{
    // Bit 23 set → negative → all zeros
    uint8_t target[32];
    PMPool::nbitsToTarget(0x04800001, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(nbits_zero_exponent)
{
    uint8_t target[32];
    PMPool::nbitsToTarget(0x00123456, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(nbits_exponent_33_valid)
{
    // Bitcoin Core SetCompact accepts n_size=33 for n_word<=0xFFFF.
    uint8_t target[32];
    PMPool::nbitsToTarget(0x2100FFFF, target);
    ASSERT_TARGET_EQ(target, "ffff000000000000000000000000000000000000000000000000000000000000");
}

TEST(nbits_exponent_34_valid_small_mantissa)
{
    // Bitcoin Core SetCompact accepts n_size=34 for n_word<=0xFF.
    uint8_t target[32];
    PMPool::nbitsToTarget(0x22000001, target);
    ASSERT_TARGET_EQ(target, "0100000000000000000000000000000000000000000000000000000000000000");
}

TEST(nbits_exponent_33_overflow_rejected)
{
    // n_word > 0xFFFF with n_size=33 is overflow in SetCompact semantics.
    uint8_t target[32];
    PMPool::nbitsToTarget(0x21010000, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(nbits_random_matches_reference)
{
    // Deterministic pseudo-random sweep against independent SetCompact reference.
    uint32_t x = 0xA5A5A5A5u;
    for (int i = 0; i < 5000; i++)
    {
        x = x * 1664525u + 1013904223u;
        uint32_t nbits = x;
        uint8_t expected[32];
        uint8_t actual[32];
        nbitsToTargetReference(nbits, expected);
        PMPool::nbitsToTarget(nbits, actual);
        if (memcmp(expected, actual, 32) != 0)
        {
            char hex_exp[65];
            char hex_act[65];
            hexdump(expected, 32, hex_exp);
            hexdump(actual, 32, hex_act);
            fprintf(stderr, "  FAIL: nbits=0x%08x mismatch\n    expected: %s\n    actual:   %s\n",
                    nbits, hex_exp, hex_act);
            throw 1;
        }
    }
}

// ============================================================================
// difficultyToTarget tests
// ============================================================================

TEST(diff_1)
{
    // difficulty=1 → diff1 target
    uint8_t target[32];
    PMPool::difficultyToTarget(1.0, target);
    ASSERT_TARGET_EQ(target, "00000000ffff0000000000000000000000000000000000000000000000000000");
}

TEST(diff_2)
{
    // difficulty=2 → diff1 / 2
    uint8_t target[32];
    PMPool::difficultyToTarget(2.0, target);
    ASSERT_TARGET_EQ(target, "000000007fff8000000000000000000000000000000000000000000000000000");
}

TEST(diff_256)
{
    // difficulty=256 → diff1 / 256
    // 0xFFFF / 256 = 0xFF.FF → byte[4]=0x00, byte[5]=0xFF, byte[6]=0xFF
    uint8_t target[32];
    PMPool::difficultyToTarget(256.0, target);
    ASSERT_TARGET_EQ(target, "0000000000ffff00000000000000000000000000000000000000000000000000");
}

TEST(diff_fractional_1_1)
{
    // Exact reference from diff1 / double(1.1) using IEEE-754 rational value.
    uint8_t target[32];
    PMPool::difficultyToTarget(1.1, target);
    ASSERT_TARGET_EQ(target, "00000000e8b945d1745d11fbca0cb1b8110bbb68705316e2a477cee6d6c0aace");
}

TEST(diff_fractional_0_5)
{
    // difficulty=0.5 → diff1 * 2
    uint8_t target[32];
    PMPool::difficultyToTarget(0.5, target);
    // 0xFFFF * 2 = 0x1FFFE → bytes [3]=0x01, [4]=0xFF, [5]=0xFE
    ASSERT_EQ(target[3], 0x01);
    ASSERT_EQ(target[4], 0xFF);
    ASSERT_EQ(target[5], 0xFE);
}

TEST(diff_fractional_1_75)
{
    // Exact reference from diff1 / double(1.75)
    uint8_t target[32];
    PMPool::difficultyToTarget(1.75, target);
    ASSERT_TARGET_EQ(target, "0000000092489249249249249249249249249249249249249249249249249249");
}

TEST(diff_fractional_2_75)
{
    // Exact reference from diff1 / double(2.75)
    uint8_t target[32];
    PMPool::difficultyToTarget(2.75, target);
    ASSERT_TARGET_EQ(target, "000000005d16e8ba2e8ba2e8ba2e8ba2e8ba2e8ba2e8ba2e8ba2e8ba2e8ba2e8");
}

TEST(diff_fractional_4_2_exact)
{
    uint8_t target[32];
    PMPool::difficultyToTarget(4.2, target);
    ASSERT_TARGET_EQ(target, "000000003cf392492492486ad08b51d9afe658f226a5070c7ef0ed41153fd9ea");
}

TEST(diff_fractional_large_exact)
{
    uint8_t target[32];
    PMPool::difficultyToTarget(12345.6789, target);
    ASSERT_TARGET_EQ(target, "0000000000054eef0bb4af27ba13525d43878f3096a28f68bc599fd71c0ae27b");
}

TEST(diff_large_integer)
{
    // difficulty=65535 → diff1 / 65535
    // 0xFFFF / 0xFFFF = 1 → target[4]=0x00, target[5]=0x00, ..., target[7]=0x01
    // Actually: 0xFFFF0000..00 / 0xFFFF = 0x10001 * ... hmm let me compute
    // diff1 = 0xFFFF << 208. diff1 / 0xFFFF = (0xFFFF / 0xFFFF) << 208 = 1 << 208
    // 208 bits = 26 bytes → byte[32-26-1] = byte[5] has the 1? No:
    // 1 << 208 → in 32-byte BE: byte index = (256-208-1)/8 = 47/8 ≈ 5.875
    // More precisely: bit 208 → byte (31 - 208/8) = byte (31 - 26) = byte[5]
    // Hmm: in BE, byte[0] = bits 255-248. byte[5] = bits 215-208.
    // bit 208 is in byte[5], at bit position 0 of that byte → byte[5] = 0x01
    uint8_t target[32];
    PMPool::difficultyToTarget(65535.0, target);
    ASSERT_EQ(target[5], 0x01);
    ASSERT_EQ(target[4], 0x00);
    // Verify leading zeros
    for (int i = 0; i < 5; i++)
    {
        ASSERT_EQ(target[i], 0x00);
    }
}

TEST(diff_zero)
{
    // difficulty=0 → all 0xFF
    uint8_t target[32];
    PMPool::difficultyToTarget(0.0, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0xFF);
    }
}

TEST(diff_negative)
{
    uint8_t target[32];
    PMPool::difficultyToTarget(-1.0, target);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(target[i], 0xFF);
    }
}

// ============================================================================
// hashToDifficulty64 tests (exact best-share difficulty, no uint32 ceiling)
// ============================================================================

// Build a little-endian 256-bit hash value equal to diff1 >> shift_bits.
// diff1 = 0xFFFF << 208, so the 0xFFFF mantissa starts at bit (208 - shift_bits).
static void makeDiff1ShiftedHash(uint32_t shift_bits, uint8_t hash[32])
{
    std::memset(hash, 0, 32);
    const uint32_t bit = 208U - shift_bits;
    const uint32_t byte = bit / 8U;
    const uint32_t value = 0xFFFFU << (bit % 8U);
    hash[byte] = static_cast<uint8_t>(value & 0xFFU);
    hash[byte + 1U] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    if (byte + 2U < 32U)
    {
        hash[byte + 2U] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    }
}

static void reverse32(const uint8_t in[32], uint8_t out[32])
{
    for (int i = 0; i < 32; i++)
    {
        out[i] = in[31 - i];
    }
}

TEST(hash_diff64_diff1_is_one)
{
    uint8_t hash[32];
    makeDiff1ShiftedHash(0U, hash);
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == 1ULL);
}

TEST(hash_diff64_small_exact_divisor)
{
    // 0xFFFF = 3 * 21845, so diff1 / 3 is exact and the difficulty is exactly 3.
    uint8_t hash[32] = {};
    hash[26] = 0x55;
    hash[27] = 0x55; // 0x5555 << 208 == diff1 / 3
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == 3ULL);
}

TEST(hash_diff64_above_uint32_ceiling)
{
    // diff1 >> 40 has difficulty exactly 2^40 (~1.1 T), far above UINT32_MAX.
    uint8_t hash[32];
    makeDiff1ShiftedHash(40U, hash);
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == (1ULL << 40U));

    // The uint32 path saturates on the same value - the reason this function exists.
    uint8_t target_be[32];
    reverse32(hash, target_be);
    ASSERT_TRUE(PMPool::targetToDifficulty(target_be) == UINT32_MAX);
}

TEST(hash_diff64_is_floor)
{
    // One above diff1 >> 40: the quotient is just under 2^40 and must floor to 2^40 - 1.
    uint8_t hash[32];
    makeDiff1ShiftedHash(40U, hash);
    hash[0] = 0x01;
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == ((1ULL << 40U) - 1ULL));
}

TEST(hash_diff64_matches_uint32_path_below_ceiling)
{
    for (uint32_t shift = 0U; shift <= 31U; shift++)
    {
        uint8_t hash[32];
        makeDiff1ShiftedHash(shift, hash);
        hash[0] = static_cast<uint8_t>(0x5AU + shift); // make the quotient inexact
        uint8_t target_be[32];
        reverse32(hash, target_be);
        ASSERT_TRUE(PMPool::hashToDifficulty64(hash) ==
                    static_cast<uint64_t>(PMPool::targetToDifficulty(target_be)));
    }
}

TEST(hash_diff64_saturates)
{
    uint8_t hash[32] = {};
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == UINT64_MAX); // zero hash
    hash[0] = 0x01; // hash == 1: diff1 does not fit in 64 bits
    ASSERT_TRUE(PMPool::hashToDifficulty64(hash) == UINT64_MAX);
    ASSERT_TRUE(PMPool::hashToDifficulty64(nullptr) == 0ULL);
}

// ============================================================================
// Cross-check: difficultyToTarget integer vs fractional consistency
// ============================================================================

TEST(diff_integer_matches_reference)
{
    // For integer difficulties, verify exact match with reference long division
    // Reference: byte-wise 256-bit / 32-bit integer long division
    auto reference = [](uint32_t diff, uint8_t target[32])
    {
        static const uint8_t K_DIFF1[32] = {0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00,
                                            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        memset(target, 0, 32);
        uint64_t rem = 0;
        for (int i = 0; i < 32; i++)
        {
            rem = (rem << 8) | K_DIFF1[i];
            target[i] = static_cast<uint8_t>(rem / diff);
            rem = rem % diff;
        }
    };

    uint32_t test_diffs[] = {1, 2, 3, 7, 16, 100, 256, 512, 1000, 65535, 1000000};
    for (uint32_t d : test_diffs)
    {
        uint8_t expected[32], actual[32];
        reference(d, expected);
        PMPool::difficultyToTarget(static_cast<double>(d), actual);
        char hex_exp[65], hex_act[65];
        hexdump(expected, 32, hex_exp);
        hexdump(actual, 32, hex_act);
        if (memcmp(expected, actual, 32) != 0)
        {
            fprintf(stderr, "  FAIL: diff=%u mismatch\n    expected: %s\n    actual:   %s\n", d,
                    hex_exp, hex_act);
            throw 1;
        }
    }
}

static const uint8_t kMinimalCoinb2[1] = {0x02};

static PMPool::StratumJob makeMinimalJob()
{
    PMPool::StratumJob job = {};
    strncpy(job.job_id, "job-1", sizeof(job.job_id) - 1);
    memset(job.prevhash, 0, sizeof(job.prevhash));
    job.coinb1[0] = 0x01;
    job.coinb1_len = 1;
    job.coinb2 = kMinimalCoinb2;
    job.coinb2_len = 1;
    job.merkle_branch_count = 0;
    job.version = 0x20000000;
    job.nbits = 0x1d00ffff;
    job.ntime = 0x495fab29;
    job.clean_jobs = false;
    return job;
}

TEST(build_work_preserves_long_job_id)
{
    PMPool::StratumJob job = makeMinimalJob();
    char long_job[PMAsic::kMaxJobIdStringLength];
    std::memset(long_job, 'j', sizeof(long_job));
    long_job[80] = '\0';
    std::strncpy(job.job_id, long_job, sizeof(job.job_id) - 1);
    job.job_id[sizeof(job.job_id) - 1] = '\0';

    PMAsic::MiningWork work = {};
    const uint8_t extranonce2[1] = {0x01};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2, 1, 1.0, &work);
    ASSERT_EQ(err, ESP_OK);
    ASSERT_EQ(std::strcmp(work.job_id_str, long_job), 0);

    uint32_t expected_hash = 0;
    for (size_t i = 0; long_job[i] != '\0'; i++)
    {
        expected_hash = expected_hash * 31U + static_cast<uint32_t>(long_job[i]);
    }
    ASSERT_EQ(work.job_id, expected_hash);
}

TEST(build_work_extranonce2_size_8_supported)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    const uint8_t extranonce2[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2, 8, 1.0, &work);
    ASSERT_EQ(err, ESP_OK);
    ASSERT_EQ(work.extranonce2_len, 8);
    for (int i = 0; i < 8; i++)
    {
        ASSERT_EQ(work.extranonce2[i], extranonce2[i]);
    }
}

TEST(build_work_extranonce2_size_9_supported_and_33_rejected)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    const uint8_t extranonce2_9[9] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};

    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2_9, 9, 1.0, &work);
    ASSERT_EQ(err, ESP_OK);
    ASSERT_EQ(work.extranonce2_len, 9);
    for (int i = 0; i < 9; i++)
    {
        ASSERT_EQ(work.extranonce2[i], extranonce2_9[i]);
    }

    err = PMPool::buildMiningWork(job, "00112233", extranonce2_9, 33, 1.0, &work);
    ASSERT_EQ(err, ESP_ERR_INVALID_ARG);
}

TEST(build_work_extranonce2_size_32_supported)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    uint8_t extranonce2_32[32];
    for (uint8_t i = 0; i < 32; i++)
    {
        extranonce2_32[i] = static_cast<uint8_t>(i + 1);
    }
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2_32, 32, 1.0, &work);
    ASSERT_EQ(err, ESP_OK);
    ASSERT_EQ(work.extranonce2_len, 32);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(work.extranonce2[i], extranonce2_32[i]);
    }
}

TEST(build_work_extranonce2_size_0_accepts_null_pointer)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", nullptr, 0, 1.0, &work);
    ASSERT_EQ(err, ESP_OK);
    ASSERT_EQ(work.extranonce2_len, 0);
    for (int i = 0; i < 32; i++)
    {
        ASSERT_EQ(work.extranonce2[i], 0);
    }
}

TEST(build_work_extranonce2_null_with_positive_size_rejected)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", nullptr, 1, 1.0, &work);
    ASSERT_EQ(err, ESP_ERR_INVALID_ARG);
}

TEST(build_work_extranonce2_negative_rejected)
{
    PMPool::StratumJob job = makeMinimalJob();
    PMAsic::MiningWork work = {};
    const uint8_t extranonce2[1] = {0x01};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2, -1, 1.0, &work);
    ASSERT_EQ(err, ESP_ERR_INVALID_ARG);
}

TEST(build_work_null_output_rejected)
{
    PMPool::StratumJob job = makeMinimalJob();
    const uint8_t extranonce2[1] = {0x00};
    esp_err_t err = PMPool::buildMiningWork(job, "00112233", extranonce2, 1, 1.0, nullptr);
    ASSERT_EQ(err, ESP_ERR_INVALID_ARG);
}

// ============================================================================
// validateNonce tests (requires mbedtls for double-SHA256)
// ============================================================================

TEST(validate_version_mask_applied_for_zero_version_bits)
{
    PMAsic::MiningWork work = {};
    work.version = 0x3FFFFFFF;
    work.nbits = 0x1d00ffff;
    work.ntime = 0x65000000;

    for (int i = 0; i < 32; i++)
    {
        work.prevhash[i] = static_cast<uint8_t>(i);
        work.merkle_root[i] = static_cast<uint8_t>(0xA5 ^ i);
    }

    const uint32_t version_mask = 0x1fffe000;
    const uint32_t effective_version = work.version & ~version_mask; // version_bits = 0

    uint32_t chosen_nonce = 0;
    bool found = false;

    for (uint32_t nonce = 0; nonce < 200000; nonce++)
    {
        uint8_t hash_effective[32];
        uint8_t hash_unmasked[32];
        hashHeader(work, effective_version, nonce, hash_effective);
        hashHeader(work, work.version, nonce, hash_unmasked);

        uint8_t target_for_effective[32];
        for (int i = 0; i < 32; i++)
        {
            target_for_effective[i] = hash_effective[31 - i];
        }

        // We need a nonce where unmasked version hash would be above this target.
        if (compareHashLeToTargetBe(hash_unmasked, target_for_effective) > 0)
        {
            memcpy(work.target, target_for_effective, 32);
            chosen_nonce = nonce;
            found = true;
            break;
        }
    }

    ASSERT_TRUE(found);
    ASSERT_TRUE(PMPool::validateNonce(work, chosen_nonce, 0, version_mask));
    ASSERT_FALSE(PMPool::validateNonce(work, chosen_nonce, 0, 0));
}

TEST(validate_version_mask_applied_for_nonzero_version_bits)
{
    PMAsic::MiningWork work = {};
    work.version = 0x20000000;
    work.nbits = 0x1d00ffff;
    work.ntime = 0x65000000;

    for (int i = 0; i < 32; i++)
    {
        work.prevhash[i] = static_cast<uint8_t>(0x5A ^ i);
        work.merkle_root[i] = static_cast<uint8_t>(0xC3 + i);
    }

    const uint32_t version_mask = 0x1fffe000;
    const uint16_t version_bits = 0x1234;
    const uint16_t wrong_bits = static_cast<uint16_t>(version_bits ^ 0x0001U);
    const uint32_t effective_version = (work.version & ~version_mask) |
                                       ((static_cast<uint32_t>(version_bits) << 13) & version_mask);
    const uint32_t wrong_version =
        (work.version & ~version_mask) | ((static_cast<uint32_t>(wrong_bits) << 13) & version_mask);

    uint32_t chosen_nonce = 0;
    bool found = false;

    for (uint32_t nonce = 0; nonce < 300000; nonce++)
    {
        uint8_t hash_effective[32];
        uint8_t hash_wrong[32];
        hashHeader(work, effective_version, nonce, hash_effective);
        hashHeader(work, wrong_version, nonce, hash_wrong);

        uint8_t target_for_effective[32];
        for (int i = 0; i < 32; i++)
        {
            target_for_effective[i] = hash_effective[31 - i];
        }

        // Need wrong-version hash above the target so only correct version_bits validate.
        if (compareHashLeToTargetBe(hash_wrong, target_for_effective) > 0)
        {
            memcpy(work.target, target_for_effective, 32);
            chosen_nonce = nonce;
            found = true;
            break;
        }
    }

    ASSERT_TRUE(found);
    ASSERT_TRUE(PMPool::validateNonce(work, chosen_nonce, version_bits, version_mask));
    ASSERT_FALSE(PMPool::validateNonce(work, chosen_nonce, wrong_bits, version_mask));
}

TEST(validate_genesis_nonce)
{
    // Genesis block parameters
    // version=1, nbits=0x1d00ffff, nonce=0x7c2bac1d
    // ntime=0x495fab29
    // prevhash = all zeros (genesis has no parent)
    // merkle_root in block-header byte order (little-endian SHA256 output):
    //   3ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a

    PMAsic::MiningWork work = {};
    work.version = 1;
    work.nbits = 0x1d00ffff;
    work.ntime = 0x495fab29;
    work.pool_difficulty = 1.0;

    // prevhash: all zeros for genesis
    memset(work.prevhash, 0, 32);

    // merkle_root in block-header byte order (raw bytes in the 80-byte header).
    // Display order (reversed): 4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b
    const char *merkle_hex = "3ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a";
    PMPool::hexDecode(merkle_hex, work.merkle_root, 32);

    // Set target from nbits (difficulty=1)
    PMPool::nbitsToTarget(work.nbits, work.target);

    // Also set target from pool difficulty (should be same as nbits for diff=1)
    PMPool::difficultyToTarget(1.0, work.target);

    bool valid = PMPool::validateNonce(work, 0x7c2bac1d, 0, 0);
    ASSERT_TRUE(valid);
}

TEST(validate_wrong_nonce_rejected)
{
    // Same genesis block but wrong nonce
    PMAsic::MiningWork work = {};
    work.version = 1;
    work.nbits = 0x1d00ffff;
    work.ntime = 0x495fab29;
    work.pool_difficulty = 1.0;
    memset(work.prevhash, 0, 32);

    const char *merkle_hex = "3ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a";
    PMPool::hexDecode(merkle_hex, work.merkle_root, 32);
    PMPool::difficultyToTarget(1.0, work.target);

    // Wrong nonce — should not meet difficulty
    bool valid = PMPool::validateNonce(work, 0x12345678, 0, 0);
    ASSERT_FALSE(valid);
}

TEST(validate_known_esp_miner_nonce_difficulty_vector)
{
    // Reference: ESP-Miner test_mining.c ("Test nonce diff checking 2")
    // Expected floor difficulty for this nonce is 683.
    PMAsic::MiningWork work = {};
    work.version = 0x20000004U;
    work.nbits = 0x1705ae3aU;
    work.ntime = 0x647025b5U;

    const char *prevhash_stratum =
        "0c859545a3498373a57452fac22eb7113df2a465000543520000000000000000";
    ASSERT_EQ(PMPool::hexDecode(prevhash_stratum, work.prevhash, 32), 32);
    swapEndianWords32(work.prevhash, 32U);

    const char *merkle_root =
        "5bdc1968499c3393873edf8e07a1c3a50a97fc3a9d1a376bbf77087dd63778eb";
    ASSERT_EQ(PMPool::hexDecode(merkle_root, work.merkle_root, 32), 32);

    // Keep target permissive; this vector is used here to validate difficulty extraction.
    PMPool::difficultyToTarget(1.0, work.target);

    uint32_t share_diff = 0U;
    const bool valid = PMPool::validateNonce(work, 0x0a029ed1U, 0U, 0U, &share_diff, nullptr);
    ASSERT_TRUE(valid);
    ASSERT_EQ(share_diff, 683U);
}

TEST(big_endian_counter_carries_from_the_last_byte)
{
    uint8_t counter[4] = {0x00U, 0x00U, 0x01U, 0xFFU};
    PMPool::incrementBigEndianCounter(counter, 4U);
    const uint8_t carried[4] = {0x00U, 0x00U, 0x02U, 0x00U};
    ASSERT_TRUE(memcmp(counter, carried, 4U) == 0);

    // Only the first len bytes roll; a full counter wraps to zero.
    uint8_t full[4] = {0xFFU, 0xFFU, 0xFFU, 0x7AU};
    PMPool::incrementBigEndianCounter(full, 3U);
    ASSERT_EQ(full[0], 0x00U);
    ASSERT_EQ(full[1], 0x00U);
    ASSERT_EQ(full[2], 0x00U);
    ASSERT_EQ(full[3], 0x7AU);

    uint8_t untouched[2] = {0x11U, 0x22U};
    PMPool::incrementBigEndianCounter(untouched, 0U);
    ASSERT_EQ(untouched[0], 0x11U);
    ASSERT_EQ(untouched[1], 0x22U);
}

TEST(rolled_version_bits_sit_under_the_mask)
{
    ASSERT_EQ(PMPool::kBip320VersionRollingMask, 0x1FFFE000UL);
    // Packed from bit 0 by the ASIC, placed from the mask's lowest bit (13).
    ASSERT_EQ(PMPool::rolledVersionBits(0x0001U, 0x1FFFE000UL), 0x00002000UL);
    ASSERT_EQ(PMPool::rolledVersionBits(0xFFFFU, 0x1FFFE000UL), 0x1FFFE000UL);
    // Bits beyond a narrow grant are dropped.
    ASSERT_EQ(PMPool::rolledVersionBits(0x0007U, 0x00006000UL), 0x00006000UL);
    ASSERT_EQ(PMPool::rolledVersionBits(0x1234U, 0U), 0U);

    ASSERT_EQ(PMPool::applyRolledVersionBits(0x20000000UL, 0x0001U, 0x1FFFE000UL), 0x20002000UL);
    // Zero bits still clear the masked range of the job version.
    ASSERT_EQ(PMPool::applyRolledVersionBits(0x3FFFFFFFUL, 0U, 0x1FFFE000UL), 0x20001FFFUL);
    // No mask: the job version unchanged.
    ASSERT_EQ(PMPool::applyRolledVersionBits(0x3FFFFFFFUL, 0xFFFFU, 0U), 0x3FFFFFFFUL);
}

TEST(zero_hash_saturates_both_difficulty_widths)
{
    const uint8_t zero[32] = {};
    ASSERT_TRUE(PMPool::hashToDifficulty64(zero) == UINT64_MAX);
    ASSERT_TRUE(PMPool::targetToDifficulty(zero) == UINT32_MAX);
}

// ---------------------------------------------------------------------------
// Coinbase hashed in parts (any size)
// ---------------------------------------------------------------------------

TEST(double_sha256_in_parts_equals_the_joined_message)
{
    uint8_t message[300];
    for (size_t i = 0; i < sizeof(message); i++)
    {
        message[i] = static_cast<uint8_t>((i * 7U) + 3U);
    }
    const PMHelpers::ByteSpan parts[4] = {
        {message, 41U}, {nullptr, 0U}, {message + 41, 64U}, {message + 105, 195U}};
    uint8_t joined[32] = {};
    uint8_t in_parts[32] = {};
    ASSERT_TRUE(PMHelpers::doubleSha256(message, sizeof(message), joined));
    ASSERT_TRUE(PMHelpers::doubleSha256Parts(parts, 4U, in_parts));
    ASSERT_EQ(std::memcmp(joined, in_parts, 32U), 0);

    const PMHelpers::ByteSpan bad[1] = {{nullptr, 5U}};
    ASSERT_FALSE(PMHelpers::doubleSha256Parts(bad, 1U, in_parts));
}

/// Merkle root the slow way: join the coinbase, hash it, fold the branches.
static void referenceMerkleRoot(const PMPool::StratumJob &job, const uint8_t *en1, size_t en1_len,
                                const uint8_t *en2, size_t en2_len, uint8_t out[32])
{
    static uint8_t joined[PMPool::kMaxCoinbase1Size + 64U + PMPool::kMaxCoinbase2Size];
    size_t len = 0U;
    std::memcpy(joined + len, job.coinb1, job.coinb1_len);
    len += job.coinb1_len;
    std::memcpy(joined + len, en1, en1_len);
    len += en1_len;
    std::memcpy(joined + len, en2, en2_len);
    len += en2_len;
    std::memcpy(joined + len, job.coinb2, job.coinb2_len);
    len += job.coinb2_len;
    uint8_t coinbase_hash[32] = {};
    ASSERT_TRUE(PMHelpers::doubleSha256(joined, len, coinbase_hash));
    ASSERT_TRUE(PMHelpers::computeMerkleRoot(coinbase_hash, job.merkle_branches,
                                             job.merkle_branch_count, out));
}

/* OCEAN's TIDES coinbase pays many miners, so coinb2 runs to tens of KB. */
TEST(a_coinbase_of_tens_of_kb_builds_the_right_merkle_root)
{
    static uint8_t big_coinb2[30000];
    for (size_t i = 0; i < sizeof(big_coinb2); i++)
    {
        big_coinb2[i] = static_cast<uint8_t>(i ^ (i >> 8));
    }
    PMPool::StratumJob job = makeMinimalJob();
    job.coinb1_len = 200U;
    for (size_t i = 0; i < job.coinb1_len; i++)
    {
        job.coinb1[i] = static_cast<uint8_t>(0xA0U + i);
    }
    job.coinb2 = big_coinb2;
    job.coinb2_len = sizeof(big_coinb2);
    job.merkle_branch_count = 3U;
    for (size_t b = 0; b < 3U; b++)
    {
        std::memset(job.merkle_branches[b], static_cast<int>(0x11U * (b + 1U)), 32U);
    }

    const uint8_t en1[4] = {0x00, 0x11, 0x22, 0x33};
    const uint8_t en2[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    PMAsic::MiningWork work = {};
    ASSERT_EQ(PMPool::buildMiningWork(job, "00112233", en2, 8, 1.0, &work), ESP_OK);

    uint8_t expected[32] = {};
    referenceMerkleRoot(job, en1, sizeof(en1), en2, sizeof(en2), expected);
    ASSERT_EQ(std::memcmp(work.merkle_root, expected, 32U), 0);
    // Too big for the inline rebuild context: offered by reference with the prefix and
    // branches, for a driver to copy and check (or to mine this root as it is).
    ASSERT_FALSE(work.rebuild_context_valid);
    ASSERT_TRUE(work.coinbase_suffix_ext == big_coinb2);
    ASSERT_EQ(work.coinbase_suffix_ext_len, sizeof(big_coinb2));
    ASSERT_EQ(work.coinbase_prefix_len, 204U); // coinb1 200 + extranonce1 4
    ASSERT_EQ(work.merkle_branch_count, 3U);
}

TEST(a_small_coinbase_keeps_the_rebuild_context)
{
    PMPool::StratumJob job = makeMinimalJob();
    const uint8_t en1[4] = {0x00, 0x11, 0x22, 0x33};
    const uint8_t en2[4] = {9, 8, 7, 6};
    PMAsic::MiningWork work = {};
    ASSERT_EQ(PMPool::buildMiningWork(job, "00112233", en2, 4, 1.0, &work), ESP_OK);

    uint8_t expected[32] = {};
    referenceMerkleRoot(job, en1, sizeof(en1), en2, sizeof(en2), expected);
    ASSERT_EQ(std::memcmp(work.merkle_root, expected, 32U), 0);
    ASSERT_TRUE(work.rebuild_context_valid);
    ASSERT_EQ(work.coinbase_prefix_len, 5U); // coinb1 + extranonce1
    ASSERT_EQ(work.coinbase_suffix_len, 1U);
    ASSERT_EQ(work.coinbase_suffix[0], 0x02U);
}

TEST(a_job_without_coinb2_storage_is_refused)
{
    PMPool::StratumJob job = makeMinimalJob();
    job.coinb2 = nullptr;
    PMAsic::MiningWork work = {};
    const uint8_t en2[1] = {1};
    ASSERT_EQ(PMPool::buildMiningWork(job, "00112233", en2, 1, 1.0, &work), ESP_ERR_INVALID_ARG);
}

PM_HOST_TEST_MAIN()
