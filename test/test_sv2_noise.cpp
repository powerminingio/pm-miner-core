// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sv2_noise.cpp
 * @brief Host-based tests for the Stratum V2 Noise_NX handshake
 *
 * test_sv2_noise_primitives exercises only the hash and base58 helpers, so it
 * cannot notice a missing step in the handshake itself.
 *
 * The centrepiece is therefore a known-answer test. vectors/sv2_noise_vector.h
 * holds a complete handshake generated independently of this code (chain
 * transcribed from the spec, curve work from libsecp256k1), and the RNG stub is
 * seeded with the same ephemeral material the vector was built from, so
 * writeAct1/readAct2 must reproduce it byte for byte. Anything that perturbs
 * the h chain, the chaining key, the ECDH or the cipher breaks these tests.
 */

#include "pool/sv2/sv2_noise.h"
#include "pool/sv2/sv2_authority.h"
#include "vectors/sv2_noise_vector.h"

#include "esp_random.h"
#include "psa/crypto.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using namespace PMPool;
using namespace PMPool::Sv2;

#define ASSERT_MEM_EQ(got, want, len)                                                              \
    do                                                                                             \
    {                                                                                              \
        if (std::memcmp((got), (want), (len)) != 0)                                                \
        {                                                                                          \
            std::fprintf(stderr, "  FAIL: %s:%d: %s != %s\n", __FILE__, __LINE__, #got, #want);    \
            dumpMismatch(static_cast<const uint8_t *>(static_cast<const void *>(got)),          \
                         static_cast<const uint8_t *>(static_cast<const void *>(want)), (len));    \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

static void dumpMismatch(const uint8_t *got, const uint8_t *want, size_t len)
{
    std::fprintf(stderr, "    got : ");
    for (size_t i = 0U; i < len; i++)
    {
        std::fprintf(stderr, "%02x", got[i]);
    }
    std::fprintf(stderr, "\n    want: ");
    for (size_t i = 0U; i < len; i++)
    {
        std::fprintf(stderr, "%02x", want[i]);
    }
    std::fprintf(stderr, "\n");
}

namespace
{

/// The RNG stream writeAct1() consumes: ephemeral secret first, then aux.
uint8_t g_random_stream[64];

void seedVectorRandomness()
{
    std::memcpy(g_random_stream, Sv2NoiseVector::kInitiatorSecret, 32U);
    std::memcpy(g_random_stream + 32, Sv2NoiseVector::kInitiatorAux, 32U);
    pm_test_set_random_stream(g_random_stream, sizeof(g_random_stream));
}

/* The secp256k1 context is created lazily on the first handshake call and
 * randomizes itself from esp_fill_random(), which would eat the first 32 bytes
 * of a seeded stream. Force that to happen once, unseeded, before any vector
 * test runs, so writeAct1() draws exactly the secret and aux the vector used. */
void warmUpSecpContext()
{
    pm_test_set_random_stream(nullptr, 0U);
    NoiseHandshake hs;
    uint8_t scratch[kNoiseAct1Bytes] = {};
    size_t scratch_len = 0U;
    (void)hs.writeAct1(scratch, sizeof(scratch), &scratch_len);
}

/// Run act 1 from the vector's fixed randomness.
void beginVectorHandshake(NoiseHandshake &hs, uint8_t *act1, size_t *act1_len)
{
    seedVectorRandomness();
    ASSERT_EQ(hs.writeAct1(act1, kNoiseAct1Bytes, act1_len), ESP_OK);
    hs.setAuthorityKey(Sv2NoiseVector::kAuthorityPubkey);
}

} // namespace

// ============================================================================
// The host ChaCha20-Poly1305 stub itself
// ============================================================================

/* If this fails, every other result in this file is meaningless: the stub, not
 * the firmware, is wrong. Vector from RFC 8439 s2.8.2. */
TEST(chachapoly_rfc8439_vector)
{
    const uint8_t key[32] = {0x80U, 0x81U, 0x82U, 0x83U, 0x84U, 0x85U, 0x86U, 0x87U,
                             0x88U, 0x89U, 0x8AU, 0x8BU, 0x8CU, 0x8DU, 0x8EU, 0x8FU,
                             0x90U, 0x91U, 0x92U, 0x93U, 0x94U, 0x95U, 0x96U, 0x97U,
                             0x98U, 0x99U, 0x9AU, 0x9BU, 0x9CU, 0x9DU, 0x9EU, 0x9FU};
    const uint8_t nonce[12] = {0x07U, 0x00U, 0x00U, 0x00U, 0x40U, 0x41U,
                               0x42U, 0x43U, 0x44U, 0x45U, 0x46U, 0x47U};
    const uint8_t ad[12] = {0x50U, 0x51U, 0x52U, 0x53U, 0xC0U, 0xC1U,
                            0xC2U, 0xC3U, 0xC4U, 0xC5U, 0xC6U, 0xC7U};
    const char *plaintext = "Ladies and Gentlemen of the class of '99: If I could offer you "
                            "only one tip for the future, sunscreen would be it.";
    const size_t pt_len = std::strlen(plaintext);

    const uint8_t expected_tag[16] = {0x1AU, 0xE1U, 0x0BU, 0x59U, 0x4FU, 0x09U, 0xE2U, 0x6AU,
                                      0x7EU, 0x90U, 0x2EU, 0xCBU, 0xD0U, 0x60U, 0x06U, 0x91U};

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CHACHA20_POLY1305);
    psa_set_key_type(&attr, PSA_KEY_TYPE_CHACHA20);
    psa_set_key_bits(&attr, 256U);
    psa_key_id_t id = PSA_KEY_ID_NULL;
    ASSERT_EQ(psa_import_key(&attr, key, sizeof(key), &id), PSA_SUCCESS);

    uint8_t out[256] = {};
    size_t out_len = 0U;
    ASSERT_EQ(psa_aead_encrypt(id, PSA_ALG_CHACHA20_POLY1305, nonce, sizeof(nonce), ad, sizeof(ad),
                               reinterpret_cast<const uint8_t *>(plaintext), pt_len, out,
                               sizeof(out), &out_len),
              PSA_SUCCESS);
    ASSERT_EQ(out_len, pt_len + 16U);
    ASSERT_EQ(out[0], 0xD3U);
    ASSERT_EQ(out[1], 0x1AU);
    ASSERT_MEM_EQ(out + pt_len, expected_tag, 16U);

    uint8_t back[256] = {};
    size_t back_len = 0U;
    ASSERT_EQ(psa_aead_decrypt(id, PSA_ALG_CHACHA20_POLY1305, nonce, sizeof(nonce), ad, sizeof(ad),
                               out, out_len, back, sizeof(back), &back_len),
              PSA_SUCCESS);
    ASSERT_EQ(back_len, pt_len);
    ASSERT_MEM_EQ(back, plaintext, pt_len);

    ASSERT_EQ(psa_destroy_key(id), PSA_SUCCESS);
}

/* Like real PSA, the stub refuses a key used outside its policy, so a firmware
 * import that drops the usage flags or the algorithm fails on the host too. */
TEST(chachapoly_stub_enforces_key_policy)
{
    const uint8_t key[32] = {};
    const uint8_t nonce[12] = {};
    uint8_t out[32] = {};
    size_t out_len = 0U;

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_CHACHA20);
    psa_set_key_bits(&attr, 256U);
    psa_key_id_t bare = PSA_KEY_ID_NULL;
    ASSERT_EQ(psa_import_key(&attr, key, sizeof(key), &bare), PSA_SUCCESS);
    ASSERT_EQ(psa_aead_encrypt(bare, PSA_ALG_CHACHA20_POLY1305, nonce, sizeof(nonce), nullptr, 0U,
                               nullptr, 0U, out, sizeof(out), &out_len),
              PSA_ERROR_NOT_PERMITTED);
    ASSERT_EQ(psa_destroy_key(bare), PSA_SUCCESS);

    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CHACHA20_POLY1305);
    psa_key_id_t encrypt_only = PSA_KEY_ID_NULL;
    ASSERT_EQ(psa_import_key(&attr, key, sizeof(key), &encrypt_only), PSA_SUCCESS);
    ASSERT_EQ(psa_aead_encrypt(encrypt_only, PSA_ALG_CHACHA20_POLY1305, nonce, sizeof(nonce),
                               nullptr, 0U, nullptr, 0U, out, sizeof(out), &out_len),
              PSA_SUCCESS);
    uint8_t back[16] = {};
    size_t back_len = 0U;
    ASSERT_EQ(psa_aead_decrypt(encrypt_only, PSA_ALG_CHACHA20_POLY1305, nonce, sizeof(nonce),
                               nullptr, 0U, out, out_len, back, sizeof(back), &back_len),
              PSA_ERROR_NOT_PERMITTED);
    ASSERT_EQ(psa_destroy_key(encrypt_only), PSA_SUCCESS);
}

// ============================================================================
// NoiseCipherState
// ============================================================================

TEST(cipher_state_round_trip_and_nonce_advance)
{
    const uint8_t key[kNoiseKeyBytes] = {0x01U};
    NoiseCipherState tx;
    NoiseCipherState rx;
    tx.init(key);
    rx.init(key);
    ASSERT_TRUE(tx.valid());

    const uint8_t plain[5] = {'h', 'e', 'l', 'l', 'o'};
    const uint8_t ad[3] = {0xAAU, 0xBBU, 0xCCU};

    uint8_t ct_first[64] = {};
    size_t ct_first_len = 0U;
    ASSERT_EQ(tx.encrypt(ad, sizeof(ad), plain, sizeof(plain), ct_first, sizeof(ct_first),
                         &ct_first_len),
              ESP_OK);
    ASSERT_EQ(ct_first_len, sizeof(plain) + kNoiseMacBytes);

    uint8_t back[64] = {};
    size_t back_len = 0U;
    ASSERT_EQ(rx.decrypt(ad, sizeof(ad), ct_first, ct_first_len, back, sizeof(back), &back_len),
              ESP_OK);
    ASSERT_EQ(back_len, sizeof(plain));
    ASSERT_MEM_EQ(back, plain, sizeof(plain));

    // Same plaintext under the next counter must differ: the nonce advanced.
    uint8_t ct_second[64] = {};
    size_t ct_second_len = 0U;
    ASSERT_EQ(tx.encrypt(ad, sizeof(ad), plain, sizeof(plain), ct_second, sizeof(ct_second),
                         &ct_second_len),
              ESP_OK);
    ASSERT_EQ(ct_second_len, ct_first_len);
    ASSERT_TRUE(std::memcmp(ct_first, ct_second, ct_first_len) != 0);
}

TEST(cipher_state_rejects_tampered_ciphertext)
{
    const uint8_t key[kNoiseKeyBytes] = {0x02U};
    NoiseCipherState tx;
    NoiseCipherState rx;
    tx.init(key);
    rx.init(key);

    const uint8_t plain[4] = {1U, 2U, 3U, 4U};
    uint8_t ct[64] = {};
    size_t ct_len = 0U;
    ASSERT_EQ(tx.encrypt(nullptr, 0U, plain, sizeof(plain), ct, sizeof(ct), &ct_len), ESP_OK);

    ct[0] = static_cast<uint8_t>(ct[0] ^ 0x01U);
    uint8_t back[64] = {};
    size_t back_len = 0U;
    ASSERT_EQ(rx.decrypt(nullptr, 0U, ct, ct_len, back, sizeof(back), &back_len),
              ESP_ERR_INVALID_MAC);
}

/* A failed authentication must not advance the counter, or one forged frame
 * would desynchronise the session for good. */
TEST(cipher_state_failed_decrypt_does_not_advance_nonce)
{
    const uint8_t key[kNoiseKeyBytes] = {0x03U};
    NoiseCipherState tx;
    NoiseCipherState rx;
    tx.init(key);
    rx.init(key);

    const uint8_t plain[6] = {9U, 8U, 7U, 6U, 5U, 4U};
    uint8_t good[64] = {};
    size_t good_len = 0U;
    ASSERT_EQ(tx.encrypt(nullptr, 0U, plain, sizeof(plain), good, sizeof(good), &good_len), ESP_OK);

    uint8_t forged[64] = {};
    std::memcpy(forged, good, good_len);
    forged[2] = static_cast<uint8_t>(forged[2] ^ 0xFFU);

    uint8_t back[64] = {};
    size_t back_len = 0U;
    ASSERT_EQ(rx.decrypt(nullptr, 0U, forged, good_len, back, sizeof(back), &back_len),
              ESP_ERR_INVALID_MAC);

    // The genuine frame for counter 0 must still decrypt afterwards.
    ASSERT_EQ(rx.decrypt(nullptr, 0U, good, good_len, back, sizeof(back), &back_len), ESP_OK);
    ASSERT_EQ(back_len, sizeof(plain));
    ASSERT_MEM_EQ(back, plain, sizeof(plain));
}

TEST(cipher_state_rejects_use_before_init)
{
    NoiseCipherState cipher;
    ASSERT_TRUE(!cipher.valid());

    const uint8_t plain[2] = {1U, 2U};
    uint8_t out[64] = {};
    size_t out_len = 0U;
    ASSERT_EQ(cipher.encrypt(nullptr, 0U, plain, sizeof(plain), out, sizeof(out), &out_len),
              ESP_ERR_INVALID_STATE);
}

// ============================================================================
// Act 1
// ============================================================================

/* Act 1 is exactly the
 * 64-byte EllSwift key and nothing more, even though step 4 runs
 * EncryptAndHash() over an empty payload. */
TEST(act1_matches_vector_and_is_64_bytes)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;

    seedVectorRandomness();
    ASSERT_EQ(hs.writeAct1(act1, sizeof(act1), &act1_len), ESP_OK);

    ASSERT_EQ(act1_len, kNoiseAct1Bytes);
    ASSERT_EQ(act1_len, 64U);
    ASSERT_MEM_EQ(act1, Sv2NoiseVector::kExpectedAct1, kNoiseAct1Bytes);

    // Secret then aux, 32 bytes each, in that order.
    ASSERT_EQ(pm_test_random_stream_consumed(), 64U);
}

TEST(act1_rejects_undersized_buffer)
{
    NoiseHandshake hs;
    uint8_t small[kNoiseAct1Bytes - 1U] = {};
    size_t len = 0U;
    seedVectorRandomness();
    ASSERT_EQ(hs.writeAct1(small, sizeof(small), &len), ESP_ERR_INVALID_ARG);
}

// ============================================================================
// Act 2 -- the known-answer handshake
// ============================================================================

/* The test that matters most. Removing the MixHash over act 1's empty
 * payload leaves h one SHA256 behind the responder, and this fails with
 * ESP_ERR_INVALID_MAC on the server's static key, as a live pool would. */
TEST(full_handshake_matches_vector)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_OK);
    ASSERT_TRUE(hs.complete());
    ASSERT_TRUE(hs.sendCipher().valid());
    ASSERT_TRUE(hs.recvCipher().valid());
}

/* Split() correctness: the session keys are only right if the transport frames
 * match bytes produced independently, and the initiator must send with the
 * first key and receive with the second. */
TEST(session_keys_match_vector)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);
    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_OK);

    uint8_t ct[128] = {};
    size_t ct_len = 0U;
    ASSERT_EQ(hs.sendCipher().encrypt(nullptr, 0U, Sv2NoiseVector::kTxPlaintext,
                                      sizeof(Sv2NoiseVector::kTxPlaintext), ct, sizeof(ct),
                                      &ct_len),
              ESP_OK);
    ASSERT_EQ(ct_len, sizeof(Sv2NoiseVector::kTxCiphertextNonce0));
    ASSERT_MEM_EQ(ct, Sv2NoiseVector::kTxCiphertextNonce0, ct_len);

    // Second frame on the same cipher uses counter 1.
    ASSERT_EQ(hs.sendCipher().encrypt(nullptr, 0U, Sv2NoiseVector::kTxPlaintext,
                                      sizeof(Sv2NoiseVector::kTxPlaintext), ct, sizeof(ct),
                                      &ct_len),
              ESP_OK);
    ASSERT_MEM_EQ(ct, Sv2NoiseVector::kTxCiphertextNonce1, ct_len);

    uint8_t plain[128] = {};
    size_t plain_len = 0U;
    ASSERT_EQ(hs.recvCipher().decrypt(nullptr, 0U, Sv2NoiseVector::kRxCiphertextNonce0,
                                      sizeof(Sv2NoiseVector::kRxCiphertextNonce0), plain,
                                      sizeof(plain), &plain_len),
              ESP_OK);
    ASSERT_EQ(plain_len, sizeof(Sv2NoiseVector::kRxPlaintext));
    ASSERT_MEM_EQ(plain, Sv2NoiseVector::kRxPlaintext, plain_len);
}

TEST(act2_rejects_tampered_static_key)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    uint8_t act2[kNoiseAct2Bytes] = {};
    std::memcpy(act2, Sv2NoiseVector::kAct2, sizeof(act2));
    act2[70] = static_cast<uint8_t>(act2[70] ^ 0x01U); // inside the encrypted static key

    ASSERT_EQ(hs.readAct2(act2, sizeof(act2), Sv2NoiseVector::kNowInsideWindow),
              ESP_ERR_INVALID_MAC);
    ASSERT_TRUE(!hs.complete());
}

TEST(act2_rejects_tampered_ephemeral_key)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    uint8_t act2[kNoiseAct2Bytes] = {};
    std::memcpy(act2, Sv2NoiseVector::kAct2, sizeof(act2));
    act2[0] = static_cast<uint8_t>(act2[0] ^ 0x01U); // plaintext responder ephemeral

    // A different re changes both h and the ee secret, so the static key fails.
    ASSERT_EQ(hs.readAct2(act2, sizeof(act2), Sv2NoiseVector::kNowInsideWindow),
              ESP_ERR_INVALID_MAC);
}

TEST(act2_rejects_truncated_message)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, kNoiseAct2Bytes - 1U,
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_ERR_INVALID_SIZE);
}

TEST(act2_requires_act1_first)
{
    NoiseHandshake hs;
    hs.setAuthorityKey(Sv2NoiseVector::kAuthorityPubkey);
    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_ERR_INVALID_STATE);
}

TEST(act2_requires_authority_key)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    seedVectorRandomness();
    ASSERT_EQ(hs.writeAct1(act1, sizeof(act1), &act1_len), ESP_OK);
    // Deliberately no setAuthorityKey().
    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_ERR_INVALID_STATE);
}

// ============================================================================
// Certificate validation
// ============================================================================

/* The certificate decrypts fine but is signed by a different authority. This
 * must fail closed -- it is the whole point of pinning the pool's key. */
TEST(certificate_rejects_wrong_authority_key)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    seedVectorRandomness();
    ASSERT_EQ(hs.writeAct1(act1, sizeof(act1), &act1_len), ESP_OK);

    uint8_t wrong[kAuthorityKeyBytes] = {};
    std::memcpy(wrong, Sv2NoiseVector::kAuthorityPubkey, sizeof(wrong));
    wrong[31] = static_cast<uint8_t>(wrong[31] ^ 0x01U);
    hs.setAuthorityKey(wrong);

    const esp_err_t err = hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                                      Sv2NoiseVector::kNowInsideWindow);
    ASSERT_TRUE(err != ESP_OK);
    ASSERT_TRUE(!hs.complete());
}

TEST(certificate_rejects_expired_window)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNotValidAfter + 1U),
              ESP_ERR_INVALID_STATE);
    ASSERT_TRUE(!hs.complete());
}

TEST(certificate_rejects_not_yet_valid_window)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kValidFrom - 1U),
              ESP_ERR_INVALID_STATE);
}

TEST(certificate_accepts_window_boundaries)
{
    {
        NoiseHandshake hs;
        uint8_t act1[kNoiseAct1Bytes] = {};
        size_t act1_len = 0U;
        beginVectorHandshake(hs, act1, &act1_len);
        ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                              Sv2NoiseVector::kValidFrom),
                  ESP_OK);
    }
    {
        NoiseHandshake hs;
        uint8_t act1[kNoiseAct1Bytes] = {};
        size_t act1_len = 0U;
        beginVectorHandshake(hs, act1, &act1_len);
        ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                              Sv2NoiseVector::kNotValidAfter),
                  ESP_OK);
    }
}

/* Before SNTP has run the device passes now_unix = 0. The signature still
 * proves the server belongs to the configured pool, so the handshake proceeds
 * and only expiry goes unchecked. */
TEST(certificate_skips_window_when_clock_unsynchronized)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);

    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2), 0U), ESP_OK);
    ASSERT_TRUE(hs.complete());
}

// ============================================================================
// Reset
// ============================================================================

TEST(reset_clears_session_and_allows_a_fresh_handshake)
{
    NoiseHandshake hs;
    uint8_t act1[kNoiseAct1Bytes] = {};
    size_t act1_len = 0U;
    beginVectorHandshake(hs, act1, &act1_len);
    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_OK);
    ASSERT_TRUE(hs.complete());

    hs.reset();
    ASSERT_TRUE(!hs.complete());
    ASSERT_TRUE(!hs.sendCipher().valid());
    ASSERT_TRUE(!hs.recvCipher().valid());

    // A reconnect must reproduce the same act 1 from the same randomness.
    uint8_t again[kNoiseAct1Bytes] = {};
    size_t again_len = 0U;
    beginVectorHandshake(hs, again, &again_len);
    ASSERT_MEM_EQ(again, Sv2NoiseVector::kExpectedAct1, kNoiseAct1Bytes);
    ASSERT_EQ(hs.readAct2(Sv2NoiseVector::kAct2, sizeof(Sv2NoiseVector::kAct2),
                          Sv2NoiseVector::kNowInsideWindow),
              ESP_OK);
}

int main()
{
    warmUpSecpContext();
    return pm_host_test::runAll();
}
