// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sha256d.cpp
 * @brief Host tests for PMHelpers::doubleSha256 / computeMerkleRoot
 *
 * One double SHA-256 and merkle fold for the pool, Stratum V2 and the A3197 work-header rebuild
 * (which carried its own software SHA-256).
 */

#include "helpers/crypto/sha256d.h"
#include "host_test.h"
#include <cstdio>
#include <cstring>

using PMHelpers::kSha256Bytes;

namespace
{

std::string toHex(const uint8_t *data, size_t len)
{
    std::string out;
    char byte[3] = {};
    for (size_t i = 0U; i < len; i++)
    {
        std::snprintf(byte, sizeof(byte), "%02x", static_cast<unsigned>(data[i]));
        out += byte;
    }
    return out;
}

} // namespace

TEST(double_sha256_matches_known_vectors)
{
    uint8_t digest[kSha256Bytes] = {};
    ASSERT_TRUE(PMHelpers::doubleSha256(nullptr, 0U, digest));
    ASSERT_STREQ(toHex(digest, sizeof(digest)),
                 "5df6e0e2761359d30a8275058e299fcc0381534545f55cf43e41983f5d4c9456");

    // Bitcoin genesis block header -> its (byte-reversed) block hash.
    const char *header_hex =
        "0100000000000000000000000000000000000000000000000000000000000000000000003ba3edfd7a7b12"
        "b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a29ab5f49ffff001d1dac2b7c";
    uint8_t header[80] = {};
    for (size_t i = 0U; i < sizeof(header); i++)
    {
        unsigned value = 0U;
        (void)std::sscanf(&header_hex[2U * i], "%2x", &value);
        header[i] = static_cast<uint8_t>(value);
    }
    ASSERT_TRUE(PMHelpers::doubleSha256(header, sizeof(header), digest));
    ASSERT_STREQ(toHex(digest, sizeof(digest)),
                 "6fe28c0ab6f1b372c1a6a246ae63f74f931e8365e15a089c68d6190000000000");
}

TEST(double_sha256_rejects_missing_buffers)
{
    uint8_t digest[kSha256Bytes] = {};
    ASSERT_FALSE(PMHelpers::doubleSha256(nullptr, 4U, digest));
    const uint8_t data[1] = {0U};
    ASSERT_FALSE(PMHelpers::doubleSha256(data, sizeof(data), nullptr));
}

TEST(merkle_root_folds_the_coinbase_hash_over_each_branch)
{
    uint8_t coinbase_hash[kSha256Bytes] = {};
    uint8_t branches[2][kSha256Bytes] = {};
    for (size_t i = 0U; i < kSha256Bytes; i++)
    {
        coinbase_hash[i] = static_cast<uint8_t>(i);
        branches[0][i] = static_cast<uint8_t>(0x80U + i);
        branches[1][i] = static_cast<uint8_t>(0xFFU - i);
    }

    uint8_t root[kSha256Bytes] = {};
    ASSERT_TRUE(PMHelpers::computeMerkleRoot(coinbase_hash, branches, 0U, root));
    ASSERT_TRUE(std::memcmp(root, coinbase_hash, kSha256Bytes) == 0);

    uint8_t expected[kSha256Bytes] = {};
    uint8_t concat[2U * kSha256Bytes] = {};
    std::memcpy(expected, coinbase_hash, kSha256Bytes);
    for (size_t b = 0U; b < 2U; b++)
    {
        std::memcpy(concat, expected, kSha256Bytes);
        std::memcpy(&concat[kSha256Bytes], branches[b], kSha256Bytes);
        ASSERT_TRUE(PMHelpers::doubleSha256(concat, sizeof(concat), expected));
    }
    ASSERT_TRUE(PMHelpers::computeMerkleRoot(coinbase_hash, branches, 2U, root));
    ASSERT_TRUE(std::memcmp(root, expected, kSha256Bytes) == 0);

    // In place: the coinbase hash buffer may also receive the root.
    ASSERT_TRUE(PMHelpers::computeMerkleRoot(coinbase_hash, branches, 2U, coinbase_hash));
    ASSERT_TRUE(std::memcmp(coinbase_hash, expected, kSha256Bytes) == 0);

    ASSERT_FALSE(PMHelpers::computeMerkleRoot(coinbase_hash, nullptr, 1U, root));
}

PM_HOST_TEST_MAIN()
