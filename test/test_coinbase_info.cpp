// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_coinbase_info.cpp
 * @brief Host tests for the pool job summary the status screens draw (pool/coinbase_info)
 *
 * The block height and scriptSig text of a coinbase, and the network difficulty of a job's nbits.
 * The reference job is a real mining.notify from pool.powermining.io:3333: height 973515, tag
 * "pool.powermining.io", nbits 17020093.
 */

#include "pool/coinbase_info.h"
#include "host_test.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace
{

size_t fromHex(const char *hex, uint8_t *out, size_t out_len)
{
    size_t n = 0U;
    while ((hex[0] != '\0') && (hex[1] != '\0') && (n < out_len))
    {
        const char pair[3] = {hex[0], hex[1], '\0'};
        out[n] = static_cast<uint8_t>(std::strtoul(pair, nullptr, 16));
        n++;
        hex += 2;
    }
    return n;
}

// coinb1 of the reference job: version, one input, null outpoint, scriptSig length 0x23,
// height push 03 cbda0e, then "pool.powermining.io"; the extranonce follows.
const char *const kCoinb1Hex =
    "02000000010000000000000000000000000000000000000000000000000000000000000000ffffffff"
    "2303cbda0e706f6f6c2e706f7765726d696e696e672e696f";
// coinb2 starts with the input's sequence: the scriptSig ended with the extranonce.
const char *const kCoinb2Hex = "ffffffff02805fb11200000000160014ced35e99291446e6cc5061";
// extranonce1 d42a598d (4 bytes) + extranonce2 size 8.
constexpr size_t kExtranonceLen = 12U;

} // namespace

TEST(the_reference_job_decodes_to_its_height_and_pool_tag)
{
    uint8_t coinb1[128] = {};
    uint8_t coinb2[64] = {};
    const size_t coinb1_len = fromHex(kCoinb1Hex, coinb1, sizeof(coinb1));
    const size_t coinb2_len = fromHex(kCoinb2Hex, coinb2, sizeof(coinb2));
    PMPool::PoolJobSummary job = {};
    ASSERT_TRUE(PMPool::decodeCoinbase(coinb1, coinb1_len, coinb2, coinb2_len, kExtranonceLen, &job));
    ASSERT_EQ(job.block_height, 973515U);
    ASSERT_STREQ(job.coinbase_tag, "pool.powermining.io");
}

TEST(text_after_the_extranonce_continues_the_tag_and_binary_reads_as_dots)
{
    // scriptSig: height push 03 010203, "ab", 4 extranonce bytes, then 0x00 "cd" 0x01.
    uint8_t prefix[64] = {};
    size_t n = 0U;
    for (size_t i = 0U; i < 41U; i++)
    {
        prefix[n++] = 0U;
    }
    prefix[n++] = 1U + 3U + 2U + 4U + 4U; // scriptSig length
    prefix[n++] = 3U;
    prefix[n++] = 0x01U;
    prefix[n++] = 0x02U;
    prefix[n++] = 0x03U;
    prefix[n++] = 'a';
    prefix[n++] = 'b';
    const uint8_t suffix[] = {0x00U, 'c', 'd', 0x01U, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
    PMPool::PoolJobSummary job = {};
    ASSERT_TRUE(PMPool::decodeCoinbase(prefix, n, suffix, sizeof(suffix), 4U, &job));
    ASSERT_EQ(job.block_height, 0x030201U);
    ASSERT_STREQ(job.coinbase_tag, "ab.cd");
}

TEST(a_long_tag_is_cut_to_the_buffer)
{
    uint8_t prefix[160] = {};
    prefix[41] = 1U + 1U + 90U;
    prefix[42] = 1U;
    prefix[43] = 7U;
    for (size_t i = 0U; i < 90U; i++)
    {
        prefix[44U + i] = static_cast<uint8_t>('A' + (i % 26U));
    }
    PMPool::PoolJobSummary job = {};
    ASSERT_TRUE(PMPool::decodeCoinbase(prefix, 44U + 90U, nullptr, 0U, 0U, &job));
    ASSERT_EQ(job.block_height, 7U);
    ASSERT_EQ(std::strlen(job.coinbase_tag), PMPool::kMaxCoinbaseTagLength - 1U);
}

TEST(a_malformed_coinbase_reports_nothing)
{
    uint8_t prefix[64] = {};
    PMPool::PoolJobSummary job = {};
    job.block_height = 99U;
    // Too short to reach the scriptSig.
    ASSERT_FALSE(PMPool::decodeCoinbase(prefix, 40U, nullptr, 0U, 0U, &job));
    ASSERT_EQ(job.block_height, 0U);
    // A height push longer than four bytes is not a BIP34 height.
    prefix[41] = 10U;
    prefix[42] = 6U;
    ASSERT_FALSE(PMPool::decodeCoinbase(prefix, 50U, nullptr, 0U, 0U, &job));
    // The push runs past the prefix.
    prefix[42] = 3U;
    ASSERT_FALSE(PMPool::decodeCoinbase(prefix, 44U, nullptr, 0U, 0U, &job));
    ASSERT_STREQ(job.coinbase_tag, "");
    ASSERT_FALSE(PMPool::decodeCoinbase(nullptr, 0U, nullptr, 0U, 0U, &job));
}

namespace
{

void put64(uint8_t *at, uint64_t v)
{
    for (size_t i = 0U; i < 8U; i++)
    {
        at[i] = static_cast<uint8_t>(v >> (8U * i));
    }
}

/** coinb2: the input's sequence, @p n outputs of @p values with 3-byte scripts, locktime. */
size_t coinb2With(const uint64_t *values, size_t n, uint8_t *out)
{
    size_t at = 0U;
    for (size_t i = 0U; i < 4U; i++)
    {
        out[at++] = 0xFFU;
    }
    out[at++] = static_cast<uint8_t>(n);
    for (size_t i = 0U; i < n; i++)
    {
        put64(out + at, values[i]);
        at += 8U;
        out[at++] = 3U;
        out[at++] = 0xA9U;
        out[at++] = 0x14U;
        out[at++] = static_cast<uint8_t>(i);
    }
    for (size_t i = 0U; i < 4U; i++)
    {
        out[at++] = 0U;
    }
    return at;
}

} // namespace

TEST(the_largest_coinbase_output_is_the_block_reward)
{
    uint8_t coinb1[128] = {};
    const size_t coinb1_len = fromHex(kCoinb1Hex, coinb1, sizeof(coinb1));
    // eCash: the miner's 58% and fees, the miner fund's 32%, staking rewards' 10% (in sats,
    // 100 to the XEC), and a zero-value commitment.
    const uint64_t ecash[4] = {181250000ULL + 12345ULL, 100000000ULL, 31250000ULL, 0ULL};
    uint8_t coinb2[128] = {};
    size_t coinb2_len = coinb2With(ecash, 4U, coinb2);
    PMPool::PoolJobSummary job = {};
    ASSERT_TRUE(PMPool::decodeCoinbase(coinb1, coinb1_len, coinb2, coinb2_len, kExtranonceLen, &job));
    ASSERT_EQ(job.reward_sats, 181262345ULL);
    ASSERT_EQ(job.block_height, 973515U);

    // A solo Bitcoin pool's fee output beside the miner's.
    const uint64_t solo[2] = {6250000ULL, 306250000ULL};
    coinb2_len = coinb2With(solo, 2U, coinb2);
    ASSERT_TRUE(PMPool::decodeCoinbase(coinb1, coinb1_len, coinb2, coinb2_len, kExtranonceLen, &job));
    ASSERT_EQ(job.reward_sats, 306250000ULL);

    // Cut short (a script past the end), or the reference job's abbreviated coinb2: unknown.
    ASSERT_TRUE(PMPool::decodeCoinbase(coinb1, coinb1_len, coinb2, coinb2_len - 6U, kExtranonceLen, &job));
    ASSERT_EQ(job.reward_sats, 0ULL);
    const size_t ref_len = fromHex(kCoinb2Hex, coinb2, sizeof(coinb2));
    ASSERT_TRUE(PMPool::decodeCoinbase(coinb1, coinb1_len, coinb2, ref_len, kExtranonceLen, &job));
    ASSERT_EQ(job.reward_sats, 0ULL);
}

TEST(network_difficulty_follows_the_compact_target)
{
    // The genesis target (0x1d00ffff) is difficulty 1.
    ASSERT_NEAR(PMPool::networkDifficultyFromNbits(0x1D00FFFFU), 1.0, 1e-9);
    // The reference job: 140.58 T.
    ASSERT_NEAR(PMPool::networkDifficultyFromNbits(0x17020093U) / 1.0e12, 140.58, 0.01);
    // Block 100,000 (nbits 1b04864c): 14484.16.
    ASSERT_NEAR(PMPool::networkDifficultyFromNbits(0x1B04864CU), 14484.16, 0.01);
    ASSERT_NEAR(PMPool::networkDifficultyFromNbits(0U), 0.0, 0.0);
    ASSERT_NEAR(PMPool::networkDifficultyFromNbits(0x1D800000U), 0.0, 0.0); // negative target
}

PM_HOST_TEST_MAIN()
