// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sv2_noise_primitives.cpp
 * @brief Host-based tests for the Stratum V2 Noise hashing and key-decoding
 *        primitives
 *
 * Covers the parts of the Noise layer that need no elliptic-curve or AEAD
 * support: SHA-256, HMAC-SHA256, the Noise HKDF, and base58-check decoding of
 * the pool authority key. The handshake itself needs secp256k1 and
 * ChaCha20-Poly1305 and is tested in test_sv2_noise.cpp.
 */

#include "pool/sv2/sv2_authority.h"
#include "pool/sv2/sv2_hash.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using namespace PMPool::Sv2;

namespace
{

/// Parse a lowercase hex literal into bytes; test helper only.
size_t fromHex(const char *hex, uint8_t *out, size_t out_cap)
{
    const size_t len = std::strlen(hex) / 2U;
    if (len > out_cap)
    {
        return 0U;
    }
    for (size_t i = 0U; i < len; i++)
    {
        unsigned int value = 0U;
        (void)std::sscanf(&hex[i * 2U], "%2x", &value);
        out[i] = static_cast<uint8_t>(value);
    }
    return len;
}

bool equalsHex(const uint8_t *data, size_t len, const char *hex)
{
    uint8_t expected[64] = {};
    const size_t expected_len = fromHex(hex, expected, sizeof(expected));
    return (expected_len == len) && (std::memcmp(data, expected, len) == 0);
}

} // namespace

// ============================================================================
// Hashing
// ============================================================================

TEST(sha256_matches_known_vector)
{
    uint8_t digest[kSha256Bytes] = {};
    const char *input = "abc";
    ASSERT_TRUE(sha256(static_cast<const uint8_t *>(static_cast<const void *>(input)), 3U, digest));
    ASSERT_TRUE(equalsHex(digest, sizeof(digest),
                          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

TEST(sha256_concat_equals_manual_concatenation)
{
    const char *whole = "hello world";
    uint8_t direct[kSha256Bytes] = {};
    ASSERT_TRUE(
        sha256(static_cast<const uint8_t *>(static_cast<const void *>(whole)), 11U, direct));

    uint8_t joined[kSha256Bytes] = {};
    const char *first = "hello ";
    const char *second = "world";
    ASSERT_TRUE(sha256Concat(static_cast<const uint8_t *>(static_cast<const void *>(first)), 6U,
                             static_cast<const uint8_t *>(static_cast<const void *>(second)), 5U,
                             joined));

    ASSERT_EQ(std::memcmp(direct, joined, sizeof(direct)), 0);
}

// ============================================================================
// HMAC, against RFC 4231
// ============================================================================

TEST(hmac_sha256_rfc4231_case_1)
{
    uint8_t key[20];
    std::memset(key, 0x0B, sizeof(key));
    const char *data = "Hi There";

    uint8_t mac[kSha256Bytes] = {};
    ASSERT_TRUE(hmacSha256(key, sizeof(key),
                           static_cast<const uint8_t *>(static_cast<const void *>(data)), 8U, mac));
    ASSERT_TRUE(equalsHex(mac, sizeof(mac),
                          "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
}

TEST(hmac_sha256_rfc4231_case_2)
{
    const char *key = "Jefe";
    const char *data = "what do ya want for nothing?";

    uint8_t mac[kSha256Bytes] = {};
    ASSERT_TRUE(hmacSha256(static_cast<const uint8_t *>(static_cast<const void *>(key)), 4U,
                           static_cast<const uint8_t *>(static_cast<const void *>(data)), 28U,
                           mac));
    ASSERT_TRUE(equalsHex(mac, sizeof(mac),
                          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
}

TEST(hmac_sha256_hashes_overlong_keys)
{
    // RFC 2104 folds a key longer than the block down with the hash first.
    uint8_t long_key[131];
    std::memset(long_key, 0xAA, sizeof(long_key));

    uint8_t folded[kSha256Bytes] = {};
    ASSERT_TRUE(sha256(long_key, sizeof(long_key), folded));

    const char *data = "x";
    uint8_t via_long[kSha256Bytes] = {};
    uint8_t via_folded[kSha256Bytes] = {};
    ASSERT_TRUE(hmacSha256(long_key, sizeof(long_key),
                           static_cast<const uint8_t *>(static_cast<const void *>(data)), 1U,
                           via_long));
    ASSERT_TRUE(hmacSha256(folded, sizeof(folded),
                           static_cast<const uint8_t *>(static_cast<const void *>(data)), 1U,
                           via_folded));
    ASSERT_EQ(std::memcmp(via_long, via_folded, kSha256Bytes), 0);
}

// ============================================================================
// Noise HKDF
// ============================================================================

TEST(noise_protocol_name_seeds_the_expected_hash)
{
    // h = SHA256(protocol_name), then h = SHA256(h) for the empty prologue.
    const char *name = "Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256";
    uint8_t h[kSha256Bytes] = {};
    ASSERT_TRUE(sha256(static_cast<const uint8_t *>(static_cast<const void *>(name)),
                       std::strlen(name), h));
    ASSERT_TRUE(equalsHex(h, sizeof(h),
                          "2eb47881208e9eee1f669f67c66ee70ea9ea88090d503fe830dc4bc83e29bf10"));

    uint8_t h2[kSha256Bytes] = {};
    ASSERT_TRUE(sha256(h, sizeof(h), h2));
    ASSERT_TRUE(equalsHex(h2, sizeof(h2),
                          "922fa32e4f487c0d59caa3bed7899ce3d98db7e13dbd3b7cf2d23dd433dc6104"));
}

TEST(noise_hkdf2_matches_reference_chain)
{
    uint8_t chaining_key[kSha256Bytes] = {};
    ASSERT_EQ(fromHex("2eb47881208e9eee1f669f67c66ee70ea9ea88090d503fe830dc4bc83e29bf10",
                      chaining_key, sizeof(chaining_key)),
              kSha256Bytes);

    const uint8_t input[32] = {};
    uint8_t out1[kSha256Bytes] = {};
    uint8_t out2[kSha256Bytes] = {};
    ASSERT_TRUE(noiseHkdf2(chaining_key, input, sizeof(input), out1, out2));

    ASSERT_TRUE(equalsHex(out1, sizeof(out1),
                          "c00718baa81a0d44396c6574108f16112bda634c689103c465a56cfd2711a0ce"));
    ASSERT_TRUE(equalsHex(out2, sizeof(out2),
                          "85116fc4f980c6af8fec245e25e0fe454154a661c5141e782d5d595d752b6f3c"));
}

TEST(noise_hkdf2_accepts_empty_input_for_split)
{
    // Split() derives the two session keys from the chaining key alone.
    uint8_t chaining_key[kSha256Bytes] = {};
    ASSERT_EQ(fromHex("2eb47881208e9eee1f669f67c66ee70ea9ea88090d503fe830dc4bc83e29bf10",
                      chaining_key, sizeof(chaining_key)),
              kSha256Bytes);

    uint8_t out1[kSha256Bytes] = {};
    uint8_t out2[kSha256Bytes] = {};
    ASSERT_TRUE(noiseHkdf2(chaining_key, nullptr, 0U, out1, out2));

    ASSERT_TRUE(equalsHex(out1, sizeof(out1),
                          "c083e7048e683973232c5908d8b85f38d1941a9986baa2cb6900df16fd88fd2f"));
    ASSERT_TRUE(equalsHex(out2, sizeof(out2),
                          "a360ffa1742afd21a9a77879035d289fb38498c43db9c1a20f93c22d1be4c2fc"));
    // The two outputs must differ, or sending and receiving would share a key.
    ASSERT_TRUE(std::memcmp(out1, out2, kSha256Bytes) != 0);
}

// ============================================================================
// base58 and the authority key
// ============================================================================

TEST(base58_decodes_a_known_bitcoin_address)
{
    uint8_t decoded[64] = {};
    size_t decoded_len = 0U;
    ASSERT_EQ(base58Decode("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", decoded, sizeof(decoded),
                           &decoded_len),
              ESP_OK);
    ASSERT_EQ(decoded_len, 25U);
    // Leading '1' must survive as a leading zero byte.
    ASSERT_EQ(decoded[0], 0x00U);
    ASSERT_TRUE(equalsHex(decoded, decoded_len,
                          "0077bff20c60e522dfaa3350c39b030a5d004e839af415766b"));
}

TEST(base58_rejects_characters_outside_the_alphabet)
{
    uint8_t decoded[64] = {};
    size_t decoded_len = 0U;
    // 0, O, I and l are deliberately absent from the base58 alphabet.
    ASSERT_EQ(base58Decode("0OIl", decoded, sizeof(decoded), &decoded_len), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(base58Decode("", decoded, sizeof(decoded), &decoded_len), ESP_ERR_INVALID_ARG);
}

TEST(authority_key_decodes_reference_implementation_form)
{
    /* The reference implementation's own test authority key. Its base58-check
     * payload is a two-byte type tag of 1 followed by the 32-byte x-only key. */
    uint8_t key[kAuthorityKeyBytes] = {};
    ASSERT_EQ(decodeAuthorityKey("9auqWEzQDVyd2oe1JVGFLMLHZtCo2FFqZwtKA5gd9xbuEu7PH72", key),
              ESP_OK);
    ASSERT_TRUE(equalsHex(key, sizeof(key),
                          "24ee3c3804a1aaa4c03b80ea19f7a5863c916e8994b7db94a3bad7ee092b6ce7"));
}

TEST(authority_key_decodes_bare_xonly_form)
{
    // A base58-check string whose payload is the bare 32-byte key, as the
    // specification describes PUBKEY.
    uint8_t key[kAuthorityKeyBytes] = {};
    ASSERT_EQ(decodeAuthorityKey("16qJFWMMHFy3xDdLmvUeyc2S6FrWRhJP51HsvDYdz9d1FsYG", key), ESP_OK);
    for (size_t i = 0U; i < kAuthorityKeyBytes; i++)
    {
        ASSERT_EQ(key[i], static_cast<uint8_t>(i));
    }
}

TEST(authority_key_rejects_a_bad_checksum)
{
    uint8_t key[kAuthorityKeyBytes] = {};
    // Same key with its last character changed, so the checksum no longer holds.
    ASSERT_EQ(decodeAuthorityKey("9auqWEzQDVyd2oe1JVGFLMLHZtCo2FFqZwtKA5gd9xbuEu7PH73", key),
              ESP_ERR_INVALID_CRC);
}

TEST(authority_key_rejects_a_wrong_sized_payload)
{
    uint8_t key[kAuthorityKeyBytes] = {};
    // A valid base58-check string, but it carries a 21-byte address payload.
    ASSERT_EQ(decodeAuthorityKey("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", key), ESP_ERR_INVALID_SIZE);
}

PM_HOST_TEST_MAIN()
