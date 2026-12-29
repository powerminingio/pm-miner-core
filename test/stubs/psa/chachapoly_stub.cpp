// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file chachapoly_stub.cpp
 * @brief Host implementation of the PSA AEAD calls sv2_noise.cpp makes
 *
 * ESP-IDF supplies ChaCha20-Poly1305 through PSA; on the host there is no PSA,
 * so this provides a self-contained RFC 8439 implementation behind the same
 * four entry points. `chachapoly_rfc8439_vector` in test_sv2_noise.cpp
 * pins it to the RFC's own test vector, so a bug here cannot quietly pass as a
 * firmware bug.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "psa/crypto.h"

#include <cstring>

namespace
{

constexpr size_t kKeyBytes = 32U;
constexpr size_t kTagBytes = 16U;
constexpr size_t kBlockBytes = 64U;
constexpr size_t kMaxKeySlots = 8U;

// Real PSA enforces each key's policy: an operation needs the matching usage
// flag and the key's permitted algorithm, or it returns PSA_ERROR_NOT_PERMITTED.
struct KeySlot
{
    bool used;
    psa_key_usage_t usage;
    psa_algorithm_t alg;
    uint8_t key[kKeyBytes];
};

KeySlot g_slots[kMaxKeySlots];

bool keyPermits(const KeySlot &slot, psa_key_usage_t usage, psa_algorithm_t alg)
{
    return ((slot.usage & usage) == usage) && (slot.alg == alg);
}

uint32_t load32le(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void store32le(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

uint32_t rotl32(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

void quarterRound(uint32_t *s, int a, int b, int c, int d)
{
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 16);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 12);
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 8);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 7);
}

/// One ChaCha20 block (RFC 8439 s2.3)
void chachaBlock(const uint8_t key[kKeyBytes], uint32_t counter, const uint8_t nonce[12],
                 uint8_t out[kBlockBytes])
{
    static const char kSigma[] = "expand 32-byte k";
    uint32_t state[16];
    state[0] = load32le(reinterpret_cast<const uint8_t *>(kSigma));
    state[1] = load32le(reinterpret_cast<const uint8_t *>(kSigma) + 4);
    state[2] = load32le(reinterpret_cast<const uint8_t *>(kSigma) + 8);
    state[3] = load32le(reinterpret_cast<const uint8_t *>(kSigma) + 12);
    for (int i = 0; i < 8; i++)
    {
        state[4 + i] = load32le(key + (4 * i));
    }
    state[12] = counter;
    state[13] = load32le(nonce);
    state[14] = load32le(nonce + 4);
    state[15] = load32le(nonce + 8);

    uint32_t working[16];
    std::memcpy(working, state, sizeof(state));
    for (int i = 0; i < 10; i++)
    {
        quarterRound(working, 0, 4, 8, 12);
        quarterRound(working, 1, 5, 9, 13);
        quarterRound(working, 2, 6, 10, 14);
        quarterRound(working, 3, 7, 11, 15);
        quarterRound(working, 0, 5, 10, 15);
        quarterRound(working, 1, 6, 11, 12);
        quarterRound(working, 2, 7, 8, 13);
        quarterRound(working, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++)
    {
        store32le(out + (4 * i), working[i] + state[i]);
    }
}

void chachaXor(const uint8_t key[kKeyBytes], uint32_t counter, const uint8_t nonce[12],
               const uint8_t *in, size_t len, uint8_t *out)
{
    uint8_t block[kBlockBytes];
    size_t done = 0U;
    while (done < len)
    {
        chachaBlock(key, counter, nonce, block);
        const size_t chunk = ((len - done) < kBlockBytes) ? (len - done) : kBlockBytes;
        for (size_t i = 0U; i < chunk; i++)
        {
            out[done + i] = static_cast<uint8_t>(in[done + i] ^ block[i]);
        }
        done += chunk;
        counter++;
    }
}

/// Poly1305 (RFC 8439 s2.5), 26-bit limbs so no 128-bit type is needed.
class Poly1305
{
  public:
    explicit Poly1305(const uint8_t key[32])
    {
        const uint32_t t0 = load32le(key);
        const uint32_t t1 = load32le(key + 4);
        const uint32_t t2 = load32le(key + 8);
        const uint32_t t3 = load32le(key + 12);

        r_[0] = t0 & 0x3FFFFFFU;
        r_[1] = ((t0 >> 26) | (t1 << 6)) & 0x3FFFF03U;
        r_[2] = ((t1 >> 20) | (t2 << 12)) & 0x3FFC0FFU;
        r_[3] = ((t2 >> 14) | (t3 << 18)) & 0x3F03FFFU;
        r_[4] = (t3 >> 8) & 0x00FFFFFU;

        for (int i = 0; i < 4; i++)
        {
            s_[i] = load32le(key + 16 + (4 * i));
        }
        std::memset(h_, 0, sizeof(h_));
        leftover_ = 0U;
    }

    void update(const uint8_t *data, size_t len)
    {
        if (leftover_ > 0U)
        {
            const size_t want = ((16U - leftover_) < len) ? (16U - leftover_) : len;
            std::memcpy(buffer_ + leftover_, data, want);
            leftover_ += want;
            data += want;
            len -= want;
            if (leftover_ < 16U)
            {
                return;
            }
            block(buffer_, 1U);
            leftover_ = 0U;
        }
        while (len >= 16U)
        {
            block(data, 1U);
            data += 16U;
            len -= 16U;
        }
        if (len > 0U)
        {
            std::memcpy(buffer_, data, len);
            leftover_ = len;
        }
    }

    void finish(uint8_t tag[16])
    {
        if (leftover_ > 0U)
        {
            buffer_[leftover_] = 1U;
            std::memset(buffer_ + leftover_ + 1U, 0, 16U - leftover_ - 1U);
            block(buffer_, 0U);
        }

        uint32_t c = h_[1] >> 26;
        h_[1] &= 0x3FFFFFFU;
        h_[2] += c;
        c = h_[2] >> 26;
        h_[2] &= 0x3FFFFFFU;
        h_[3] += c;
        c = h_[3] >> 26;
        h_[3] &= 0x3FFFFFFU;
        h_[4] += c;
        c = h_[4] >> 26;
        h_[4] &= 0x3FFFFFFU;
        h_[0] += c * 5U;
        c = h_[0] >> 26;
        h_[0] &= 0x3FFFFFFU;
        h_[1] += c;

        uint32_t g[5];
        g[0] = h_[0] + 5U;
        c = g[0] >> 26;
        g[0] &= 0x3FFFFFFU;
        for (int i = 1; i < 4; i++)
        {
            g[i] = h_[i] + c;
            c = g[i] >> 26;
            g[i] &= 0x3FFFFFFU;
        }
        g[4] = h_[4] + c - (1UL << 26);

        uint32_t mask = (g[4] >> 31) - 1U;
        for (int i = 0; i < 5; i++)
        {
            g[i] &= mask;
        }
        mask = ~mask;
        for (int i = 0; i < 5; i++)
        {
            h_[i] = (h_[i] & mask) | g[i];
        }

        uint32_t f0 = (h_[0] | (h_[1] << 26)) & 0xFFFFFFFFU;
        uint32_t f1 = ((h_[1] >> 6) | (h_[2] << 20)) & 0xFFFFFFFFU;
        uint32_t f2 = ((h_[2] >> 12) | (h_[3] << 14)) & 0xFFFFFFFFU;
        uint32_t f3 = ((h_[3] >> 18) | (h_[4] << 8)) & 0xFFFFFFFFU;

        uint64_t acc = static_cast<uint64_t>(f0) + s_[0];
        store32le(tag, static_cast<uint32_t>(acc));
        acc = (acc >> 32) + f1 + s_[1];
        store32le(tag + 4, static_cast<uint32_t>(acc));
        acc = (acc >> 32) + f2 + s_[2];
        store32le(tag + 8, static_cast<uint32_t>(acc));
        acc = (acc >> 32) + f3 + s_[3];
        store32le(tag + 12, static_cast<uint32_t>(acc));
    }

    /// Zero-pad the running input up to a 16-byte boundary
    void pad()
    {
        static const uint8_t kZeros[16] = {};
        const size_t used = total_ % 16U;
        if (used != 0U)
        {
            update(kZeros, 16U - used);
        }
    }

    void updateCounted(const uint8_t *data, size_t len)
    {
        update(data, len);
        total_ += len;
    }

    void resetCount()
    {
        total_ = 0U;
    }

  private:
    void block(const uint8_t *m, uint32_t hibit)
    {
        const uint32_t t0 = load32le(m);
        const uint32_t t1 = load32le(m + 4);
        const uint32_t t2 = load32le(m + 8);
        const uint32_t t3 = load32le(m + 12);

        h_[0] += t0 & 0x3FFFFFFU;
        h_[1] += ((t0 >> 26) | (t1 << 6)) & 0x3FFFFFFU;
        h_[2] += ((t1 >> 20) | (t2 << 12)) & 0x3FFFFFFU;
        h_[3] += ((t2 >> 14) | (t3 << 18)) & 0x3FFFFFFU;
        h_[4] += (t3 >> 8) | (hibit << 24);

        uint64_t d[5];
        const uint32_t s1 = r_[1] * 5U;
        const uint32_t s2 = r_[2] * 5U;
        const uint32_t s3 = r_[3] * 5U;
        const uint32_t s4 = r_[4] * 5U;

        d[0] = static_cast<uint64_t>(h_[0]) * r_[0] + static_cast<uint64_t>(h_[1]) * s4 +
               static_cast<uint64_t>(h_[2]) * s3 + static_cast<uint64_t>(h_[3]) * s2 +
               static_cast<uint64_t>(h_[4]) * s1;
        d[1] = static_cast<uint64_t>(h_[0]) * r_[1] + static_cast<uint64_t>(h_[1]) * r_[0] +
               static_cast<uint64_t>(h_[2]) * s4 + static_cast<uint64_t>(h_[3]) * s3 +
               static_cast<uint64_t>(h_[4]) * s2;
        d[2] = static_cast<uint64_t>(h_[0]) * r_[2] + static_cast<uint64_t>(h_[1]) * r_[1] +
               static_cast<uint64_t>(h_[2]) * r_[0] + static_cast<uint64_t>(h_[3]) * s4 +
               static_cast<uint64_t>(h_[4]) * s3;
        d[3] = static_cast<uint64_t>(h_[0]) * r_[3] + static_cast<uint64_t>(h_[1]) * r_[2] +
               static_cast<uint64_t>(h_[2]) * r_[1] + static_cast<uint64_t>(h_[3]) * r_[0] +
               static_cast<uint64_t>(h_[4]) * s4;
        d[4] = static_cast<uint64_t>(h_[0]) * r_[4] + static_cast<uint64_t>(h_[1]) * r_[3] +
               static_cast<uint64_t>(h_[2]) * r_[2] + static_cast<uint64_t>(h_[3]) * r_[1] +
               static_cast<uint64_t>(h_[4]) * r_[0];

        uint32_t c = static_cast<uint32_t>(d[0] >> 26);
        h_[0] = static_cast<uint32_t>(d[0]) & 0x3FFFFFFU;
        for (int i = 1; i < 5; i++)
        {
            d[i] += c;
            c = static_cast<uint32_t>(d[i] >> 26);
            h_[i] = static_cast<uint32_t>(d[i]) & 0x3FFFFFFU;
        }
        h_[0] += c * 5U;
        c = h_[0] >> 26;
        h_[0] &= 0x3FFFFFFU;
        h_[1] += c;
    }

    uint32_t r_[5];
    uint32_t s_[4];
    uint32_t h_[5];
    uint8_t buffer_[16];
    size_t leftover_;
    size_t total_ = 0U;
};

void store64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
    {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFU);
    }
}

/// Compute the AEAD tag over (ad || pad, ciphertext || pad, len(ad), len(ct))
void aeadTag(const uint8_t key[kKeyBytes], const uint8_t nonce[12], const uint8_t *ad,
             size_t ad_len, const uint8_t *ct, size_t ct_len, uint8_t tag[kTagBytes])
{
    uint8_t block0[kBlockBytes];
    chachaBlock(key, 0U, nonce, block0);

    Poly1305 poly(block0);
    poly.resetCount();
    if (ad_len > 0U)
    {
        poly.updateCounted(ad, ad_len);
    }
    poly.pad();
    poly.resetCount();
    if (ct_len > 0U)
    {
        poly.updateCounted(ct, ct_len);
    }
    poly.pad();

    uint8_t lengths[16];
    store64le(lengths, static_cast<uint64_t>(ad_len));
    store64le(lengths + 8, static_cast<uint64_t>(ct_len));
    poly.update(lengths, sizeof(lengths));
    poly.finish(tag);
}

bool constantTimeEqual(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0U;
    for (size_t i = 0U; i < len; i++)
    {
        diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
    }
    return diff == 0U;
}

} // namespace

extern "C" {

psa_status_t psa_import_key(const psa_key_attributes_t *attributes, const uint8_t *data,
                            size_t data_length, psa_key_id_t *key)
{
    if (attributes == nullptr || data == nullptr || key == nullptr)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    if (attributes->type != PSA_KEY_TYPE_CHACHA20 || data_length != kKeyBytes)
    {
        return PSA_ERROR_NOT_SUPPORTED;
    }

    for (size_t i = 0U; i < kMaxKeySlots; i++)
    {
        if (!g_slots[i].used)
        {
            g_slots[i].used = true;
            g_slots[i].usage = attributes->usage;
            g_slots[i].alg = attributes->alg;
            std::memcpy(g_slots[i].key, data, kKeyBytes);
            *key = static_cast<psa_key_id_t>(i + 1U);
            return PSA_SUCCESS;
        }
    }
    return PSA_ERROR_INSUFFICIENT_MEMORY;
}

psa_status_t psa_destroy_key(psa_key_id_t key)
{
    if (key == PSA_KEY_ID_NULL || key > kMaxKeySlots)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    KeySlot &slot = g_slots[key - 1U];
    std::memset(slot.key, 0, sizeof(slot.key));
    slot.usage = 0U;
    slot.alg = 0U;
    slot.used = false;
    return PSA_SUCCESS;
}

psa_status_t psa_aead_encrypt(psa_key_id_t key, psa_algorithm_t alg, const uint8_t *nonce,
                              size_t nonce_length, const uint8_t *ad, size_t ad_length,
                              const uint8_t *plaintext, size_t plaintext_length,
                              uint8_t *ciphertext, size_t ciphertext_size,
                              size_t *ciphertext_length)
{
    if (key == PSA_KEY_ID_NULL || key > kMaxKeySlots || !g_slots[key - 1U].used)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    if (alg != PSA_ALG_CHACHA20_POLY1305 || nonce == nullptr || nonce_length != 12U)
    {
        return PSA_ERROR_NOT_SUPPORTED;
    }
    if (!keyPermits(g_slots[key - 1U], PSA_KEY_USAGE_ENCRYPT, alg))
    {
        return PSA_ERROR_NOT_PERMITTED;
    }
    if (ciphertext == nullptr || ciphertext_length == nullptr)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    if (ciphertext_size < (plaintext_length + kTagBytes))
    {
        return PSA_ERROR_BUFFER_TOO_SMALL;
    }

    const uint8_t *k = g_slots[key - 1U].key;
    if (plaintext_length > 0U)
    {
        chachaXor(k, 1U, nonce, plaintext, plaintext_length, ciphertext);
    }
    aeadTag(k, nonce, ad, ad_length, ciphertext, plaintext_length,
            ciphertext + plaintext_length);
    *ciphertext_length = plaintext_length + kTagBytes;
    return PSA_SUCCESS;
}

psa_status_t psa_aead_decrypt(psa_key_id_t key, psa_algorithm_t alg, const uint8_t *nonce,
                              size_t nonce_length, const uint8_t *ad, size_t ad_length,
                              const uint8_t *ciphertext, size_t ciphertext_length,
                              uint8_t *plaintext, size_t plaintext_size,
                              size_t *plaintext_length)
{
    if (key == PSA_KEY_ID_NULL || key > kMaxKeySlots || !g_slots[key - 1U].used)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }
    if (alg != PSA_ALG_CHACHA20_POLY1305 || nonce == nullptr || nonce_length != 12U)
    {
        return PSA_ERROR_NOT_SUPPORTED;
    }
    if (!keyPermits(g_slots[key - 1U], PSA_KEY_USAGE_DECRYPT, alg))
    {
        return PSA_ERROR_NOT_PERMITTED;
    }
    if (ciphertext == nullptr || plaintext_length == nullptr || ciphertext_length < kTagBytes)
    {
        return PSA_ERROR_INVALID_ARGUMENT;
    }

    const size_t body_len = ciphertext_length - kTagBytes;
    if (plaintext_size < body_len)
    {
        return PSA_ERROR_BUFFER_TOO_SMALL;
    }

    const uint8_t *k = g_slots[key - 1U].key;
    uint8_t tag[kTagBytes];
    aeadTag(k, nonce, ad, ad_length, ciphertext, body_len, tag);
    if (!constantTimeEqual(tag, ciphertext + body_len, kTagBytes))
    {
        return PSA_ERROR_INVALID_SIGNATURE;
    }

    if (body_len > 0U)
    {
        chachaXor(k, 1U, nonce, ciphertext, body_len, plaintext);
    }
    *plaintext_length = body_len;
    return PSA_SUCCESS;
}

} // extern "C"
