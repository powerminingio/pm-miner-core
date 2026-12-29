// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sha256d.cpp
 * @brief Bitcoin double SHA-256 and the merkle-root fold
 *
 * PSA Crypto (software: CONFIG_MBEDTLS_HARDWARE_SHA is off) is the reference and the only path
 * on the host and on chips without a resumable SHA engine. Where the chip has one (the
 * ESP32-S3), the same hashes run on it in register mode: no DMA and no internal-RAM buffers,
 * so mbedtls keeps its software SHA and the DRAM budget is unchanged. The engine is checked
 * against PSA at first use and left alone for the session if they ever disagree.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "helpers/crypto/sha256d.h"
#include "psa/crypto.h"
#include "sdkconfig.h"
#include <cstring>

#if defined(CONFIG_SOC_SHA_SUPPORTED) && !defined(CONFIG_SOC_SHA_SUPPORT_PARALLEL_ENG)
#define PM_SHA256D_ENGINE 1
#include "esp_crypto_lock.h"
#include "esp_crypto_periph_clk.h"
#include "esp_log.h"
#include "hal/sha_hal.h"
#include <algorithm>
#include <atomic>
#endif

namespace PMHelpers
{

namespace
{

bool psaSha256Once(const uint8_t *data, size_t len, uint8_t out[kSha256Bytes])
{
    size_t hash_len = 0U;
    const psa_status_t status =
        psa_hash_compute(PSA_ALG_SHA_256, data, len, out, kSha256Bytes, &hash_len);
    return (status == PSA_SUCCESS) && (hash_len == kSha256Bytes);
}

/// The reference: parts already validated.
bool psaDoubleSha256Parts(const ByteSpan *parts, size_t part_count, uint8_t out[kSha256Bytes])
{
    psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
    psa_status_t status = psa_hash_setup(&operation, PSA_ALG_SHA_256);
    for (size_t i = 0U; (status == PSA_SUCCESS) && (i < part_count); i++)
    {
        if (parts[i].len > 0U)
        {
            status = psa_hash_update(&operation, parts[i].data, parts[i].len);
        }
    }
    uint8_t first[kSha256Bytes] = {};
    size_t hash_len = 0U;
    if (status == PSA_SUCCESS)
    {
        status = psa_hash_finish(&operation, first, sizeof(first), &hash_len);
    }
    if (status != PSA_SUCCESS)
    {
        (void)psa_hash_abort(&operation);
        return false;
    }
    return (hash_len == kSha256Bytes) && psaSha256Once(first, sizeof(first), out);
}

bool partsValid(const ByteSpan *parts, size_t part_count)
{
    if ((parts == nullptr) && (part_count > 0U))
    {
        return false;
    }
    for (size_t i = 0U; i < part_count; i++)
    {
        if ((parts[i].data == nullptr) && (parts[i].len > 0U))
        {
            return false;
        }
    }
    return true;
}

#if PM_SHA256D_ENGINE

constexpr const char *TAG = "sha256d";

/** Holds the SHA engine (shared with AES and HMAC) and its clock for one scope. */
class EngineLock
{
  public:
    EngineLock()
    {
        esp_crypto_sha_aes_lock_acquire();
        esp_crypto_sha_enable_periph_clk(true);
        sha_hal_set_mode(SHA2_256);
    }
    ~EngineLock()
    {
        esp_crypto_sha_enable_periph_clk(false);
        esp_crypto_sha_aes_lock_release();
    }
    EngineLock(const EngineLock &) = delete;
    EngineLock &operator=(const EngineLock &) = delete;
};

/** One SHA-256 on the engine, fed in pieces; the caller holds an EngineLock. */
class EngineSha256
{
  public:
    void update(const uint8_t *data, size_t len)
    {
        total_ += len;
        while (len > 0U)
        {
            const size_t take = std::min(len, sizeof(block_) - fill_);
            std::memcpy(&block_[fill_], data, take);
            fill_ += take;
            data += take;
            len -= take;
            if (fill_ == sizeof(block_))
            {
                push();
            }
        }
    }

    void finish(uint8_t out[kSha256Bytes])
    {
        const uint64_t bits = total_ * 8U;
        block_[fill_] = 0x80U;
        fill_++;
        if (fill_ > 56U)
        {
            std::memset(&block_[fill_], 0, sizeof(block_) - fill_);
            push();
        }
        std::memset(&block_[fill_], 0, 56U - fill_);
        for (size_t i = 0U; i < 8U; i++)
        {
            block_[56U + i] = static_cast<uint8_t>((bits >> (56U - (8U * i))) & 0xFFU);
        }
        push();
        uint32_t words[kSha256Bytes / 4U] = {};
        sha_hal_read_digest(SHA2_256, words);  // already in digest byte order
        std::memcpy(out, words, kSha256Bytes);
    }

  private:
    void push()
    {
        sha_hal_wait_idle();
        sha_hal_hash_block(SHA2_256, block_, sizeof(block_) / 4U, first_);
        first_ = false;
        fill_ = 0U;
    }

    alignas(4) uint8_t block_[64] = {};  // the engine's text registers take whole words
    size_t fill_ = 0U;
    uint64_t total_ = 0U;
    bool first_ = true;
};

void engineDoubleSha256Parts(const ByteSpan *parts, size_t part_count, uint8_t out[kSha256Bytes])
{
    EngineSha256 inner;
    for (size_t i = 0U; i < part_count; i++)
    {
        inner.update(parts[i].data, parts[i].len);
    }
    uint8_t first[kSha256Bytes] = {};
    inner.finish(first);
    EngineSha256 outer;
    outer.update(first, sizeof(first));
    outer.finish(out);
}

/** Lengths around each padding edge, an 80-byte header and parts that cross block edges. */
bool engineMatchesPsa()
{
    uint8_t msg[150] = {};
    for (size_t i = 0U; i < sizeof(msg); i++)
    {
        msg[i] = static_cast<uint8_t>((i * 131U) + 7U);
    }
    const ByteSpan cases[][3] = {
        {{msg, 0U}, {nullptr, 0U}, {nullptr, 0U}},
        {{msg, 55U}, {nullptr, 0U}, {nullptr, 0U}},
        {{msg, 56U}, {nullptr, 0U}, {nullptr, 0U}},
        {{msg, 64U}, {nullptr, 0U}, {nullptr, 0U}},
        {{msg, 80U}, {nullptr, 0U}, {nullptr, 0U}},
        {{msg, 55U}, {&msg[55], 9U}, {&msg[64], 86U}},
    };
    for (const auto &parts : cases)
    {
        uint8_t engine[kSha256Bytes] = {};
        uint8_t reference[kSha256Bytes] = {};
        {
            const EngineLock lock;
            engineDoubleSha256Parts(parts, 3U, engine);
        }
        if (!psaDoubleSha256Parts(parts, 3U, reference) || (std::memcmp(engine, reference, kSha256Bytes) != 0))
        {
            return false;
        }
    }
    return true;
}

constexpr uint8_t kEngineUnchecked = 0U;
constexpr uint8_t kEngineOn = 1U;
constexpr uint8_t kEngineOff = 2U;
std::atomic<uint8_t> s_engine_state{kEngineUnchecked};

bool useEngine()
{
    uint8_t state = s_engine_state.load(std::memory_order_relaxed);
    if (state == kEngineUnchecked)
    {
        // Two first callers may both check; they reach the same answer.
        state = engineMatchesPsa() ? kEngineOn : kEngineOff;
        if (state == kEngineOn)
        {
            ESP_LOGI(TAG, "SHA-256 on the SHA engine (matches software)");
        }
        else
        {
            ESP_LOGE(TAG, "SHA engine disagrees with software SHA-256; software for this session");
        }
        s_engine_state.store(state, std::memory_order_relaxed);
    }
    return state == kEngineOn;
}

#endif // PM_SHA256D_ENGINE

} // namespace

bool doubleSha256(const uint8_t *data, size_t len, uint8_t out[kSha256Bytes])
{
    const ByteSpan part = {data, len};
    return doubleSha256Parts(&part, 1U, out);
}

bool doubleSha256Parts(const ByteSpan *parts, size_t part_count, uint8_t out[kSha256Bytes])
{
    if ((out == nullptr) || !partsValid(parts, part_count))
    {
        return false;
    }
#if PM_SHA256D_ENGINE
    if (useEngine())
    {
        const EngineLock lock;
        engineDoubleSha256Parts(parts, part_count, out);
        return true;
    }
#endif
    return psaDoubleSha256Parts(parts, part_count, out);
}

bool computeMerkleRoot(const uint8_t coinbase_hash[kSha256Bytes],
                       const uint8_t branches[][kSha256Bytes], size_t branch_count,
                       uint8_t merkle_root[kSha256Bytes])
{
    if ((coinbase_hash == nullptr) || (merkle_root == nullptr) ||
        ((branches == nullptr) && (branch_count > 0U)))
    {
        return false;
    }
    std::memmove(merkle_root, coinbase_hash, kSha256Bytes);
    uint8_t concat[2U * kSha256Bytes] = {};
    const ByteSpan node = {concat, sizeof(concat)};
#if PM_SHA256D_ENGINE
    if (useEngine())
    {
        const EngineLock lock;  // once for the whole fold
        for (size_t i = 0U; i < branch_count; i++)
        {
            std::memcpy(concat, merkle_root, kSha256Bytes);
            std::memcpy(&concat[kSha256Bytes], branches[i], kSha256Bytes);
            engineDoubleSha256Parts(&node, 1U, merkle_root);
        }
        return true;
    }
#endif
    for (size_t i = 0U; i < branch_count; i++)
    {
        std::memcpy(concat, merkle_root, kSha256Bytes);
        std::memcpy(&concat[kSha256Bytes], branches[i], kSha256Bytes);
        if (!psaDoubleSha256Parts(&node, 1U, merkle_root))
        {
            return false;
        }
    }
    return true;
}

} // namespace PMHelpers
