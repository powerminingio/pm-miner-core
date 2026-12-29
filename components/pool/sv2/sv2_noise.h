// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_noise.h
 * @brief Noise_NX initiator for the Stratum V2 encrypted transport
 *
 * Implements the handshake and record layer from the Stratum V2 specification,
 * chapter 4: protocol name
 * `Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256`, ElligatorSwift key exchange
 * over secp256k1 with the BIP324 tagged-hash ECDH, ChaCha20-Poly1305 as the
 * AEAD, and a server certificate signed by the pool's authority key with a
 * BIP340 Schnorr signature.
 *
 * The handshake is two messages: the initiator sends its 64-byte ElligatorSwift
 * ephemeral key, and the responder answers with 234 bytes carrying its own
 * ephemeral key, its encrypted static key and an encrypted certificate.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "pool/sv2/sv2_authority.h"
#include "pool/sv2/sv2_hash.h"
#include "pool/sv2/sv2_types.h"

namespace PMPool
{
namespace Sv2
{

/// Length of an ElligatorSwift encoded public key
static constexpr size_t kNoiseEllswiftBytes = 64U;

/// Length of a Poly1305 authentication tag
static constexpr size_t kNoiseMacBytes = 16U;

/// Length of a ChaCha20 key
static constexpr size_t kNoiseKeyBytes = 32U;

/// Length of the plaintext SIGNATURE_NOISE_MESSAGE certificate
static constexpr size_t kNoiseCertBytes = 74U;

/// Handshake act 1: the initiator's ephemeral key, in the clear
static constexpr size_t kNoiseAct1Bytes = kNoiseEllswiftBytes;

/// Handshake act 2: responder ephemeral, encrypted static key, encrypted certificate
static constexpr size_t kNoiseAct2Bytes =
    kNoiseEllswiftBytes + kNoiseEllswiftBytes + kNoiseMacBytes + kNoiseCertBytes + kNoiseMacBytes;

/// Encrypted length of a Stratum V2 frame header
static constexpr size_t kNoiseEncryptedHeaderBytes = kFrameHeaderBytes + kNoiseMacBytes;

/// Largest plaintext a single AEAD message may carry
static constexpr size_t kNoiseMaxPlaintextBytes = 65535U - kNoiseMacBytes;

/**
 * @brief One direction of the post-handshake record layer
 *
 * Holds the ChaCha20-Poly1305 key and the message counter. The nonce is 32 zero
 * bits followed by the counter as a little-endian u64, per the specification.
 */
class NoiseCipherState
{
  public:
    NoiseCipherState();

    /**
     * @brief Install a key and reset the message counter
     * @param key 32-byte ChaCha20 key
     */
    void init(const uint8_t key[kNoiseKeyBytes]);

    /**
     * @brief Check whether a key has been installed
     * @return true when the state can encrypt or decrypt
     */
    bool valid() const;

    /// @brief Forget the key and counter
    void reset();

    /**
     * @brief Encrypt one message, appending the authentication tag
     *
     * @param ad Associated data, may be null when ad_len is 0
     * @param ad_len Associated data length
     * @param plaintext Plaintext bytes
     * @param plaintext_len Plaintext length
     * @param out Destination buffer
     * @param out_cap Capacity of out, at least plaintext_len + 16
     * @param out_len Receives the ciphertext length
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t encrypt(const uint8_t *ad, size_t ad_len, const uint8_t *plaintext,
                      size_t plaintext_len, uint8_t *out, size_t out_cap, size_t *out_len);

    /**
     * @brief Decrypt and verify one message
     *
     * The counter is only advanced when authentication succeeds, so a forged
     * message cannot desynchronize the session.
     *
     * @param ad Associated data, may be null when ad_len is 0
     * @param ad_len Associated data length
     * @param ciphertext Ciphertext including the trailing tag
     * @param ciphertext_len Ciphertext length, at least 16
     * @param out Destination buffer
     * @param out_cap Capacity of out
     * @param out_len Receives the plaintext length
     * @return ESP_OK on success, ESP_ERR_INVALID_MAC on authentication failure
     */
    esp_err_t decrypt(const uint8_t *ad, size_t ad_len, const uint8_t *ciphertext,
                      size_t ciphertext_len, uint8_t *out, size_t out_cap, size_t *out_len);

  private:
    uint8_t key_[kNoiseKeyBytes]; ///< ChaCha20 key
    uint64_t nonce_;              ///< Message counter
    bool valid_;                  ///< A key has been installed
};

/**
 * @brief Noise_NX handshake state for the initiator side
 *
 * Usage: setAuthorityKey(), writeAct1(), then readAct2(). On success
 * sendCipher() and recvCipher() carry the session.
 */
class NoiseHandshake
{
  public:
    NoiseHandshake();

    /**
     * @brief Set the pool authority key the server certificate must be signed by
     *
     * @param key 32-byte x-only public key
     */
    void setAuthorityKey(const uint8_t key[kAuthorityKeyBytes]);

    /**
     * @brief Reset all handshake and session state
     */
    void reset();

    /**
     * @brief Produce handshake act 1
     *
     * Generates the ephemeral keypair and writes its ElligatorSwift encoding.
     *
     * @param out Destination buffer
     * @param cap Capacity of out, at least 64 bytes
     * @param out_len Receives the number of bytes written
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t writeAct1(uint8_t *out, size_t cap, size_t *out_len);

    /**
     * @brief Consume handshake act 2 and derive the session keys
     *
     * @param data Act 2 bytes, exactly kNoiseAct2Bytes of them
     * @param len Length of data
     * @param now_unix Current wall-clock time, or 0 when it is not yet known
     * @return ESP_OK on success, ESP_ERR_INVALID_SIZE for a short message,
     *         ESP_ERR_INVALID_MAC on a decryption failure,
     *         ESP_ERR_INVALID_RESPONSE when the certificate does not verify,
     *         ESP_ERR_INVALID_STATE when the certificate is outside its validity
     *         window
     */
    esp_err_t readAct2(const uint8_t *data, size_t len, uint32_t now_unix);

    /**
     * @brief Check whether the handshake finished and the session is keyed
     * @return true once both cipher states are usable
     */
    bool complete() const;

    /// @brief Cipher state used for messages this device sends
    NoiseCipherState &sendCipher();

    /// @brief Cipher state used for messages this device receives
    NoiseCipherState &recvCipher();

  private:
    /// @brief h = SHA256(h || data)
    bool mixHash(const uint8_t *data, size_t len);

    /// @brief (ck, k) = HKDF2(ck, input); nonce reset
    bool mixKey(const uint8_t *input, size_t input_len);

    /// @brief Decrypt with h as associated data, then mix the ciphertext into h
    esp_err_t decryptAndHash(const uint8_t *ciphertext, size_t ciphertext_len, uint8_t *out,
                             size_t out_cap, size_t *out_len);

    /**
     * @brief Verify the server certificate against the authority key
     *
     * @param cert 74-byte SIGNATURE_NOISE_MESSAGE
     * @param server_static_xonly Server static key, x-only form
     * @param now_unix Current wall-clock time, or 0 when unknown
     * @return ESP_OK when the signature and validity window both check out
     */
    esp_err_t verifyCertificate(const uint8_t cert[kNoiseCertBytes],
                                const uint8_t server_static_xonly[kAuthorityKeyBytes],
                                uint32_t now_unix) const;

    uint8_t chaining_key_[kSha256Bytes]; ///< Noise ck
    uint8_t handshake_hash_[kSha256Bytes]; ///< Noise h
    NoiseCipherState handshake_cipher_;  ///< Cipher used during the handshake

    uint8_t ephemeral_secret_[32];                  ///< Our ephemeral private key
    uint8_t ephemeral_ellswift_[kNoiseEllswiftBytes]; ///< Our ephemeral public key
    bool have_ephemeral_;                           ///< Ephemeral keypair generated

    uint8_t authority_key_[kAuthorityKeyBytes]; ///< Pool authority public key
    bool have_authority_key_;                   ///< Authority key configured

    NoiseCipherState send_cipher_; ///< Post-handshake sending state
    NoiseCipherState recv_cipher_; ///< Post-handshake receiving state
    bool complete_;                ///< Handshake finished
};

} // namespace Sv2
} // namespace PMPool
