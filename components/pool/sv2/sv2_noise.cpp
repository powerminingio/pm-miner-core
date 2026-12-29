// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_noise.cpp
 * @brief Noise_NX initiator for the Stratum V2 encrypted transport
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/sv2/sv2_noise.h"

#include "esp_log.h"
#include "esp_random.h"

#include <cstring>

#include "psa/crypto.h"

#include "secp256k1.h"
#include "secp256k1_preallocated.h"
#include "secp256k1_ellswift.h"
#include "secp256k1_extrakeys.h"
#include "secp256k1_schnorrsig.h"

static const char *TAG = "Sv2Noise";

/* The vendored library is built with USE_EXTERNAL_DEFAULT_CALLBACKS so it never
 * pulls in fprintf/abort. These fire only on API misuse by this file, never on
 * attacker-supplied data, so logging and carrying on is the right behaviour: the
 * calling operation still reports failure through its return value. */
extern "C" void secp256k1_default_illegal_callback_fn(const char *str, void *data)
{
    (void)data;
    ESP_LOGE(TAG, "secp256k1 illegal argument: %s", (str != nullptr) ? str : "(none)");
}

extern "C" void secp256k1_default_error_callback_fn(const char *str, void *data)
{
    (void)data;
    ESP_LOGE(TAG, "secp256k1 internal error: %s", (str != nullptr) ? str : "(none)");
}

namespace PMPool
{
namespace Sv2
{

namespace
{

/// The Noise protocol name, longer than 32 bytes so it is hashed to seed h.
const char *const kNoiseProtocolName = "Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256";

/// ChaCha20-Poly1305 nonce: 32 zero bits then a little-endian u64 counter.
constexpr size_t kAeadNonceBytes = 12U;

/// Storage for the secp256k1 context. Sized generously; the real requirement is
/// checked at init time, and the precomputed tables live in flash, not here.
constexpr size_t kSecpContextBytes = 1024U;
alignas(16) uint8_t s_secp_context_storage[kSecpContextBytes];
secp256k1_context *s_secp_context = nullptr;

/**
 * @brief Create the shared secp256k1 context in static storage
 *
 * Uses the preallocated API so nothing reaches the heap, and randomizes the
 * context so operations on the ephemeral secret are blinded.
 *
 * @return Context pointer, or nullptr when the static buffer is too small
 */
secp256k1_context *secpContext()
{
    if (s_secp_context != nullptr)
    {
        return s_secp_context;
    }

    // Catches gross build misconfiguration, such as the wrong endianness.
    secp256k1_selftest();

    const size_t needed = secp256k1_context_preallocated_size(SECP256K1_CONTEXT_NONE);
    if (needed == 0U || needed > sizeof(s_secp_context_storage))
    {
        ESP_LOGE(TAG, "secp256k1 context needs %zu bytes, static buffer is %zu", needed,
                 sizeof(s_secp_context_storage));
        return nullptr;
    }

    s_secp_context =
        secp256k1_context_preallocated_create(s_secp_context_storage, SECP256K1_CONTEXT_NONE);
    if (s_secp_context == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create secp256k1 context");
        return nullptr;
    }

    uint8_t seed[32];
    esp_fill_random(seed, sizeof(seed));
    if (secp256k1_context_randomize(s_secp_context, seed) != 1)
    {
        // Blinding is a side-channel hardening measure, not a correctness
        // requirement, so carry on but say so.
        ESP_LOGW(TAG, "secp256k1 context randomization failed");
    }
    std::memset(seed, 0, sizeof(seed));

    return s_secp_context;
}

/**
 * @brief Build the AEAD nonce for a message counter
 *
 * @param counter Message counter
 * @param out Receives the 12-byte nonce
 */
void buildNonce(uint64_t counter, uint8_t out[kAeadNonceBytes])
{
    std::memset(out, 0, 4U);
    for (size_t i = 0U; i < 8U; i++)
    {
        out[4U + i] = static_cast<uint8_t>((counter >> (8U * i)) & 0xFFU);
    }
}

/**
 * @brief Import a ChaCha20 key, run one AEAD operation, then drop the key
 *
 * Keys are imported per operation rather than cached: the handshake creates
 * several short-lived keys, and a leaked PSA key slot would outlive the session.
 *
 * @param key 32-byte ChaCha20 key
 * @param encrypting true to encrypt, false to decrypt
 * @param nonce 12-byte nonce
 * @param ad Associated data
 * @param ad_len Associated data length
 * @param in Input bytes
 * @param in_len Input length
 * @param out Output buffer
 * @param out_cap Output capacity
 * @param out_len Receives the output length
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t aeadOperation(const uint8_t *key, bool encrypting, const uint8_t nonce[kAeadNonceBytes],
                        const uint8_t *ad, size_t ad_len, const uint8_t *in, size_t in_len,
                        uint8_t *out, size_t out_cap, size_t *out_len)
{
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_CHACHA20_POLY1305);
    psa_set_key_type(&attributes, PSA_KEY_TYPE_CHACHA20);
    psa_set_key_bits(&attributes, 256U);

    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_status_t status = psa_import_key(&attributes, key, kNoiseKeyBytes, &key_id);
    if (status != PSA_SUCCESS)
    {
        ESP_LOGE(TAG, "psa_import_key failed: %d", static_cast<int>(status));
        return ESP_FAIL;
    }

    size_t produced = 0U;
    if (encrypting)
    {
        status = psa_aead_encrypt(key_id, PSA_ALG_CHACHA20_POLY1305, nonce, kAeadNonceBytes, ad,
                                  ad_len, in, in_len, out, out_cap, &produced);
    }
    else
    {
        status = psa_aead_decrypt(key_id, PSA_ALG_CHACHA20_POLY1305, nonce, kAeadNonceBytes, ad,
                                  ad_len, in, in_len, out, out_cap, &produced);
    }

    (void)psa_destroy_key(key_id);

    if (status != PSA_SUCCESS)
    {
        return encrypting ? ESP_FAIL : ESP_ERR_INVALID_MAC;
    }

    *out_len = produced;
    return ESP_OK;
}

} // namespace

// ============================================================================
// NoiseCipherState
// ============================================================================

NoiseCipherState::NoiseCipherState() : key_{}, nonce_(0U), valid_(false)
{
}

void NoiseCipherState::init(const uint8_t key[kNoiseKeyBytes])
{
    std::memcpy(key_, key, kNoiseKeyBytes);
    nonce_ = 0U;
    valid_ = true;
}

bool NoiseCipherState::valid() const
{
    return valid_;
}

void NoiseCipherState::reset()
{
    std::memset(key_, 0, sizeof(key_));
    nonce_ = 0U;
    valid_ = false;
}

esp_err_t NoiseCipherState::encrypt(const uint8_t *ad, size_t ad_len, const uint8_t *plaintext,
                                    size_t plaintext_len, uint8_t *out, size_t out_cap,
                                    size_t *out_len)
{
    if (out == nullptr || out_len == nullptr || (plaintext == nullptr && plaintext_len > 0U))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!valid_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (plaintext_len > kNoiseMaxPlaintextBytes)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (out_cap < (plaintext_len + kNoiseMacBytes))
    {
        return ESP_ERR_NO_MEM;
    }

    uint8_t nonce[kAeadNonceBytes];
    buildNonce(nonce_, nonce);

    const esp_err_t err = aeadOperation(key_, true, nonce, ad, ad_len, plaintext, plaintext_len,
                                        out, out_cap, out_len);
    if (err != ESP_OK)
    {
        return err;
    }

    nonce_++;
    return ESP_OK;
}

esp_err_t NoiseCipherState::decrypt(const uint8_t *ad, size_t ad_len, const uint8_t *ciphertext,
                                    size_t ciphertext_len, uint8_t *out, size_t out_cap,
                                    size_t *out_len)
{
    if (out == nullptr || out_len == nullptr || ciphertext == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!valid_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (ciphertext_len < kNoiseMacBytes)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t nonce[kAeadNonceBytes];
    buildNonce(nonce_, nonce);

    const esp_err_t err = aeadOperation(key_, false, nonce, ad, ad_len, ciphertext, ciphertext_len,
                                        out, out_cap, out_len);
    if (err != ESP_OK)
    {
        // The counter deliberately does not advance on a failed authentication,
        // so a forged or corrupted message cannot desynchronize the session.
        return err;
    }

    nonce_++;
    return ESP_OK;
}

// ============================================================================
// NoiseHandshake
// ============================================================================

NoiseHandshake::NoiseHandshake()
    : chaining_key_{}, handshake_hash_{}, handshake_cipher_(), ephemeral_secret_{},
      ephemeral_ellswift_{}, have_ephemeral_(false), authority_key_{}, have_authority_key_(false),
      send_cipher_(), recv_cipher_(), complete_(false)
{
}

void NoiseHandshake::setAuthorityKey(const uint8_t key[kAuthorityKeyBytes])
{
    std::memcpy(authority_key_, key, kAuthorityKeyBytes);
    have_authority_key_ = true;
}

void NoiseHandshake::reset()
{
    std::memset(chaining_key_, 0, sizeof(chaining_key_));
    std::memset(handshake_hash_, 0, sizeof(handshake_hash_));
    handshake_cipher_.reset();
    std::memset(ephemeral_secret_, 0, sizeof(ephemeral_secret_));
    std::memset(ephemeral_ellswift_, 0, sizeof(ephemeral_ellswift_));
    have_ephemeral_ = false;
    send_cipher_.reset();
    recv_cipher_.reset();
    complete_ = false;
}

bool NoiseHandshake::complete() const
{
    return complete_;
}

NoiseCipherState &NoiseHandshake::sendCipher()
{
    return send_cipher_;
}

NoiseCipherState &NoiseHandshake::recvCipher()
{
    return recv_cipher_;
}

bool NoiseHandshake::mixHash(const uint8_t *data, size_t len)
{
    uint8_t next[kSha256Bytes] = {};
    if (!sha256Concat(handshake_hash_, sizeof(handshake_hash_), data, len, next))
    {
        return false;
    }
    std::memcpy(handshake_hash_, next, sizeof(handshake_hash_));
    return true;
}

bool NoiseHandshake::mixKey(const uint8_t *input, size_t input_len)
{
    uint8_t new_ck[kSha256Bytes] = {};
    uint8_t temp_k[kSha256Bytes] = {};

    if (!noiseHkdf2(chaining_key_, input, input_len, new_ck, temp_k))
    {
        return false;
    }

    std::memcpy(chaining_key_, new_ck, sizeof(chaining_key_));
    handshake_cipher_.init(temp_k);

    std::memset(temp_k, 0, sizeof(temp_k));
    return true;
}

esp_err_t NoiseHandshake::decryptAndHash(const uint8_t *ciphertext, size_t ciphertext_len,
                                         uint8_t *out, size_t out_cap, size_t *out_len)
{
    const esp_err_t err = handshake_cipher_.decrypt(handshake_hash_, sizeof(handshake_hash_),
                                                    ciphertext, ciphertext_len, out, out_cap,
                                                    out_len);
    if (err != ESP_OK)
    {
        return err;
    }

    // MixHash takes the ciphertext, not the plaintext.
    return mixHash(ciphertext, ciphertext_len) ? ESP_OK : ESP_FAIL;
}

esp_err_t NoiseHandshake::writeAct1(uint8_t *out, size_t cap, size_t *out_len)
{
    if (out == nullptr || out_len == nullptr || cap < kNoiseAct1Bytes)
    {
        return ESP_ERR_INVALID_ARG;
    }

    secp256k1_context *ctx = secpContext();
    if (ctx == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    reset();

    // h = SHA256(protocol_name); ck = h; h = SHA256(h) for the empty prologue.
    const size_t name_len = std::strlen(kNoiseProtocolName);
    if (!sha256(static_cast<const uint8_t *>(static_cast<const void *>(kNoiseProtocolName)),
                name_len, handshake_hash_))
    {
        return ESP_FAIL;
    }
    std::memcpy(chaining_key_, handshake_hash_, sizeof(chaining_key_));
    if (!sha256(handshake_hash_, sizeof(handshake_hash_), handshake_hash_))
    {
        return ESP_FAIL;
    }

    // Generate the ephemeral keypair, retrying on the vanishingly rare invalid key.
    uint8_t aux[32];
    bool created = false;
    for (int attempt = 0; attempt < 8 && !created; attempt++)
    {
        esp_fill_random(ephemeral_secret_, sizeof(ephemeral_secret_));
        esp_fill_random(aux, sizeof(aux));
        created =
            (secp256k1_ellswift_create(ctx, ephemeral_ellswift_, ephemeral_secret_, aux) == 1);
    }
    std::memset(aux, 0, sizeof(aux));

    if (!created)
    {
        ESP_LOGE(TAG, "Failed to generate an ephemeral keypair");
        return ESP_FAIL;
    }
    have_ephemeral_ = true;

    std::memcpy(out, ephemeral_ellswift_, kNoiseEllswiftBytes);
    *out_len = kNoiseAct1Bytes;

    // The ephemeral key goes out in the clear and is mixed into h.
    if (!mixHash(ephemeral_ellswift_, kNoiseEllswiftBytes))
    {
        return ESP_FAIL;
    }

    /* Part 1 step 4: EncryptAndHash() over an empty payload. k is still empty at
     * this point, so the "ciphertext" is the empty plaintext and act 1 stays 64
     * bytes -- but EncryptAndHash still calls MixHash on it, so h advances by
     * one SHA256. The responder does the same in its step 4, so omitting it
     * leaves h one hash behind for the rest of the handshake and act 2's static
     * key fails to authenticate even though ck, the ECDH and the cipher are all
     * correct. */
    if (!mixHash(nullptr, 0U))
    {
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t NoiseHandshake::readAct2(const uint8_t *data, size_t len, uint32_t now_unix)
{
    if (data == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (len < kNoiseAct2Bytes)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!have_ephemeral_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!have_authority_key_)
    {
        ESP_LOGE(TAG, "No pool authority key configured; cannot verify the server");
        return ESP_ERR_INVALID_STATE;
    }

    secp256k1_context *ctx = secpContext();
    if (ctx == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t *responder_ellswift = data;
    const uint8_t *encrypted_static = data + kNoiseEllswiftBytes;
    const uint8_t *encrypted_cert = encrypted_static + kNoiseEllswiftBytes + kNoiseMacBytes;

    // e: the responder's ephemeral key, in the clear.
    if (!mixHash(responder_ellswift, kNoiseEllswiftBytes))
    {
        return ESP_FAIL;
    }

    // ee: ECDH between the two ephemeral keys. We are the initiator, so our key
    // is party A in the BIP324 tagged hash.
    uint8_t shared[32] = {};
    if (secp256k1_ellswift_xdh(ctx, shared, ephemeral_ellswift_, responder_ellswift,
                               ephemeral_secret_, 0,
                               secp256k1_ellswift_xdh_hash_function_bip324, nullptr) != 1)
    {
        ESP_LOGE(TAG, "Ephemeral ECDH failed");
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!mixKey(shared, sizeof(shared)))
    {
        return ESP_FAIL;
    }

    // s: the responder's static key, encrypted under the current handshake key.
    uint8_t responder_static[kNoiseEllswiftBytes] = {};
    size_t decrypted_len = 0U;
    esp_err_t err = decryptAndHash(encrypted_static, kNoiseEllswiftBytes + kNoiseMacBytes,
                                   responder_static, sizeof(responder_static), &decrypted_len);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to decrypt the server static key: %s", esp_err_to_name(err));
        return err;
    }
    if (decrypted_len != kNoiseEllswiftBytes)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    // es: ECDH between our ephemeral key and the responder's static key.
    if (secp256k1_ellswift_xdh(ctx, shared, ephemeral_ellswift_, responder_static,
                               ephemeral_secret_, 0,
                               secp256k1_ellswift_xdh_hash_function_bip324, nullptr) != 1)
    {
        ESP_LOGE(TAG, "Static ECDH failed");
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!mixKey(shared, sizeof(shared)))
    {
        return ESP_FAIL;
    }
    std::memset(shared, 0, sizeof(shared));

    // The certificate, encrypted under the key derived from es.
    uint8_t certificate[kNoiseCertBytes] = {};
    err = decryptAndHash(encrypted_cert, kNoiseCertBytes + kNoiseMacBytes, certificate,
                         sizeof(certificate), &decrypted_len);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to decrypt the server certificate: %s", esp_err_to_name(err));
        return err;
    }
    if (decrypted_len != kNoiseCertBytes)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    // Recover the x-only form of the server static key, which is what the pool
    // authority actually signed.
    secp256k1_pubkey static_pubkey = {};
    if (secp256k1_ellswift_decode(ctx, &static_pubkey, responder_static) != 1)
    {
        ESP_LOGE(TAG, "Server static key is not a valid point");
        return ESP_ERR_INVALID_RESPONSE;
    }

    secp256k1_xonly_pubkey static_xonly = {};
    if (secp256k1_xonly_pubkey_from_pubkey(ctx, &static_xonly, nullptr, &static_pubkey) != 1)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    uint8_t static_xonly_bytes[kAuthorityKeyBytes] = {};
    if (secp256k1_xonly_pubkey_serialize(ctx, static_xonly_bytes, &static_xonly) != 1)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    err = verifyCertificate(certificate, static_xonly_bytes, now_unix);
    if (err != ESP_OK)
    {
        return err;
    }

    // Split(): the two session keys, initiator sends with the first.
    uint8_t send_key[kSha256Bytes] = {};
    uint8_t recv_key[kSha256Bytes] = {};
    if (!noiseHkdf2(chaining_key_, nullptr, 0U, send_key, recv_key))
    {
        return ESP_FAIL;
    }
    send_cipher_.init(send_key);
    recv_cipher_.init(recv_key);
    std::memset(send_key, 0, sizeof(send_key));
    std::memset(recv_key, 0, sizeof(recv_key));

    // The handshake key and our ephemeral secret have no further use.
    handshake_cipher_.reset();
    std::memset(ephemeral_secret_, 0, sizeof(ephemeral_secret_));

    complete_ = true;
    ESP_LOGI(TAG, "Noise handshake complete; server certificate verified");

    return ESP_OK;
}

esp_err_t NoiseHandshake::verifyCertificate(const uint8_t cert[kNoiseCertBytes],
                                            const uint8_t server_static_xonly[kAuthorityKeyBytes],
                                            uint32_t now_unix) const
{
    secp256k1_context *ctx = s_secp_context;
    if (ctx == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    Reader reader(cert, kNoiseCertBytes);
    const uint16_t version = reader.u16();
    const uint32_t valid_from = reader.u32();
    const uint32_t not_valid_after = reader.u32();
    uint8_t signature[64] = {};
    reader.bytes(signature, sizeof(signature));
    if (!reader.ok())
    {
        return ESP_ERR_INVALID_SIZE;
    }

    if (version != 0U)
    {
        ESP_LOGE(TAG, "Unsupported certificate version %u", static_cast<unsigned int>(version));
        return ESP_ERR_INVALID_VERSION;
    }

    // m = SHA256(version || valid_from || not_valid_after || server_public_key)
    uint8_t signed_blob[2U + 4U + 4U + kAuthorityKeyBytes] = {};
    Writer writer(signed_blob, sizeof(signed_blob));
    writer.u16(version);
    writer.u32(valid_from);
    writer.u32(not_valid_after);
    writer.bytes(server_static_xonly, kAuthorityKeyBytes);
    if (!writer.ok())
    {
        return ESP_FAIL;
    }

    uint8_t message[kSha256Bytes] = {};
    if (!sha256(signed_blob, writer.size(), message))
    {
        return ESP_FAIL;
    }

    secp256k1_xonly_pubkey authority = {};
    if (secp256k1_xonly_pubkey_parse(ctx, &authority, authority_key_) != 1)
    {
        ESP_LOGE(TAG, "Configured pool authority key is not a valid public key");
        return ESP_ERR_INVALID_ARG;
    }

    if (secp256k1_schnorrsig_verify(ctx, signature, message, sizeof(message), &authority) != 1)
    {
        ESP_LOGE(TAG, "Server certificate is not signed by the configured pool authority");
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (now_unix == 0U)
    {
        // Time has not been synchronized yet. The signature still proves the
        // server belongs to the configured pool, so mining is safe; only
        // revocation-by-expiry cannot be enforced.
        ESP_LOGW(TAG, "Wall clock not synchronized; skipping certificate validity window");
        return ESP_OK;
    }

    if (now_unix < valid_from || now_unix > not_valid_after)
    {
        ESP_LOGE(TAG, "Server certificate is outside its validity window (%lu..%lu, now %lu)",
                 static_cast<unsigned long>(valid_from),
                 static_cast<unsigned long>(not_valid_after),
                 static_cast<unsigned long>(now_unix));
        return ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}

} // namespace Sv2
} // namespace PMPool
