// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file a3197_driver.cpp
 * @brief Avalon A3197 ASIC Driver implementation
 *
 * Protocol reference: Canaan's canaan_sdk_for_linux, apps/miner/hal/asic/a3197s (MIT), and cgminer
 * (GPL-3.0). The code is our own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "a3197_driver.h"
#include "core/fault_injection.h"
#include "helpers/crypto/sha256d.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

static const char *const TAG = "A3197";

using namespace PMAsic::A3197Proto;
using namespace PMAsic::A3197Reg;

namespace PMAsic
{

const char *const A3197Driver::DRIVER_VERSION = "0.1.0";
const char *const A3197Driver::HARDWARE_REV = "A3197";

namespace
{
static constexpr uint32_t A3197_AVALON_DEFAULT_NONCE_MASK_BITS = 25U;
static constexpr uint32_t A3197_AVALON_DEFAULT_HIT_DIFFICULTY =
    1UL << (A3197_AVALON_DEFAULT_NONCE_MASK_BITS - 24U);
static constexpr uint32_t A3197_AVALON_MAX_HIT_DIFFICULTY = 256U;

static uint32_t floorPowerOfTwoLocal(uint32_t value)
{
    if (value == 0U)
    {
        return 0U;
    }

    value |= (value >> 1U);
    value |= (value >> 2U);
    value |= (value >> 4U);
    value |= (value >> 8U);
    value |= (value >> 16U);
    return value - (value >> 1U);
}

static inline void writeBe32(uint8_t *data, uint32_t value)
{
    data[0] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
    data[1] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    data[2] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    data[3] = static_cast<uint8_t>(value & 0xFFU);
}

static uint32_t calcA3197PllActualMhz(uint32_t reg_value)
{
    const uint32_t p = (reg_value >> 16U) & 0xFFU;
    const uint32_t n = (reg_value >> 8U) & 0xFFU;
    const uint32_t mode = reg_value & 0xFFU;
    const uint32_t x2 = (2U * n) + (((mode & 0x80U) != 0U) ? 1U : 0U);
    uint32_t div = 1U << (p / 2U);

    if ((mode & 0x7FU) == 0x05U)
    {
        div <<= 1U;
    }

    return (24U * x2) / (2U * div);
}

static uint32_t calcA3197PllRegisterFromMhz(uint32_t target_mhz)
{
    static constexpr uint8_t PLL_DIVIDER_LIST[] = {8U, 6U, 4U, 2U, 0U};
    static constexpr uint8_t PLL_MODE_LIST[] = {0x03U, 0x83U, 0x85U};

    uint32_t best_reg = 0x90084203U;
    uint32_t best_mhz = 0U;

    for (size_t pi = 0U; pi < (sizeof(PLL_DIVIDER_LIST) / sizeof(PLL_DIVIDER_LIST[0]));
         pi++)
    {
        const uint32_t p = PLL_DIVIDER_LIST[pi];

        for (size_t mi = 0U; mi < (sizeof(PLL_MODE_LIST) / sizeof(PLL_MODE_LIST[0])); mi++)
        {
            const uint32_t mode = PLL_MODE_LIST[mi];
            uint32_t n_first = 0U;
            uint32_t n_last = 0U;

            if (p == 8U)
            {
                if (mode != 0x03U)
                {
                    continue;
                }

                n_first = 0x42U;
                n_last = 0x4FU;
            }
            else if (mode == 0x85U)
            {
                if (p == 6U)
                {
                    continue;
                }

                n_first = 0x4FU;
                n_last = 0x9DU;
            }
            else
            {
                n_first = 0x28U;
                n_last = 0x4FU;

                if ((mode == 0x83U) && (p != 0U))
                {
                    n_last = 0x4EU;
                }
            }

            for (uint32_t n = n_first; n <= n_last; n++)
            {
                const uint32_t reg_value =
                    0x90000000U | (p << 16U) | (n << 8U) | mode;
                const uint32_t mhz = calcA3197PllActualMhz(reg_value);

                if ((mhz <= target_mhz) && (mhz > best_mhz))
                {
                    best_mhz = mhz;
                    best_reg = reg_value;
                }
            }
        }
    }

    return best_reg;
}

static uint8_t calcA3197MuxDivMode(uint32_t freq_mhz)
{
    uint8_t mode = 10U;

    if (freq_mhz < 400U)
    {
        mode = 4U;
    }
    else if (freq_mhz < 600U)
    {
        mode = 6U;
    }
    else if (freq_mhz < 800U)
    {
        mode = 8U;
    }

    return mode;
}

static constexpr uint8_t kCrc8Table[256] = {
    0x00, 0xD5, 0x7F, 0xAA, 0xFE, 0x2B, 0x81, 0x54, 0x29, 0xFC, 0x56, 0x83, 0xD7, 0x02, 0xA8,
    0x7D, 0x52, 0x87, 0x2D, 0xF8, 0xAC, 0x79, 0xD3, 0x06, 0x7B, 0xAE, 0x04, 0xD1, 0x85, 0x50,
    0xFA, 0x2F, 0xA4, 0x71, 0xDB, 0x0E, 0x5A, 0x8F, 0x25, 0xF0, 0x8D, 0x58, 0xF2, 0x27, 0x73,
    0xA6, 0x0C, 0xD9, 0xF6, 0x23, 0x89, 0x5C, 0x08, 0xDD, 0x77, 0xA2, 0xDF, 0x0A, 0xA0, 0x75,
    0x21, 0xF4, 0x5E, 0x8B, 0x9D, 0x48, 0xE2, 0x37, 0x63, 0xB6, 0x1C, 0xC9, 0xB4, 0x61, 0xCB,
    0x1E, 0x4A, 0x9F, 0x35, 0xE0, 0xCF, 0x1A, 0xB0, 0x65, 0x31, 0xE4, 0x4E, 0x9B, 0xE6, 0x33,
    0x99, 0x4C, 0x18, 0xCD, 0x67, 0xB2, 0x39, 0xEC, 0x46, 0x93, 0xC7, 0x12, 0xB8, 0x6D, 0x10,
    0xC5, 0x6F, 0xBA, 0xEE, 0x3B, 0x91, 0x44, 0x6B, 0xBE, 0x14, 0xC1, 0x95, 0x40, 0xEA, 0x3F,
    0x42, 0x97, 0x3D, 0xE8, 0xBC, 0x69, 0xC3, 0x16, 0xEF, 0x3A, 0x90, 0x45, 0x11, 0xC4, 0x6E,
    0xBB, 0xC6, 0x13, 0xB9, 0x6C, 0x38, 0xED, 0x47, 0x92, 0xBD, 0x68, 0xC2, 0x17, 0x43, 0x96,
    0x3C, 0xE9, 0x94, 0x41, 0xEB, 0x3E, 0x6A, 0xBF, 0x15, 0xC0, 0x4B, 0x9E, 0x34, 0xE1, 0xB5,
    0x60, 0xCA, 0x1F, 0x62, 0xB7, 0x1D, 0xC8, 0x9C, 0x49, 0xE3, 0x36, 0x19, 0xCC, 0x66, 0xB3,
    0xE7, 0x32, 0x98, 0x4D, 0x30, 0xE5, 0x4F, 0x9A, 0xCE, 0x1B, 0xB1, 0x64, 0x72, 0xA7, 0x0D,
    0xD8, 0x8C, 0x59, 0xF3, 0x26, 0x5B, 0x8E, 0x24, 0xF1, 0xA5, 0x70, 0xDA, 0x0F, 0x20, 0xF5,
    0x5F, 0x8A, 0xDE, 0x0B, 0xA1, 0x74, 0x09, 0xDC, 0x76, 0xA3, 0xF7, 0x22, 0x88, 0x5D, 0xD6,
    0x03, 0xA9, 0x7C, 0x28, 0xFD, 0x57, 0x82, 0xFF, 0x2A, 0x80, 0x55, 0x01, 0xD4, 0x7E, 0xAB,
    0x84, 0x51, 0xFB, 0x2E, 0x7A, 0xAF, 0x05, 0xD0, 0xAD, 0x78, 0xD2, 0x07, 0x53, 0x86, 0x2C,
    0xF9};
} // namespace

// ===================================================================
// Construction / destruction
// ===================================================================

A3197Driver::A3197Driver(const BoardConfig::AsicConfig &config,
                         const BoardConfig::A3197Params &params)
    : config_(config), params_(params), status_(AsicStatus::UNINITIALIZED), running_(false),
      current_frequency_mhz_(config.default_frequency), detected_chip_count_(0U),
      ticket_difficulty_(A3197_AVALON_DEFAULT_HIT_DIFFICULTY), version_mask_(0U),
      target_low_(0U), target_high_(0U),
      nonce_updates_enabled_(false), poll_chip_index_(0U), sensor_refresh_chip_index_(0U),
      spdlog_scan_chip_index_(0U), last_sensor_refresh_ms_(0U),
      last_spdlog_refresh_ms_(0U), next_core_dump_ms_(0U),
      start_time_ms_(0U),
      total_hashes_(0U), valid_nonces_(0U), hardware_errors_(0U), estimated_hashrate_hps_(0U),
      spdlog_fail_total_(0U),
      spdlog_window_lsb_(A3197Proto::DEFAULT_SPDLOG_WINDOW_LSB),
      spdlog_backoff_until_ms_(0U), last_spdlog_window_warn_ms_(0U),
      last_spdlog_debug_log_ms_(0U),
      last_work_version_(0U), has_last_work_version_(false), has_rolling_work_template_(false),
      rolling_next_nonce2_token_(0U), rolled_job_valid_(false), rolled_job_id_(0U),
      rolled_job_next_token_(0U), last_work_dispatch_ms_(0U), pll_runtime_update_done_(false),
      core_register_update_pending_(false), next_work_context_slot_(0U),
      buffered_head_(0U), buffered_count_(0U), uart_bus_(nullptr)
{
    for (uint8_t i = 0U; i < A3197Proto::MAX_CHIPS; i++)
    {
        chip_temp_cache_[i] = -273.0f;
        chip_voltage_cache_[i] = -1.0f;
        pvt_sel_cache_[i] = 0U;
        pvt_mode_cache_[i] = 0U;
    }
    std::memset(last_hash_ms_, 0, sizeof(last_hash_ms_));
    clearSpdlogState();
    if (params_.spdlog_window_lsb != 0U &&
        params_.spdlog_window_lsb <= A3197Proto::SPDLOG_TIMER_LSB_MASK)
    {
        spdlog_window_lsb_ = params_.spdlog_window_lsb;
    }
    std::memset(active_version_lanes_, 0, sizeof(active_version_lanes_));
    std::memset(programmed_version_lanes_, 0xFF, sizeof(programmed_version_lanes_));
    std::memset(&rolling_work_template_, 0, sizeof(rolling_work_template_));
    clearWorkContexts();
    clearBufferedResults();
}

A3197Driver::~A3197Driver()
{
    if (running_)
    {
        (void)stop();
    }
}

// ===================================================================
// Static helpers
// ===================================================================

uint8_t A3197Driver::crc8Reverse(const uint8_t *data, size_t len)
{
    uint8_t crc = 0U;
    if (data == nullptr)
    {
        return crc;
    }

    for (size_t i = 0U; i < len; i++)
    {
        crc ^= data[(len - 1U) - i];
        crc = kCrc8Table[crc];
    }
    return crc;
}

uint32_t A3197Driver::bswap32(uint32_t value)
{
    return ((value >> 24U) & 0x000000FFU) | ((value >> 8U) & 0x0000FF00U) |
           ((value << 8U) & 0x00FF0000U) | ((value << 24U) & 0xFF000000U);
}

uint32_t A3197Driver::readLe32(const uint8_t *data)
{
    if (data == nullptr)
    {
        return 0U;
    }
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8U) |
           (static_cast<uint32_t>(data[2]) << 16U) | (static_cast<uint32_t>(data[3]) << 24U);
}

void A3197Driver::writeLe32(uint8_t *dst, uint32_t value)
{
    if (dst == nullptr)
    {
        return;
    }
    dst[0] = static_cast<uint8_t>(value & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
}

static uint8_t readPackedByte(const uint32_t *words, uint32_t byte_offset)
{
    if (words == nullptr)
    {
        return 0U;
    }

    const uint32_t word = words[byte_offset / 4U];
    const uint32_t shift = (byte_offset % 4U) * 8U;
    return static_cast<uint8_t>((word >> shift) & 0xFFU);
}

static uint32_t readPackedLe32(const uint32_t *words, uint32_t byte_offset)
{
    return static_cast<uint32_t>(readPackedByte(words, byte_offset)) |
           (static_cast<uint32_t>(readPackedByte(words, byte_offset + 1U)) << 8U) |
           (static_cast<uint32_t>(readPackedByte(words, byte_offset + 2U)) << 16U) |
           (static_cast<uint32_t>(readPackedByte(words, byte_offset + 3U)) << 24U);
}

static void swapEndianWordsCopy(uint8_t *dst, const uint8_t *src, size_t len)
{
    if ((dst == nullptr) || (src == nullptr))
    {
        return;
    }

    for (size_t i = 0U; i < len; i += 4U)
    {
        dst[i + 0U] = src[i + 3U];
        dst[i + 1U] = src[i + 2U];
        dst[i + 2U] = src[i + 1U];
        dst[i + 3U] = src[i + 0U];
    }
}

void A3197Driver::applyNonce2TokenToWork(MiningWork *work, uint32_t token)
{
    if (work == nullptr || work->extranonce2_len == 0U)
    {
        return;
    }

    const uint8_t len = work->extranonce2_len;
    for (uint8_t i = 0U; i < len; i++)
    {
        work->extranonce2[i] = 0U;
    }

    const uint8_t take = (len > 4U) ? 4U : len;
    for (uint8_t i = 0U; i < take; i++)
    {
        const uint8_t shift = static_cast<uint8_t>(i * 8U);
        work->extranonce2[i] = static_cast<uint8_t>((token >> shift) & 0xFFU);
    }
}

uint32_t A3197Driver::extractNonce2Token(const MiningWork *work)
{
    if (work == nullptr || work->extranonce2_len == 0U)
    {
        return 0U;
    }

    const uint8_t len = work->extranonce2_len;
    const uint8_t take = (len > 4U) ? 4U : len;

    uint32_t token = 0U;
    bool has_avalon_token = false;
    for (uint8_t i = 0U; i < take; i++)
    {
        token |= static_cast<uint32_t>(work->extranonce2[i]) << static_cast<uint8_t>(i * 8U);
        has_avalon_token = has_avalon_token || (work->extranonce2[i] != 0U);
    }
    if (has_avalon_token)
    {
        return token;
    }

    const uint8_t start = static_cast<uint8_t>(len - take);
    token = 0U;
    for (uint8_t i = 0U; i < take; i++)
    {
        token = (token << 8U) | static_cast<uint32_t>(work->extranonce2[start + i]);
    }
    return token;
}

uint32_t A3197Driver::encodeNonceMaskFromDifficulty(uint32_t difficulty)
{
    if (difficulty <= 1U)
    {
        return 0U;
    }

    uint32_t exponent = 0U;
    uint32_t value = difficulty;
    while (value > 1U)
    {
        value >>= 1U;
        exponent++;
    }

    uint32_t mask_bits = 24U + exponent;
    if (mask_bits > 32U)
    {
        mask_bits = 32U;
    }

    uint32_t bit_count = mask_bits - 24U;
    if (bit_count == 0U)
    {
        return 0U;
    }
    if (bit_count >= 8U)
    {
        return 0xFFU;
    }
    return static_cast<uint32_t>((1U << bit_count) - 1U);
}

uint64_t A3197Driver::estimateHashrateFromSpdlogPassCountQ8(uint64_t pass_q8,
                                                           uint32_t ticket_difficulty,
                                                           uint32_t spdlog_timer_lsb)
{
    // H = pass * diff * 2^24 / window_seconds, with window_seconds = lsb * 2^20 / REF_CLOCK_HZ,
    // i.e. H = pass_q8 * diff * kSpdlogHzPerPassQ8PerDiffLsb / lsb. See the header for the
    // derivation; the vendor's "0.256 MH/s per pass" is this identity at diff 2 and lsb 3000.
    const uint64_t lsb = static_cast<uint64_t>(spdlog_timer_lsb) &
                         static_cast<uint64_t>(A3197Proto::SPDLOG_TIMER_LSB_MASK);
    if (pass_q8 == 0U || lsb == 0U)
    {
        return 0U;
    }

    uint32_t effective_difficulty = ticket_difficulty;
    if (effective_difficulty == 0U)
    {
        effective_difficulty = A3197_AVALON_DEFAULT_HIT_DIFFICULTY;
    }
    if (effective_difficulty > A3197_AVALON_MAX_HIT_DIFFICULTY)
    {
        effective_difficulty = A3197_AVALON_MAX_HIT_DIFFICULTY;
    }

    const uint64_t difficulty = static_cast<uint64_t>(effective_difficulty);
    if (pass_q8 > (UINT64_MAX / difficulty))
    {
        return UINT64_MAX;
    }
    const uint64_t weighted_pass_q8 = pass_q8 * difficulty;

    // Divide before the wide multiply so saturation is unreachable for real inputs, and split
    // out the remainder so the result stays an exact floor: w*K/lsb == q*K + (r*K)/lsb.
    const uint64_t quotient = weighted_pass_q8 / lsb;
    const uint64_t remainder = weighted_pass_q8 % lsb;
    if (quotient > (UINT64_MAX / kSpdlogHzPerPassQ8PerDiffLsb))
    {
        return UINT64_MAX;
    }
    // remainder < lsb <= 0xFFFF, so remainder * 1500000 < 1e11 and cannot overflow.
    return (quotient * kSpdlogHzPerPassQ8PerDiffLsb) +
           ((remainder * kSpdlogHzPerPassQ8PerDiffLsb) / lsb);
}

uint64_t A3197Driver::estimateHashrateFromSpdlogPassCount(uint64_t pass_count,
                                                          uint32_t ticket_difficulty,
                                                          uint32_t spdlog_timer_lsb)
{
    if (pass_count > (UINT64_MAX >> kSpdlogPassFracBits))
    {
        return UINT64_MAX;
    }
    return estimateHashrateFromSpdlogPassCountQ8(pass_count << kSpdlogPassFracBits,
                                                 ticket_difficulty, spdlog_timer_lsb);
}

uint32_t A3197Driver::spdlogTimerRunValue() const
{
    return A3197Proto::SPDLOG_TIMER_ENABLE_BIT |
           (spdlog_window_lsb_ & A3197Proto::SPDLOG_TIMER_LSB_MASK);
}

uint32_t A3197Driver::spdlogTimerValidValue() const
{
    return spdlogTimerRunValue() | A3197Proto::SPDLOG_TIMER_VALID_BIT;
}

uint32_t A3197Driver::spdlogWindowMs() const
{
    // 64-bit math is required: 0xFFFF * 2^20 overflows uint32_t.
    return static_cast<uint32_t>(
        (static_cast<uint64_t>(spdlog_window_lsb_) *
         static_cast<uint64_t>(A3197Proto::SPDLOG_TIMER_MID_CLK_CYCLES_PER_LSB)) /
        (static_cast<uint64_t>(A3197Proto::REF_CLOCK_HZ) / 1000ULL));
}

uint16_t A3197Driver::spdlogMissResetThreshold() const
{
    // Express the reset threshold in time so it keeps its meaning if the poll interval or the
    // chip count changes: the round-robin visits each chip every interval * chip_count.
    uint32_t chips = detected_chip_count_;
    if (chips == 0U)
    {
        chips = 1U;
    }
    const uint32_t per_chip_period_ms = SPDLOG_REFRESH_INTERVAL_MS * chips;
    uint32_t threshold = kSpdlogMissResetWindowMs / per_chip_period_ms;
    if (threshold < 2U)
    {
        threshold = 2U;
    }
    if (threshold > UINT16_MAX)
    {
        threshold = UINT16_MAX;
    }
    return static_cast<uint16_t>(threshold);
}

void A3197Driver::updateSpdlogChipRateFromPassCount(uint8_t chip, uint32_t pass_count,
                                                    uint32_t fail_count)
{
    if (chip >= A3197Proto::MAX_CHIPS)
    {
        return;
    }

    uint32_t pass = pass_count;
    uint32_t fail = fail_count;
    if (pass > kSpdlogMaxPassCount)
    {
        pass = kSpdlogMaxPassCount;
    }
    if (fail > kSpdlogMaxPassCount)
    {
        fail = kSpdlogMaxPassCount;
    }

    const uint32_t pass_q8 = pass << kSpdlogPassFracBits;
    const uint32_t fail_q8 = fail << kSpdlogPassFracBits;
    const uint64_t weight = 1ULL << kSpdlogEmaShift;

    if (!spdlog_ema_primed_[chip])
    {
        spdlog_pass_ema_q8_[chip] = pass_q8;
        spdlog_fail_ema_q8_[chip] = fail_q8;
        spdlog_ema_primed_[chip] = true;
    }
    else
    {
        spdlog_pass_ema_q8_[chip] = static_cast<uint32_t>(
            ((static_cast<uint64_t>(spdlog_pass_ema_q8_[chip]) * (weight - 1ULL)) +
             static_cast<uint64_t>(pass_q8)) /
            weight);
        spdlog_fail_ema_q8_[chip] = static_cast<uint32_t>(
            ((static_cast<uint64_t>(spdlog_fail_ema_q8_[chip]) * (weight - 1ULL)) +
             static_cast<uint64_t>(fail_q8)) /
            weight);
    }

    // Hashrate is the RAW per-window count, which is by definition the mean hashrate over that
    // window -- the chip's counter integrates every qualifying hash across it. Blending windows
    // here would report something other than "average over the last window".
    spdlog_chip_rate_hps_[chip] =
        estimateHashrateFromSpdlogPassCount(static_cast<uint64_t>(pass), coreMaskDifficulty(),
                                            spdlog_window_lsb_);

    // Quality keeps the smoothed pair: fail is only a handful of counts per window, so the raw
    // ratio would swing across roughly 98.7%-100% window to window. This is the only remaining
    // consumer of the pass/fail EMAs.
    const uint64_t total_q8 = static_cast<uint64_t>(spdlog_pass_ema_q8_[chip]) +
                              static_cast<uint64_t>(spdlog_fail_ema_q8_[chip]);
    if (total_q8 > 0U)
    {
        const double quality =
            1.0 - (static_cast<double>(spdlog_fail_ema_q8_[chip]) / static_cast<double>(total_q8));
        chip_quality_cache_[chip] = static_cast<float>(quality);
        chip_quality_update_ms_[chip] =
            static_cast<uint64_t>(esp_timer_get_time() / 1000);
    }
    else
    {
        chip_quality_cache_[chip] = -1.0f;
        chip_quality_update_ms_[chip] = 0U;
    }
}

void A3197Driver::resetSpdlogChipState(uint8_t chip, uint64_t now_ms)
{
    if (chip >= A3197Proto::MAX_CHIPS)
    {
        return;
    }

    clearSpdlogChip(chip);
    (void)writeRegister(static_cast<uint16_t>(chip), SPDLOG_TIMER, spdlogTimerRunValue());
    spdlog_timer_start_ms_[chip] = now_ms;
}

void A3197Driver::clearSpdlogChip(uint8_t chip)
{
    spdlog_timer_start_ms_[chip] = 0U;
    spdlog_chip_rate_hps_[chip] = 0U;
    spdlog_pass_ema_q8_[chip] = 0U;
    spdlog_fail_ema_q8_[chip] = 0U;
    spdlog_ema_primed_[chip] = false;
    chip_quality_cache_[chip] = -1.0f;
    chip_quality_update_ms_[chip] = 0U;
    spdlog_miss_count_[chip] = 0U;
    std::memset(chip_lane_counts_[chip], 0, sizeof(chip_lane_counts_[chip]));
    core_refresh_ms_[chip] = static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

void A3197Driver::clearSpdlogState()
{
    for (uint8_t i = 0U; i < A3197Proto::MAX_CHIPS; i++)
    {
        clearSpdlogChip(i);
    }
}

void A3197Driver::resetRollingDispatch()
{
    has_rolling_work_template_ = false;
    rolling_next_nonce2_token_ = 0U;
    last_work_dispatch_ms_ = 0U;
    pll_runtime_update_done_ = false;
    core_register_update_pending_ = false;
    std::memset(&rolling_work_template_, 0, sizeof(rolling_work_template_));
}

void A3197Driver::syncSpdlogTimers(uint64_t now_ms)
{
    if (detected_chip_count_ == 0U)
    {
        return;
    }

    for (uint8_t i = 0U; i < detected_chip_count_ && i < A3197Proto::MAX_CHIPS; i++)
    {
        (void)writeRegister(static_cast<uint16_t>(i), SPDLOG_TIMER, spdlogTimerRunValue());
        spdlog_timer_start_ms_[i] = now_ms;
    }
}

void A3197Driver::logCoreStateDiagnostics(const char *reason)
{
    if (detected_chip_count_ == 0U)
    {
        return;
    }

    struct NamedReg
    {
        const char *name;
        uint32_t addr;
    };
    static constexpr NamedReg kRegs[] = {
        {"CFG", CFG},        {"ROLLTIME", ROLLTIME},   {"CG_EN", CG_EN},
        {"SPDSYC", SPDSYC_CFG}, {"SS_CTRL", SS_CTRL},  {"PLLCNT1", PLLCNT1},
        {"PLLCOM", PLL_COM_CFG}, {"PLL0", PLL0L1},     {"PLL1", PLL1L1},
        {"PLL2", PLL2L1},    {"PLL3", PLL3L1},         {"MUX", MUX},
        {"SIG", CHIP_SIGNATURE},
    };

    for (uint8_t chip = 0U; chip < detected_chip_count_ && chip < A3197Proto::MAX_CHIPS; chip++)
    {
        char line[240];
        int used = snprintf(line, sizeof(line), "corestate[%s] chip=%u", reason,
                            static_cast<unsigned int>(chip));
        for (const NamedReg &r : kRegs)
        {
            uint32_t value = 0U;
            const esp_err_t err = readRegister(static_cast<uint16_t>(chip), r.addr, &value);
            const int room = static_cast<int>(sizeof(line)) - used;
            if (room <= 1)
            {
                break;
            }
            int written;
            if (err == ESP_OK)
            {
                written = snprintf(line + used, static_cast<size_t>(room), " %s=%08lx", r.name,
                                   static_cast<unsigned long>(value));
            }
            else
            {
                written = snprintf(line + used, static_cast<size_t>(room), " %s=ERR", r.name);
            }
            if (written > 0)
            {
                used += (written < room) ? written : (room - 1);
            }
        }
        ESP_LOGD(TAG, "%s", line);

        // Decode the chip's own core-distribution counters. This is the direct
        // answer to "which lane is each core actually running on", which is what
        // SmartSpeed moves and what the speed-grade histogram below mirrors.
        uint32_t pllcnt0 = 0U;
        uint32_t pllcnt1 = 0U;
        if (readRegister(static_cast<uint16_t>(chip), PLLCNT0, &pllcnt0) == ESP_OK &&
            readRegister(static_cast<uint16_t>(chip), PLLCNT1, &pllcnt1) == ESP_OK)
        {
            ESP_LOGD(TAG,
                     "corestate[%s] chip=%u cores gated=%lu pll0=%lu pll1=%lu pll2=%lu "
                     "pll3=%lu",
                     reason, static_cast<unsigned int>(chip),
                     static_cast<unsigned long>(pllcnt0 & 0xFFU),
                     static_cast<unsigned long>(pllcnt1 & 0xFFU),
                     static_cast<unsigned long>((pllcnt1 >> 8) & 0xFFU),
                     static_cast<unsigned long>((pllcnt1 >> 16) & 0xFFU),
                     static_cast<unsigned long>((pllcnt1 >> 24) & 0xFFU));
        }

        // Core-group enable masks: how many of the 152 groups the chip is told to use.
        uint32_t mask_bits = 0U;
        bool mask_ok = true;
        for (uint32_t i = 0U; i < 5U; i++)
        {
            uint32_t value = 0U;
            if (readRegister(static_cast<uint16_t>(chip), CORE_MASK_0 + (i * 4U), &value) != ESP_OK)
            {
                mask_ok = false;
                break;
            }
            // The last word carries 24 of the 152 bits.
            const uint32_t valid = (CORE_MASK_0 + (i * 4U) == CORE_MASK_4) ? (value & 0x07FFFFFFU)
                                                                          : value;
            for (uint32_t bit = 0U; bit < 32U; bit++)
            {
                if ((valid & (1UL << bit)) != 0UL)
                {
                    mask_bits++;
                }
            }
        }

        // Speed-grade histogram. Each nibble is one core group's grade, and the grade
        // picks its PLL lane through PLLTABLE, so the shape of this histogram is the
        // difference between "cores parked on lane 0" and "cores spread up the lanes".
        uint16_t grade_count[16] = {};
        uint32_t groups_read = 0U;
        bool spd_ok = true;
        for (uint32_t w = 0U; w < SPD_TABLE_WORDS; w++)
        {
            uint32_t value = 0U;
            if (readRegister(static_cast<uint16_t>(chip), SPD_TABLE + (w * 4U), &value) != ESP_OK)
            {
                spd_ok = false;
                break;
            }
            for (uint32_t nib = 0U; nib < 8U; nib++)
            {
                grade_count[(value >> (4U * nib)) & 0xFU]++;
                groups_read++;
            }
        }

        if (!spd_ok || !mask_ok)
        {
            ESP_LOGW(TAG, "corestate[%s] chip=%u: core mask/grade read failed", reason,
                     static_cast<unsigned int>(chip));
            continue;
        }

        char hist[200];
        int hused = snprintf(hist, sizeof(hist),
                             "corestate[%s] chip=%u mask_bits=%lu grades(%lu groups):", reason,
                             static_cast<unsigned int>(chip), static_cast<unsigned long>(mask_bits),
                             static_cast<unsigned long>(groups_read));
        for (uint32_t g = 0U; g < 16U; g++)
        {
            if (grade_count[g] == 0U)
            {
                continue;
            }
            const int room = static_cast<int>(sizeof(hist)) - hused;
            if (room <= 1)
            {
                break;
            }
            const int written = snprintf(hist + hused, static_cast<size_t>(room), " g%lu=%u",
                                         static_cast<unsigned long>(g), grade_count[g]);
            if (written > 0)
            {
                hused += (written < room) ? written : (room - 1);
            }
        }
        ESP_LOGD(TAG, "%s", hist);
    }
}

void A3197Driver::discardSpdlogWindows()
{
    // Pass counts accumulated under the previous nonce mask or PLL setting cannot be scaled by
    // the new ticket difficulty, so restart the windows instead of publishing a corrupt one.
    for (uint8_t i = 0U; i < A3197Proto::MAX_CHIPS; i++)
    {
        spdlog_pass_ema_q8_[i] = 0U;
        spdlog_fail_ema_q8_[i] = 0U;
        spdlog_ema_primed_[i] = false;
        // Quality is derived from the EMAs, so it has to go with them. Leaving it
        // behind made the API serve the pre-change value indefinitely: the cache is
        // only rewritten when a window closes with both counter reads succeeding, so
        // after a frequency or difficulty change the stale number could outlive the
        // condition that produced it by an unbounded time.
        chip_quality_cache_[i] = -1.0f;
        chip_quality_update_ms_[i] = 0U;
    }
    syncSpdlogTimers(static_cast<uint64_t>(esp_timer_get_time() / 1000));
}

void A3197Driver::publishSpdlogHashrateIfLastChip(uint8_t chip, bool timer_window_completed)
{
    if (!timer_window_completed || detected_chip_count_ == 0U)
    {
        return;
    }
    if (chip != (detected_chip_count_ - 1U))
    {
        return;
    }

    publishSpdlogHashrate();
}

void A3197Driver::publishSpdlogHashrate()
{
    uint64_t total_hps = 0U;
    for (uint8_t i = 0U; i < detected_chip_count_ && i < A3197Proto::MAX_CHIPS; i++)
    {
        total_hps += spdlog_chip_rate_hps_[i];
    }
    estimated_hashrate_hps_ = total_hps;
}

void A3197Driver::updateStoppedHashing(uint64_t now_ms)
{
    const bool working = has_rolling_work_template_ && (last_work_dispatch_ms_ != 0U) &&
                         ((now_ms - last_work_dispatch_ms_) < STOPPED_AFTER_MS);
    bool stopped = false;
    for (uint8_t i = 0U; i < detected_chip_count_ && i < A3197Proto::MAX_CHIPS; i++)
    {
        if (!working || (last_hash_ms_[i] == 0U))
        {
            last_hash_ms_[i] = now_ms; // nothing to hash yet: the clock starts with the work
        }
        else if ((now_ms - last_hash_ms_[i]) > STOPPED_AFTER_MS)
        {
            stopped = true;
        }
        else
        {
            // Hashing.
        }
    }
    stopped_hashing_.store(stopped, std::memory_order_relaxed);
}

/* The template's private copy of an external coinbase suffix (OCEAN-size payouts).
 * PSRAM: only the driver's task touches it. One A3197 driver per firmware. */
EXT_RAM_BSS_ATTR static uint8_t s_external_suffix[PMAsic::kWorkCoinbaseSuffixExtMax] = {};

/// merkle root = fold(dSHA256(prefix || extranonce2 || suffix), branches), hashed in parts
static bool rebuildMerkleRoot(const MiningWork *work, const uint8_t *suffix, size_t suffix_len,
                              uint8_t merkle_root[32])
{
    const PMHelpers::ByteSpan parts[3] = {
        {work->coinbase_prefix, static_cast<size_t>(work->coinbase_prefix_len)},
        {work->extranonce2, static_cast<size_t>(work->extranonce2_len)},
        {suffix, suffix_len},
    };
    uint8_t coinbase_hash[PMHelpers::kSha256Bytes] = {};
    if (!PMHelpers::doubleSha256Parts(parts, 3U, coinbase_hash))
    {
        return false;
    }
    return PMHelpers::computeMerkleRoot(coinbase_hash, work->merkle_branches,
                                        static_cast<size_t>(work->merkle_branch_count),
                                        merkle_root);
}

static bool rebuildMerkleRootFromWorkContext(const MiningWork *work, uint8_t merkle_root[32])
{
    if (work == nullptr || merkle_root == nullptr)
    {
        return false;
    }
    if (!work->rebuild_context_valid)
    {
        return false;
    }
    if (work->coinbase_prefix_len > PMAsic::kWorkCoinbasePrefixMax ||
        work->coinbase_suffix_len > PMAsic::kWorkCoinbaseSuffixMax)
    {
        return false;
    }
    if (work->merkle_branch_count > PMAsic::kWorkMerkleBranchMax ||
        work->extranonce2_len > sizeof(work->extranonce2))
    {
        return false;
    }

    // Only the template rebuilds from an external suffix, and its pointer is the driver's
    // own checked copy (adoptExternalSuffix()).
    if (work->coinbase_suffix_ext != nullptr)
    {
        if (work->coinbase_suffix_ext_len > PMAsic::kWorkCoinbaseSuffixExtMax)
        {
            return false;
        }
        return rebuildMerkleRoot(work, work->coinbase_suffix_ext,
                                 static_cast<size_t>(work->coinbase_suffix_ext_len), merkle_root);
    }
    return rebuildMerkleRoot(work, work->coinbase_suffix,
                             static_cast<size_t>(work->coinbase_suffix_len), merkle_root);
}

/// The work's merkle root: rebuilt from the coinbase context when the pool sent one
/// (the A3197 rolls extranonce2 itself), else the root the pool computed.
static bool resolveWorkMerkleRoot(const MiningWork *work, uint8_t merkle_root[32])
{
    if (work->rebuild_context_valid)
    {
        return rebuildMerkleRootFromWorkContext(work, merkle_root);
    }
    std::memcpy(merkle_root, work->merkle_root, 32U);
    return true;
}

static bool buildDispatchHeader80(const MiningWork *work, const uint8_t merkle_root[32], uint8_t header80[80])
{
    if (work == nullptr || header80 == nullptr)
    {
        return false;
    }

    header80[0] = static_cast<uint8_t>(work->version & 0xFFU);
    header80[1] = static_cast<uint8_t>((work->version >> 8U) & 0xFFU);
    header80[2] = static_cast<uint8_t>((work->version >> 16U) & 0xFFU);
    header80[3] = static_cast<uint8_t>((work->version >> 24U) & 0xFFU);
    std::memcpy(header80 + 4U, work->prevhash, 32U);
    std::memcpy(header80 + 36U, merkle_root, 32U);
    header80[68] = static_cast<uint8_t>(work->ntime & 0xFFU);
    header80[69] = static_cast<uint8_t>((work->ntime >> 8U) & 0xFFU);
    header80[70] = static_cast<uint8_t>((work->ntime >> 16U) & 0xFFU);
    header80[71] = static_cast<uint8_t>((work->ntime >> 24U) & 0xFFU);
    header80[72] = static_cast<uint8_t>(work->nbits & 0xFFU);
    header80[73] = static_cast<uint8_t>((work->nbits >> 8U) & 0xFFU);
    header80[74] = static_cast<uint8_t>((work->nbits >> 16U) & 0xFFU);
    header80[75] = static_cast<uint8_t>((work->nbits >> 24U) & 0xFFU);
    std::memset(header80 + 76U, 0, 4U);
    return true;
}

static bool buildAsicWorkHeader80(const MiningWork *work, const uint8_t merkle_root[32], uint8_t header80[80])
{
    if ((work == nullptr) || (header80 == nullptr))
    {
        return false;
    }

    // Match cgminer/RT handoff bytes. cgminer stores header words in
    // big-endian hex order; A3197 receives those words directly.
    writeBe32(header80 + 0U, work->version);
    swapEndianWordsCopy(header80 + 4U, work->prevhash, 32U);
    swapEndianWordsCopy(header80 + 36U, merkle_root, 32U);
    writeBe32(header80 + 68U, work->ntime);
    writeBe32(header80 + 72U, work->nbits);
    std::memset(header80 + 76U, 0, 4U);
    return true;
}

bool A3197Driver::buildWorkPacketFromWork(const MiningWork *work, uint32_t nonce2_token,
                                          A3197WorkPacket *packet)
{
    if (work == nullptr || packet == nullptr)
    {
        return false;
    }

    MiningWork dispatch_work = *work;
    applyNonce2TokenToWork(&dispatch_work, nonce2_token);

    uint8_t merkle_root[32] = {};
    if (!resolveWorkMerkleRoot(&dispatch_work, merkle_root))
    {
        return false;
    }
    return buildWorkPacket(&dispatch_work, nonce2_token, merkle_root, packet);
}

bool A3197Driver::buildWorkPacket(const MiningWork *work, uint32_t nonce2_token,
                                  const uint8_t merkle_root[32], A3197WorkPacket *packet)
{
    if ((work == nullptr) || (packet == nullptr))
    {
        return false;
    }

    uint8_t header80[80] = {};
    if (!buildAsicWorkHeader80(work, merkle_root, header80))
    {
        return false;
    }

    std::memset(packet, 0, sizeof(*packet));
    for (uint8_t i = 0U; i < 15U; i++)
    {
        packet->work[14U - i] = readLe32(header80 + 4U + (4U * i));
    }
    for (uint8_t i = 0U; i < 3U; i++)
    {
        packet->data[i] = readLe32(header80 + 64U + (4U * i));
    }

    packet->init = 0U;
    packet->note[0] = bswap32(nonce2_token);
    packet->note[1] = bswap32(work->job_id);
    packet->note[2] = 0U;
    packet->note[3] = 0U;
    return true;
}

// ===================================================================
// IComponent
// ===================================================================

const char *A3197Driver::getName() const
{
    return (config_.name != nullptr) ? config_.name : "A3197";
}

esp_err_t A3197Driver::initialize()
{
    if (status_ == AsicStatus::INITIALIZING)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (running_)
    {
        esp_err_t stop_err = stop();
        if (stop_err != ESP_OK)
        {
            return stop_err;
        }
    }

    status_ = AsicStatus::INITIALIZING;
    uart_bus_ = PMHAL::UartBus::get(config_.uart_bus);
    if (uart_bus_ == nullptr)
    {
        status_ = AsicStatus::ERROR;
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = uart_bus_->setBaudRate(config_.startup_baud);
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = initResetPin();
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = initModePin();
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = reset();
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = enumerateChips();
    if (err != ESP_OK || detected_chip_count_ == 0U)
    {
        status_ = AsicStatus::ERROR;
        return (err == ESP_OK) ? ESP_ERR_NOT_FOUND : err;
    }

    err = configureDefaults();
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = configurePll(config_.default_frequency);
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    if (config_.work_baud > config_.startup_baud)
    {
        (void)setUartBaud(config_.work_baud);
    }

    sensor_refresh_chip_index_ = 0U;
    spdlog_scan_chip_index_ = 0U;
    last_sensor_refresh_ms_ = 0U;
    last_spdlog_refresh_ms_ = 0U;
    estimated_hashrate_hps_ = 0U;
    resetRollingDispatch();
    clearSpdlogState();
    status_ = AsicStatus::IDLE;
    return ESP_OK;
}

esp_err_t A3197Driver::start()
{
    if (status_ != AsicStatus::IDLE)
    {
        return ESP_ERR_INVALID_STATE;
    }

    enterConfigMode();

    running_ = true;
    status_ = AsicStatus::MINING;
    start_time_ms_ = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    total_hashes_ = 0U;
    valid_nonces_ = 0U;
    hardware_errors_ = 0U;
    spdlog_fail_total_ = 0U;
    poll_chip_index_ = 0U;
    sensor_refresh_chip_index_ = 0U;
    spdlog_scan_chip_index_ = 0U;
    last_sensor_refresh_ms_ = 0U;
    last_spdlog_refresh_ms_ = 0U;
    estimated_hashrate_hps_ = 0U;
    nonce_updates_enabled_ = false;
    resetRollingDispatch();
    clearSpdlogState();
    std::memset(last_hash_ms_, 0, sizeof(last_hash_ms_));
    stopped_hashing_.store(false, std::memory_order_relaxed);
    clearWorkContexts();
    clearBufferedResults();
    syncSpdlogTimers(start_time_ms_);
    // SmartSpeed needs a few of its own adaptation windows before the per-group
    // grades mean anything, so take the first snapshot a minute in rather than at
    // start, then keep sampling in case the state changes at runtime.
    next_core_dump_ms_ = start_time_ms_ + 60000ULL;
    return ESP_OK;
}

esp_err_t A3197Driver::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    (void)flushWork();
    enterConfigMode();
    running_ = false;
    stopped_hashing_.store(false, std::memory_order_relaxed);
    status_ = AsicStatus::IDLE;

    // Drop cached sensor readings the way reset() does: nothing refreshes them
    // while stopped, and a stale value must not reach thermal control.
    last_sensor_refresh_ms_ = 0U;
    for (uint8_t i = 0U; i < A3197Proto::MAX_CHIPS; i++)
    {
        chip_temp_cache_[i] = -273.0f;
        chip_voltage_cache_[i] = -1.0f;
    }
    return ESP_OK;
}

bool A3197Driver::isRunning() const
{
    return running_;
}

// ===================================================================
// Configuration
// ===================================================================

esp_err_t A3197Driver::setFrequency(uint32_t freq_mhz)
{
    if (freq_mhz < config_.min_frequency || freq_mhz > config_.max_frequency)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (status_ == AsicStatus::UNINITIALIZED || status_ == AsicStatus::INITIALIZING)
    {
        return ESP_ERR_INVALID_STATE;
    }
    // Bench only: fail as a PLL write would, leaving the clock where it was.
    if (PMCore::faultInjected(PMCore::InjectedFault::ASIC_FREQ_FAIL))
    {
        ESP_LOGW(TAG, "setFrequency(%lu) failing on purpose (injected asic_freq_fail)",
                 static_cast<unsigned long>(freq_mhz));
        return ESP_FAIL;
    }

    esp_err_t err = configurePll(freq_mhz);
    if (err != ESP_OK)
    {
        return err;
    }
    current_frequency_mhz_ = freq_mhz;
    // The in-flight window straddles two clock rates, so its pass count means nothing.
    discardSpdlogWindows();
    return ESP_OK;
}

uint32_t A3197Driver::getFrequency() const
{
    return current_frequency_mhz_;
}

// ===================================================================
// Work management
// ===================================================================

bool A3197Driver::adoptExternalSuffix(const MiningWork *work)
{
    if ((work->coinbase_suffix_ext == nullptr) || (work->coinbase_suffix_ext_len == 0U) ||
        (work->coinbase_suffix_ext_len > PMAsic::kWorkCoinbaseSuffixExtMax) ||
        (work->coinbase_prefix_len == 0U) ||
        (work->coinbase_prefix_len > PMAsic::kWorkCoinbasePrefixMax) ||
        (work->merkle_branch_count > PMAsic::kWorkMerkleBranchMax) ||
        (work->extranonce2_len > sizeof(work->extranonce2)))
    {
        return false;
    }
    const size_t len = static_cast<size_t>(work->coinbase_suffix_ext_len);
    std::memcpy(s_external_suffix, work->coinbase_suffix_ext, len);

    // The work's own extranonce2 must give back the root the pool client built; anything
    // else means the client's storage has moved on to another job since.
    uint8_t rebuilt[32] = {};
    if (!rebuildMerkleRoot(work, s_external_suffix, len, rebuilt) ||
        (std::memcmp(rebuilt, work->merkle_root, sizeof(rebuilt)) != 0))
    {
        ESP_LOGW(TAG, "External coinbase suffix (%u bytes) does not match job %s: mined as is",
                 static_cast<unsigned int>(len), work->job_id_str);
        return false;
    }
    ESP_LOGI(TAG, "Job %s: rebuilding from a %u-byte coinbase suffix every %lu ms",
             work->job_id_str, static_cast<unsigned int>(len),
             static_cast<unsigned long>(WORK_DISPATCH_INTERVAL_MS));
    return true;
}

esp_err_t A3197Driver::submitWork(const MiningWork *work)
{
    if (work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (status_ != AsicStatus::MINING || !running_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    prepareVersionLanes(work->version);
    esp_err_t err = writeVersionLanesIfChanged();
    if (err != ESP_OK)
    {
        hardware_errors_++;
        return err;
    }

    err = applyTargetFromWork(work);
    if (err != ESP_OK)
    {
        hardware_errors_++;
        return err;
    }

    rolling_work_template_ = *work;
    // Never keep the pool client's pointer: the template rebuilds only from the checked copy.
    rolling_work_template_.coinbase_suffix_ext = nullptr;
    rolling_work_template_.coinbase_suffix_ext_len = 0U;
    if (!work->rebuild_context_valid && adoptExternalSuffix(work))
    {
        rolling_work_template_.coinbase_suffix_ext = s_external_suffix;
        rolling_work_template_.coinbase_suffix_ext_len = work->coinbase_suffix_ext_len;
        rolling_work_template_.rebuild_context_valid = true;
    }
    rolling_next_nonce2_token_ = extractNonce2Token(work);
    // The same job again (after a re-init, or new work on it): carry on above the tokens
    // already dispatched for it. The work's own token is the pool client's extranonce2
    // counter, one step on, well inside the range rolled since.
    if (rolled_job_valid_ && (work->job_id == rolled_job_id_) &&
        (rolling_next_nonce2_token_ < rolled_job_next_token_))
    {
        rolling_next_nonce2_token_ = rolled_job_next_token_;
    }
    has_rolling_work_template_ = true;
    last_work_dispatch_ms_ = 0U;
    has_last_work_version_ = true;
    last_work_version_ = work->version;

    err = dispatchRollingWorkIfDue();
    if (err != ESP_OK)
    {
        hardware_errors_++;
        return err;
    }

    return ESP_OK;
}

esp_err_t A3197Driver::pollResults(MiningResult *result, uint32_t timeout_ms)
{
    if (result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (status_ != AsicStatus::MINING || !running_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (detected_chip_count_ == 0U)
    {
        return ESP_ERR_TIMEOUT;
    }

    (void)timeout_ms;

    const uint32_t op_timeout = 1U;
    for (uint8_t cycle = 0U; cycle < TASK_PROCESS_CYCLES_PER_POLL; cycle++)
    {
        (void)refreshHashrateFromSpdlogIfDue();
        (void)refreshSensorTelemetryIfDue();

        for (uint8_t scan = 0U; scan < detected_chip_count_; scan++)
        {
            const uint16_t chip = static_cast<uint16_t>(poll_chip_index_);
            poll_chip_index_ = static_cast<uint8_t>((poll_chip_index_ + 1U) % detected_chip_count_);

            bool has_result = false;
            MiningResult primary = {};
            const esp_err_t err = pollChipForNonces(chip, &primary, &has_result, op_timeout);
            if ((err == ESP_OK) && has_result)
            {
                if (!enqueueBufferedResult(primary))
                {
                    hardware_errors_++;
                }
            }
        }
        const bool core_update_was_pending = core_register_update_pending_;
        const esp_err_t core_update_err = applyCoreRegisterUpdateIfPending();
        if (core_update_err != ESP_OK)
        {
            hardware_errors_++;
            return core_update_err;
        }
        if (!core_update_was_pending)
        {
            const esp_err_t dispatch_err = dispatchRollingWorkIfDue();
            if (dispatch_err != ESP_OK)
            {
                hardware_errors_++;
                return dispatch_err;
            }
        }
    }

    if (dequeueBufferedResult(result))
    {
        return ESP_OK;
    }

    // The caller waits here (AsicCommandQueue's main wait point) and the chip has no result
    // interrupt: sleep out the poll period rather than return at once and spin.
    vTaskDelay(pdMS_TO_TICKS(getResultPollPeriodMs()));
    return ESP_ERR_TIMEOUT;
}

esp_err_t A3197Driver::flushWork()
{
    clearWorkContexts();
    clearBufferedResults();
    resetRollingDispatch();
    if (uart_bus_ != nullptr)
    {
        (void)uart_bus_->flushInput();
    }
    return ESP_OK;
}

// ===================================================================
// Monitoring
// ===================================================================

AsicStatus A3197Driver::getStatus() const
{
    return status_;
}

uint64_t A3197Driver::getHashrate() const
{
    if (!running_)
    {
        return 0U;
    }
    return estimated_hashrate_hps_;
}

esp_err_t A3197Driver::getStatistics(AsicStats *stats) const
{
    if (stats == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    std::memset(stats, 0, sizeof(AsicStats));
    stats->hashrate = getHashrate();
    stats->total_hashes = total_hashes_;
    stats->valid_nonces = valid_nonces_;
    stats->hardware_errors = hardware_errors_;
    if (start_time_ms_ != 0U)
    {
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        if (now_ms > start_time_ms_)
        {
            stats->uptime_sec = static_cast<uint32_t>((now_ms - start_time_ms_) / 1000ULL);
        }
    }
    float temp_sum = 0.0f;
    uint8_t temp_count = 0U;
    for (uint8_t i = 0U; i < detected_chip_count_ && i < A3197Proto::MAX_CHIPS; i++)
    {
        const float temp_c = chip_temp_cache_[i];
        if (temp_c > -200.0f && temp_c < 200.0f)
        {
            temp_sum += temp_c;
            temp_count++;
        }
    }
    stats->avg_chip_temp = (temp_count > 0U) ? (temp_sum / static_cast<float>(temp_count)) : -273.0f;
    return ESP_OK;
}

float A3197Driver::getChipTemperature(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || chip_index >= A3197Proto::MAX_CHIPS)
    {
        return -273.0f;
    }

    // stop() clears the cache, so a stopped driver reports "no reading" rather
    // than replaying its last hot sample. That matters because on boards with
    // no hardware thermal sensor this is the only ASIC-zone source, and a
    // frozen value gives the fan PID a constant error it can never correct,
    // pinning the fan at maximum.
    //
    // Sensors refresh one chip per SENSOR_REFRESH_INTERVAL_MS, so any single
    // chip is legitimately up to (chip_count * interval) old. Only call the
    // cache stale after three full sweeps with no refresh at all, which means
    // the telemetry path itself has wedged rather than merely lagging.
    if (last_sensor_refresh_ms_ != 0U)
    {
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        const uint64_t max_age_ms = 3ULL * static_cast<uint64_t>(detected_chip_count_) *
                                    static_cast<uint64_t>(SENSOR_REFRESH_INTERVAL_MS);
        if ((now_ms - last_sensor_refresh_ms_) > max_age_ms)
        {
            return -273.0f;
        }
    }

    return chip_temp_cache_[chip_index];
}

float A3197Driver::getChipVoltage(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || chip_index >= A3197Proto::MAX_CHIPS)
    {
        return -1.0f;
    }
    return chip_voltage_cache_[chip_index];
}

uint8_t A3197Driver::getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                                       uint8_t max_lanes) const
{
    if (groups_per_lane == nullptr || chip_index >= detected_chip_count_ ||
        chip_index >= A3197Proto::MAX_CHIPS || status_ == AsicStatus::UNINITIALIZED)
    {
        return 0U;
    }
    const uint8_t lanes = (max_lanes < A3197Proto::PLL_LANES) ? max_lanes : A3197Proto::PLL_LANES;
    uint32_t groups = 0U;
    for (uint8_t lane = 0U; lane < lanes; lane++)
    {
        groups_per_lane[lane] = chip_lane_counts_[chip_index][lane];
        groups += chip_lane_counts_[chip_index][lane];
    }
    return (groups == 0U) ? 0U : lanes; // all zero: no window has closed yet
}

float A3197Driver::getChipQuality(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || chip_index >= A3197Proto::MAX_CHIPS ||
        status_ == AsicStatus::UNINITIALIZED)
    {
        return -1.0f;
    }

    if (hasStoppedHashing())
    {
        return -1.0f; // a failed chip says nothing about the rail: the tunes must not move by it
    }

    // An unset or discarded entry is already -1.0f, so the range check below is
    // what rejects "never measured" -- no separate sentinel needed.
    const float quality = chip_quality_cache_[chip_index];
    if (std::isnan(quality) || quality < 0.0f || quality > 1.0f)
    {
        return -1.0f;
    }

    // Quality only refreshes when this chip's spdlog window closes, so age it out
    // rather than replaying an old sample forever. Same shape as
    // getChipTemperature(): three full per-chip windows with no update means the
    // telemetry path has wedged, not merely lagged.
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const uint64_t max_age_ms = 3ULL * static_cast<uint64_t>(getChipCount()) *
                                static_cast<uint64_t>(spdlogWindowMs());
    if (now_ms > chip_quality_update_ms_[chip_index] &&
        (now_ms - chip_quality_update_ms_[chip_index]) > max_age_ms)
    {
        return -1.0f;
    }
    return quality;
}

uint8_t A3197Driver::getChipCount() const
{
    return (detected_chip_count_ > 0U) ? detected_chip_count_ : config_.chip_count;
}

uint8_t A3197Driver::getDeclaredChipCount() const
{
    return config_.chip_count;
}

// ===================================================================
// Identification / policy
// ===================================================================

const char *A3197Driver::getChipModel() const
{
    return "A3197";
}

const char *A3197Driver::getDriverVersion() const
{
    return DRIVER_VERSION;
}

const char *A3197Driver::getHardwareRevision() const
{
    return HARDWARE_REV;
}

esp_err_t A3197Driver::setDifficultyMask(uint32_t difficulty)
{
    uint32_t effective_difficulty = difficulty;
    if (effective_difficulty == 0U)
    {
        effective_difficulty = A3197_AVALON_DEFAULT_HIT_DIFFICULTY;
    }
    if (effective_difficulty > A3197_AVALON_MAX_HIT_DIFFICULTY)
    {
        effective_difficulty = A3197_AVALON_MAX_HIT_DIFFICULTY;
    }
    effective_difficulty = floorPowerOfTwoLocal(effective_difficulty);
    if (effective_difficulty == 0U)
    {
        effective_difficulty = A3197_AVALON_DEFAULT_HIT_DIFFICULTY;
    }

    if (status_ == AsicStatus::UNINITIALIZED || status_ == AsicStatus::INITIALIZING)
    {
        ticket_difficulty_ = effective_difficulty;
        return ESP_OK;
    }

    if (ticket_difficulty_ == effective_difficulty)
    {
        return ESP_OK;
    }

    ticket_difficulty_ = effective_difficulty;
    if (params_.core_mask_difficulty != 0U)
    {
        return ESP_OK; // the core mask is fixed; TARGET carries the pool's share target
    }

    const uint32_t encoded_mask = encodeNonceMaskFromDifficulty(ticket_difficulty_);
    uint32_t mask_bits = 24U;
    uint32_t difficulty_tmp = ticket_difficulty_;
    while (difficulty_tmp > 1U)
    {
        difficulty_tmp >>= 1U;
        mask_bits++;
    }
    ESP_LOGI(TAG,
             "Setting Avalon nonce mask: bits=%lu encoded=0x%02lx requested=%lu effective=%lu",
             static_cast<unsigned long>(mask_bits), static_cast<unsigned long>(encoded_mask),
             static_cast<unsigned long>(difficulty),
             static_cast<unsigned long>(ticket_difficulty_));
    const esp_err_t mask_err = configureNonceMask(CHIP_BROADCAST, encoded_mask);
    if (mask_err == ESP_OK)
    {
        // Counts already accumulated under the old mask cannot be scaled by the new difficulty.
        discardSpdlogWindows();
    }
    return mask_err;
}

esp_err_t A3197Driver::setVersionMask(uint32_t mask)
{
    version_mask_ = mask;
    if (has_last_work_version_ && status_ != AsicStatus::UNINITIALIZED &&
        status_ != AsicStatus::INITIALIZING)
    {
        prepareVersionLanes(last_work_version_);
        return writeVersionLanesIfChanged();
    }
    return ESP_OK;
}

PowerSequence A3197Driver::getPowerSequence() const
{
    return PowerSequence::VR_BEFORE_INIT;
}

bool A3197Driver::requiresPeriodicMaintenanceReset() const
{
    return config_.periodic_reset_required;
}

uint32_t A3197Driver::getPeriodicMaintenanceIntervalMs() const
{
    return config_.periodic_reset_required ? config_.periodic_reset_interval_ms : 0U;
}

bool A3197Driver::allowsNoWorkHashGate() const
{
    return config_.no_work_hash_gate;
}

uint64_t A3197Driver::getNominalHashrate() const
{
    // SmartSpeed spreads the core groups over the four PLLs (f + 20 MHz per lane), so each
    // chip's nominal is what its groups run at; a chip without a PLLCNT1 reading counts at f.
    const uint64_t cores_per_group =
        static_cast<uint64_t>(config_.small_core_count) / static_cast<uint64_t>(A3197Proto::CORE_GROUPS);
    uint64_t core_mhz = 0U;
    const uint8_t chips = getChipCount();
    for (uint8_t chip = 0U; chip < chips && chip < A3197Proto::MAX_CHIPS; chip++)
    {
        uint64_t chip_core_mhz = 0U;
        for (uint8_t lane = 0U; lane < A3197Proto::PLL_LANES; lane++)
        {
            chip_core_mhz += static_cast<uint64_t>(chip_lane_counts_[chip][lane]) * cores_per_group *
                             (static_cast<uint64_t>(current_frequency_mhz_) +
                              (static_cast<uint64_t>(PLL_LANE_INTERVAL_MHZ) * lane));
        }
        core_mhz += (chip_core_mhz != 0U) ? chip_core_mhz
                                          : (static_cast<uint64_t>(config_.small_core_count) *
                                             static_cast<uint64_t>(current_frequency_mhz_));
    }
    return core_mhz * 1000000ULL;
}

bool A3197Driver::wantsHostWorkQueue() const
{
    return false;
}

bool A3197Driver::wantsFlushOnJobChange() const
{
    return false;
}

bool A3197Driver::wantsPeriodicVersionMaskRefresh() const
{
    return false;
}

bool A3197Driver::supportsHitDifficultyAutotune() const
{
    return false;
}

bool A3197Driver::wantsHostWorkRotation() const
{
    return false;
}

uint32_t A3197Driver::getResultPollPeriodMs() const
{
    // At a 1 ms poll a FIFO read rarely holds more than one nonce (of up to MAX_NONCES_PER_READ);
    // Canaan's Nano3s firmware scans the same FIFO every 30 ms (canaan_sdk_for_linux
    // apps/miner/hal/board/board_nano3s.h, SCAN_CADENCE_MS).
    return kResultPollPeriodMs;
}

void A3197Driver::logDiagnostics()
{
    // Periodic core-state snapshot, on the coordinator's diagnostics cadence rather than in the 1
    // ms result poll. Cheap (a few dozen register reads) and only every ten minutes, but it is the
    // only record of how the cores are actually clocked. DEBUG: a healthy chip prints hundreds of
    // lines a day.
    if (status_ != AsicStatus::MINING || !running_ || next_core_dump_ms_ == 0U)
    {
        return;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (now_ms >= next_core_dump_ms_)
    {
        logCoreStateDiagnostics("periodic");
        next_core_dump_ms_ = now_ms + 600000ULL;
    }
}

esp_err_t A3197Driver::selfTest()
{
    uint32_t chip_sig = 0U;
    esp_err_t err = readRegister(0U, CHIP_SIGNATURE, &chip_sig);
    if (err != ESP_OK)
    {
        return err;
    }
    return (chip_sig == ASIC_SIGNATURE) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t A3197Driver::reset()
{
    assertReset();
    vTaskDelay(pdMS_TO_TICKS(RESET_PULSE_MS));
    deassertReset();
    enterConfigMode();
    vTaskDelay(pdMS_TO_TICKS(RESET_SETTLE_MS));
    nonce_updates_enabled_ = false;
    poll_chip_index_ = 0U;
    sensor_refresh_chip_index_ = 0U;
    spdlog_scan_chip_index_ = 0U;
    last_sensor_refresh_ms_ = 0U;
    last_spdlog_refresh_ms_ = 0U;
    estimated_hashrate_hps_ = 0U;
    for (uint8_t i = 0U; i < A3197Proto::MAX_CHIPS; i++)
    {
        pvt_sel_cache_[i] = 0U;
        pvt_mode_cache_[i] = 0U;
        chip_temp_cache_[i] = -273.0f;
        chip_voltage_cache_[i] = -1.0f;
    }
    clearSpdlogState();
    if (uart_bus_ != nullptr)
    {
        (void)uart_bus_->flushInput();
    }
    return ESP_OK;
}

// ===================================================================
// UART protocol
// ===================================================================

esp_err_t A3197Driver::sendFrame(uint16_t chip_id, uint32_t reg_addr, uint8_t mode,
                                 const uint32_t *data, uint32_t word_count)
{
    if (word_count > 0U && data == nullptr && mode != MODE_READ)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (word_count > 0xFFU)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t frame[1400] = {};
    size_t frame_len = 10U;
    for (uint8_t i = 0U; i < 5U; i++)
    {
        frame[i] = 0x5AU;
    }

    if (mode == MODE_INIT)
    {
        frame[5] = 0xFFU;
        frame[6] = 0xFFU;
        frame[7] = 0xFFU;
        frame[8] = 0xFFU;
    }
    else
    {
        frame[5] = static_cast<uint8_t>(chip_id & 0xFFU);
        frame[6] = static_cast<uint8_t>(((reg_addr & 0x3CU) << 2U) | ((mode & 0x3U) << 2U) |
                                        ((chip_id >> 8U) & 0x03U));
        frame[7] = static_cast<uint8_t>((reg_addr >> 6U) & 0xFFU);
        frame[8] = static_cast<uint8_t>(word_count & 0xFFU);
    }
    frame[9] = crc8Reverse(&frame[5], 4U);

    // A read asks for word_count words in the command alone, as Canaan's reference does
    // (canaan_sdk_for_linux apps/miner/hal/asic/a3197s/uart_pro.c, uart_write_fifo(..., NULL, len,
    // UART_READ_MODE): header and command, 10 bytes). Zero words after it made every 1 ms nonce
    // poll 130 bytes on the wire.
    for (uint32_t i = 0U; (mode != MODE_READ) && (i < word_count); i++)
    {
        writeLe32(&frame[frame_len], data[i]);
        frame[frame_len + 4U] = crc8Reverse(&frame[frame_len], 4U);
        frame_len += 5U;
    }

    if (mode == MODE_INIT && word_count > 0U)
    {
        esp_err_t err = sendBytes(frame, 10U);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
        return sendBytes(&frame[10], frame_len - 10U);
    }

    return sendBytes(frame, frame_len);
}

esp_err_t A3197Driver::readFrame(uint16_t expected_chip_id, uint32_t expected_reg_addr, uint32_t *data,
                                 uint32_t *word_count, bool allow_short_len,
                                 bool allow_init_response, uint32_t timeout_ms)
{
    if (data == nullptr || word_count == nullptr || *word_count == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t rx_buf[512] = {};
    size_t rx_len = 0U;
    // Bytes the next frame needs in rx_buf: its header until one decodes, then the whole frame.
    // uart_read_bytes() returns only once it has every byte asked for, so asking for more than
    // the reply holds waited out the whole timeout on every read.
    size_t need = 10U;
    const uint64_t deadline_ms =
        static_cast<uint64_t>(esp_timer_get_time() / 1000) + static_cast<uint64_t>(timeout_ms);

    while (static_cast<uint64_t>(esp_timer_get_time() / 1000) <= deadline_ms)
    {
        fillRx(rx_buf, &rx_len, need, deadline_ms);
        need = 10U;

        while (rx_len >= 10U)
        {
            const size_t hdr_idx = findFramePreamble(rx_buf, rx_len);
            if (hdr_idx == SIZE_MAX)
            {
                if (rx_len > 4U)
                {
                    // Keep the last 4 bytes: they may start a preamble.
                    dropRxBytes(rx_buf, &rx_len, rx_len - 4U);
                }
                break;
            }
            if (hdr_idx > 0U)
            {
                dropRxBytes(rx_buf, &rx_len, hdr_idx);
            }
            if (rx_len < 10U)
            {
                break;
            }

            const uint8_t *cmd = &rx_buf[5];
            if (crc8Reverse(cmd, 4U) != cmd[4])
            {
                dropRxBytes(rx_buf, &rx_len, 1U);
                continue;
            }

            const A3197FrameHeader hdr = decodeFrameHeader(cmd);
            const size_t frame_len = 10U + (static_cast<size_t>(hdr.words) * 5U);
            if (frame_len > sizeof(rx_buf))
            {
                // Longer than any reply this driver asks for: a false header, resync past it.
                dropRxBytes(rx_buf, &rx_len, 1U);
                continue;
            }
            if (rx_len < frame_len)
            {
                need = frame_len;
                break;
            }

            if (!framePayloadCrcOk(rx_buf, hdr.words))
            {
                dropRxBytes(rx_buf, &rx_len, 1U);
                continue;
            }

            if (!frameIsWanted(hdr, expected_chip_id, expected_reg_addr, allow_init_response))
            {
                dropRxBytes(rx_buf, &rx_len, frame_len);
                continue;
            }

            if (!allow_short_len && hdr.words != *word_count)
            {
                return ESP_ERR_INVALID_RESPONSE;
            }

            const uint32_t copy_words = std::min<uint32_t>(*word_count, hdr.words);
            size_t off = 10U;
            for (uint32_t i = 0U; i < copy_words; i++)
            {
                data[i] = readLe32(&rx_buf[off]);
                off += 5U;
            }
            *word_count = hdr.words;
            return ESP_OK;
        }
    }

    return ESP_ERR_TIMEOUT;
}

void A3197Driver::fillRx(uint8_t *rx_buf, size_t *rx_len, size_t want, uint64_t deadline_ms)
{
    uint32_t wait_ms = 1U;
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (deadline_ms > now_ms)
    {
        wait_ms = static_cast<uint32_t>(deadline_ms - now_ms);
        if (wait_ms == 0U)
        {
            wait_ms = 1U;
        }
    }

    if (*rx_len < want)
    {
        int got = receiveBytes(rx_buf + *rx_len, want - *rx_len, wait_ms);
        if (got > 0)
        {
            *rx_len += static_cast<size_t>(got);
        }
    }
}

void A3197Driver::dropRxBytes(uint8_t *rx_buf, size_t *rx_len, size_t count)
{
    std::memmove(rx_buf, &rx_buf[count], *rx_len - count);
    *rx_len -= count;
}

size_t A3197Driver::findFramePreamble(const uint8_t *rx_buf, size_t rx_len)
{
    for (size_t i = 0U; i + 4U < rx_len; i++)
    {
        if (rx_buf[i] == 0x5AU && rx_buf[i + 1U] == 0x5AU && rx_buf[i + 2U] == 0x5AU &&
            rx_buf[i + 3U] == 0x5AU && rx_buf[i + 4U] == 0x5AU)
        {
            return i;
        }
    }
    return SIZE_MAX;
}

A3197Driver::A3197FrameHeader A3197Driver::decodeFrameHeader(const uint8_t *cmd)
{
    A3197FrameHeader hdr = {};
    hdr.init_response = (cmd[0] == 0xFFU) && (cmd[1] == 0xFFU) && (cmd[2] == 0xFFU) && (cmd[3] == 0xFFU);
    hdr.mode = static_cast<uint8_t>((cmd[1] >> 2U) & 0x03U);
    hdr.words = hdr.init_response ? 1U : static_cast<uint32_t>(cmd[3]);
    hdr.chip_id = static_cast<uint16_t>(cmd[0]) | (static_cast<uint16_t>(cmd[1] & 0x03U) << 8U);
    hdr.reg_addr = (static_cast<uint32_t>(cmd[2]) << 6U) | ((cmd[1] & 0xF0U) >> 2U);
    return hdr;
}

bool A3197Driver::framePayloadCrcOk(const uint8_t *frame, uint32_t words)
{
    size_t off = 10U;
    for (uint32_t i = 0U; i < words; i++)
    {
        if (crc8Reverse(&frame[off], 4U) != frame[off + 4U])
        {
            return false;
        }
        off += 5U;
    }
    return true;
}

bool A3197Driver::frameIsWanted(const A3197FrameHeader &hdr, uint16_t expected_chip_id,
                                uint32_t expected_reg_addr, bool allow_init_response)
{
    if (hdr.init_response)
    {
        return allow_init_response;
    }
    const bool chip_match = (expected_chip_id == CHIP_BROADCAST) || (expected_chip_id == hdr.chip_id);
    const bool reg_match = (expected_reg_addr == UINT32_MAX) || (expected_reg_addr == hdr.reg_addr);
    return chip_match && reg_match && (hdr.mode == MODE_READ);
}

esp_err_t A3197Driver::sendChipLast(uint8_t value)
{
    uint8_t frame[10] = {0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0, 0, 0, 0, 0};
    frame[5] = static_cast<uint8_t>(CHIP_BROADCAST & 0xFFU);
    frame[6] = static_cast<uint8_t>(0x0CU | ((CHIP_BROADCAST >> 8U) & 0x03U));
    frame[7] = static_cast<uint8_t>(value << 7U);
    frame[8] = 0U;
    frame[9] = crc8Reverse(&frame[5], 4U);
    return sendBytes(frame, sizeof(frame));
}

esp_err_t A3197Driver::sendBaudCommand(uint16_t chip_id, uint32_t baud)
{
    if (baud == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t divisor = REF_CLOCK_HZ / baud;
    if ((REF_CLOCK_HZ % baud) != 0U)
    {
        divisor++;
    }
    if (divisor > 0xFFU)
    {
        divisor = 0xFFU;
    }

    uint8_t frame[10] = {0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0, 0, 0, 0, 0};
    frame[5] = static_cast<uint8_t>(chip_id & 0xFFU);
    frame[6] = static_cast<uint8_t>((MODE_BAUD << 2U) | ((chip_id >> 8U) & 0x03U));
    frame[7] = static_cast<uint8_t>(divisor & 0xFFU);
    frame[8] = 0U;
    frame[9] = crc8Reverse(&frame[5], 4U);
    return sendBytes(frame, sizeof(frame));
}

esp_err_t A3197Driver::writeRegister(uint16_t chip_id, uint32_t reg_addr, uint32_t value)
{
    return sendFrame(chip_id, reg_addr, MODE_WRITE, &value, 1U);
}

esp_err_t A3197Driver::readRegister(uint16_t chip_id, uint32_t reg_addr, uint32_t *value)
{
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sendFrame(chip_id, reg_addr, MODE_READ, nullptr, 1U);
    if (err != ESP_OK)
    {
        return err;
    }

    uint32_t words[1] = {0U};
    uint32_t count = 1U;
    err = readFrame(chip_id, reg_addr, words, &count, false, false, 100U);
    if (err != ESP_OK)
    {
        return err;
    }
    *value = words[0];
    return ESP_OK;
}

esp_err_t A3197Driver::writeFifo(uint16_t chip_id, uint32_t reg_addr, const uint32_t *data,
                                 uint32_t word_count, uint8_t mode)
{
    return sendFrame(chip_id, reg_addr, mode, data, word_count);
}

esp_err_t A3197Driver::readFifo(uint16_t chip_id, uint32_t reg_addr, uint32_t *data,
                                uint32_t *word_count, bool allow_short_len, uint32_t timeout_ms)
{
    if (data == nullptr || word_count == nullptr || *word_count == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = sendFrame(chip_id, reg_addr, MODE_READ, nullptr, *word_count);
    if (err != ESP_OK)
    {
        return err;
    }
    return readFrame(chip_id, reg_addr, data, word_count, allow_short_len, false, timeout_ms);
}

// ===================================================================
// Init/config helpers
// ===================================================================

esp_err_t A3197Driver::initResetPin()
{
    if (config_.reset_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    return reset_pin_.configureAndSet(config_.reset_pin, 1U);
}

esp_err_t A3197Driver::preparePinsBeforePower()
{
    return initModePin();
}

esp_err_t A3197Driver::initModePin()
{
    if (config_.mode_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    // Avalon reference flow keeps CONFIG mode asserted before enum/config writes.
    const esp_err_t err = mode_pin_.configureAndSet(config_.mode_pin, 1U);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(MODE_SETTLE_MS));
    return ESP_OK;
}

esp_err_t A3197Driver::setUartBaud(uint32_t baud)
{
    if (uart_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = sendBaudCommand(CHIP_BROADCAST, baud);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(30U));
    err = uart_bus_->setBaudRate(baud);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(30U));
    return ESP_OK;
}

esp_err_t A3197Driver::enumerateChips()
{
    if (uart_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    static constexpr uint8_t kEnumAttempts = 30U;
    esp_err_t last_err = ESP_ERR_NOT_FOUND;
    uint32_t last_word = 0U;
    detected_chip_count_ = 0U;

    enterConfigMode();
    vTaskDelay(pdMS_TO_TICKS(MODE_SETTLE_MS));

    for (uint8_t attempt = 1U; attempt <= kEnumAttempts; attempt++)
    {
        pulseConfigMode();
        (void)uart_bus_->flushInput();

        esp_err_t err = writeRegister(CHIP_BROADCAST, UART_CFG1, DEFAULT_UART_CFG1);
        if (err != ESP_OK)
        {
            last_err = err;
            ESP_LOGW(TAG, "Enum attempt %u/%u: UART_CFG1 write failed: %s",
                     static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                     esp_err_to_name(err));
            continue;
        }

        err = sendChipLast(0U);
        if (err != ESP_OK)
        {
            last_err = err;
            ESP_LOGW(TAG, "Enum attempt %u/%u: CHIPLAST write failed: %s",
                     static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                     esp_err_to_name(err));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
        (void)uart_bus_->flushInput();

        const uint32_t init_word = 0U;
        err = sendFrame(CHIP_BROADCAST, VERSION0, MODE_INIT, &init_word, 1U);
        if (err != ESP_OK)
        {
            last_err = err;
            ESP_LOGW(TAG, "Enum attempt %u/%u: INIT frame send failed: %s",
                     static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                     esp_err_to_name(err));
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(ENUM_DELAY_MS));

        uint32_t words[1] = {0U};
        uint32_t count = 1U;
        err = readFrame(CHIP_BROADCAST, UINT32_MAX, words, &count, true, true, 250U);
        if (err != ESP_OK)
        {
            last_err = err;
            ESP_LOGW(TAG, "Enum attempt %u/%u: response read failed: %s",
                     static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                     esp_err_to_name(err));
            continue;
        }

        last_word = words[0];
        detected_chip_count_ = static_cast<uint8_t>(words[0] & 0xFFU);
        if (detected_chip_count_ > A3197Proto::MAX_CHIPS)
        {
            detected_chip_count_ = A3197Proto::MAX_CHIPS;
        }
        if (detected_chip_count_ > 0U)
        {
            ESP_LOGI(TAG, "Detected %u A3197 chip(s) on attempt %u/%u (raw=0x%08lx)",
                     static_cast<unsigned int>(detected_chip_count_),
                     static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                     static_cast<unsigned long>(words[0]));
            return ESP_OK;
        }

        last_err = ESP_ERR_NOT_FOUND;
        ESP_LOGW(TAG, "Enum attempt %u/%u returned zero chip count (raw=0x%08lx)",
                 static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEnumAttempts),
                 static_cast<unsigned long>(words[0]));
    }

    ESP_LOGE(TAG, "A3197 enumeration failed after %u attempts (last_err=%s, last_raw=0x%08lx)",
             static_cast<unsigned int>(kEnumAttempts), esp_err_to_name(last_err),
             static_cast<unsigned long>(last_word));
    return last_err;
}

esp_err_t A3197Driver::configureDefaults()
{
    static constexpr RegisterWrite kInitRegisters[] = {
        {0x3C10U, 0x00000000U},
        {0x3C14U, 0x3F333333U},
        {0x3C18U, 0x01F33333U},
        {CFG, DEFAULT_CFG},
        {0x0210U, 0x00000000U},
        {ROLLTIME, DEFAULT_ROLLTIME},
        {CG_EN, DEFAULT_CG_EN},
        {SPDSYC_CFG, DEFAULT_SPDSYC_CFG},
        {0x0220U, 0x04C08198U},
        {0x022CU, 0x80000100U},
        {0x0234U, 0x0000000EU},
        {SS_CTRL, DEFAULT_SS_CTRL},
        {PLLTABLE, DEFAULT_PLLTABLE},
        {0x0438U, 0xFFFF0001U},
        {0x0448U, 0x00000000U},
        {0x0450U, 0xFFF80020U},
        {0x0490U, 0x00000000U},
        {0x0498U, 0x0001FFFFU},
        {0x04B0U, 0x0001FFFFU},
        {0x04B4U, 0x04000000U},
        {0x04C0U, 0x0001FFFFU},
        {0x04C4U, 0x00040000U},
        {0x04CCU, 0x00000190U},
        {0x04E0U, 0xFFFFFFFFU},
        {0x04E4U, 0xFFFFFFFFU},
        {0x04E8U, 0xFFFFFFFFU},
        {0x04ECU, 0xFFFFFFFFU},
        {0x04F0U, 0x07FFFFFFU},
        {PLL_COM_CFG, DEFAULT_PLL_COM_CFG},
        {0x3034U, 0x00000000U},
        {0x3038U, 0x00000000U},
        {PLL0L1, DEFAULT_PLL0L1},
        {PLL1L1, DEFAULT_PLL1L1},
        {PLL2L1, DEFAULT_PLL2L1},
        {PLL3L1, DEFAULT_PLL3L1},
        {MUX, DEFAULT_MUX},
        {DIVCNT_CTRL, DEFAULT_DIVCNT_CTRL},
    };

    // After the board tuning below: report-interrupt off, drop check and nonce count on,
    // and the target window wide open until the first job programs it.
    static constexpr RegisterWrite kPostTuningRegisters[] = {
        {RI_WEN, 1U},
        {RI_ENABLE, 0U},
        {RI_WEN, 0U},
        {CHKDROP, 1U},
        {NONCE_CNT, 1U},
        {TARGET_LOW, 0xFFFFFFFFU},
        {TARGET_HIGH, 0xFFFFFFFFU},
    };

    esp_err_t err = writeRegisterTable(kInitRegisters, sizeof(kInitRegisters) / sizeof(kInitRegisters[0]));
    if (err != ESP_OK)
    {
        return err;
    }

    // Not part of the constexpr tables: the hash-counting window and the speed-search
    // thresholds are board-configurable.
    const RegisterWrite tuning_registers[] = {
        {SPDLOG_TIMER, spdlogTimerRunValue()},
        {SPDTH0, params_.ss_th0},
        {SPDTH1, params_.ss_th1},
        {SPDTH2, params_.ss_th2},
        {SPDTH3, params_.ss_th3},
        {SPDTH4, params_.ss_th4},
    };
    err = writeRegisterTable(tuning_registers, sizeof(tuning_registers) / sizeof(tuning_registers[0]));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegisterTable(kPostTuningRegisters,
                             sizeof(kPostTuningRegisters) / sizeof(kPostTuningRegisters[0]));
    if (err != ESP_OK)
    {
        return err;
    }
    // The write caches must describe the chip as it is now. After a rail cycle
    // the target and VERSION0..7 are back at their power-on values; stale caches
    // made the next job skip those writes and left the chip at ~1/8 of its rate.
    target_low_ = 0xFFFFFFFFU;
    target_high_ = 0xFFFFFFFFU;
    std::memset(programmed_version_lanes_, 0xFF, sizeof(programmed_version_lanes_));
    err = writeRegister(CHIP_BROADCAST, SPDLOG_RESET, 1U);
    if (err != ESP_OK)
    {
        return err;
    }

    const uint64_t spdlog_seed_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    for (uint8_t i = 0U; i < detected_chip_count_ && i < A3197Proto::MAX_CHIPS; i++)
    {
        spdlog_timer_start_ms_[i] = spdlog_seed_ms;
    }

    err = configureNonceMask(CHIP_BROADCAST, encodeNonceMaskFromDifficulty(coreMaskDifficulty()));
    if (err != ESP_OK)
    {
        return err;
    }

    // Diagnostic only, never fatal. A failed read is reported as such, not as a "signature
    // mismatch: 0x00000000", which would look like the wrong chip.
    uint32_t chip_sig = 0U;
    const esp_err_t sig_err = readRegister(0U, CHIP_SIGNATURE, &chip_sig);
    if (sig_err != ESP_OK)
    {
        ESP_LOGW(TAG, "A3197 signature read failed: %s", esp_err_to_name(sig_err));
    }
    else if (chip_sig != ASIC_SIGNATURE)
    {
        ESP_LOGW(TAG, "A3197 signature mismatch: 0x%08lx", static_cast<unsigned long>(chip_sig));
    }
    return ESP_OK;
}

esp_err_t A3197Driver::writeRegisterTable(const RegisterWrite *table, size_t count)
{
    for (size_t i = 0U; i < count; i++)
    {
        const esp_err_t write_err = writeRegister(CHIP_BROADCAST, table[i].reg_addr, table[i].value);
        if (write_err != ESP_OK)
        {
            return write_err;
        }
    }
    return ESP_OK;
}

uint32_t A3197Driver::coreMaskDifficulty() const
{
    if (params_.core_mask_difficulty == 0U)
    {
        return ticket_difficulty_;
    }
    const uint32_t fixed = floorPowerOfTwoLocal(params_.core_mask_difficulty);
    return (fixed > A3197_AVALON_MAX_HIT_DIFFICULTY) ? A3197_AVALON_MAX_HIT_DIFFICULTY : fixed;
}

esp_err_t A3197Driver::configureNonceMask(uint16_t chip_id, uint32_t encoded_mask)
{
    esp_err_t err = writeRegister(chip_id, MX2_CFG, 0x000075FFU);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_WR, 0x0000011FU);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_CFG, 0x000081FFU);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_WR, encoded_mask);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_CFG, 0x000090FFU);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_WR, 0xFF001001U);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, MX2_CFG, 0x000075FFU);
    if (err != ESP_OK)
    {
        return err;
    }
    return writeRegister(chip_id, MX2_WR, 0x0000001FU);
}

esp_err_t A3197Driver::applyCoreRegisterUpdateIfPending()
{
    if (!core_register_update_pending_)
    {
        return ESP_OK;
    }

    esp_err_t err = writeRegister(CHIP_BROADCAST, CORE_REG_UPDATE, 1U);
    if (err != ESP_OK)
    {
        return err;
    }

    err = configureNonceMask(CHIP_BROADCAST, encodeNonceMaskFromDifficulty(coreMaskDifficulty()));
    if (err == ESP_OK)
    {
        core_register_update_pending_ = false;
    }
    return err;
}

esp_err_t A3197Driver::applyTargetFromWork(const MiningWork *work)
{
    if (work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t lo = static_cast<uint32_t>(work->target[11U]) |
                        (static_cast<uint32_t>(work->target[10U]) << 8U) |
                        (static_cast<uint32_t>(work->target[9U]) << 16U) |
                        (static_cast<uint32_t>(work->target[8U]) << 24U);
    const uint32_t hi = static_cast<uint32_t>(work->target[7U]) |
                        (static_cast<uint32_t>(work->target[6U]) << 8U) |
                        (static_cast<uint32_t>(work->target[5U]) << 16U) |
                        (static_cast<uint32_t>(work->target[4U]) << 24U);
    if (lo == target_low_ && hi == target_high_)
    {
        return ESP_OK;
    }

    esp_err_t err = writeRegister(CHIP_BROADCAST, TARGET_LOW, lo);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(CHIP_BROADCAST, TARGET_HIGH, hi);
    if (err != ESP_OK)
    {
        return err;
    }

    target_low_ = lo;
    target_high_ = hi;
    return ESP_OK;
}

esp_err_t A3197Driver::readAndCacheTemperatures()
{
    return refreshSensorTelemetryIfDue();
}

esp_err_t A3197Driver::refreshSensorTelemetryIfDue()
{
    if (!running_ || detected_chip_count_ == 0U)
    {
        return ESP_OK;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (last_sensor_refresh_ms_ != 0U &&
        (now_ms - last_sensor_refresh_ms_) < static_cast<uint64_t>(SENSOR_REFRESH_INTERVAL_MS))
    {
        return ESP_OK;
    }

    const uint8_t chip = static_cast<uint8_t>(sensor_refresh_chip_index_ % detected_chip_count_);
    uint16_t raw12 = 0U;
    esp_err_t err = readPvtRaw(static_cast<uint16_t>(chip), false, &raw12);
    if (err == ESP_OK)
    {
        chip_temp_cache_[chip] = decodePvtTemperatureC(raw12);
    }

    err = readPvtRaw(static_cast<uint16_t>(chip), true, &raw12);
    if (err == ESP_OK)
    {
        const float voltage_v = decodePvtVoltageV(raw12);
        if (voltage_v >= 0.0f)
        {
            chip_voltage_cache_[chip] = voltage_v;
        }
    }

    sensor_refresh_chip_index_ =
        static_cast<uint8_t>((sensor_refresh_chip_index_ + 1U) % detected_chip_count_);
    last_sensor_refresh_ms_ = now_ms;
    return ESP_OK;
}

esp_err_t A3197Driver::refreshHashrateFromSpdlogIfDue()
{
    if (!running_ || detected_chip_count_ == 0U)
    {
        return ESP_OK;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (last_spdlog_refresh_ms_ != 0U &&
        (now_ms - last_spdlog_refresh_ms_) < static_cast<uint64_t>(SPDLOG_REFRESH_INTERVAL_MS))
    {
        return ESP_OK;
    }
    // readRegister blocks for up to its own frame timeout, so back off after a failure rather
    // than spending that timeout out of every poll of the mining loop.
    if (spdlog_backoff_until_ms_ != 0U && now_ms < spdlog_backoff_until_ms_)
    {
        return ESP_OK;
    }

    updateStoppedHashing(now_ms);
    const uint8_t chip = static_cast<uint8_t>(spdlog_scan_chip_index_ % detected_chip_count_);
    uint32_t passcnt = 0U;
    uint32_t failcnt = 0U;
    uint32_t timer = 0U;
    uint64_t measured_window_ms = 0U;
    bool timer_window_completed = false;
    esp_err_t err = readRegister(static_cast<uint16_t>(chip), SPDLOG_TIMER, &timer);
    if (err != ESP_OK)
    {
        noteSpdlogMiss(chip);
        if (spdlog_miss_count_[chip] >= spdlogMissResetThreshold())
        {
            // A chip that no longer answers has no rate: its last one would stand for ever.
            clearSpdlogChip(chip);
            publishSpdlogHashrate();
        }
        spdlog_backoff_until_ms_ = now_ms + static_cast<uint64_t>(kSpdlogReadBackoffMs);
        spdlog_scan_chip_index_ = static_cast<uint8_t>((chip + 1U) % detected_chip_count_);
        last_spdlog_refresh_ms_ = now_ms;
        return err;
    }

    if (timer == spdlogTimerValidValue())
    {
        timer_window_completed = true;
        if (spdlog_timer_start_ms_[chip] != 0U && now_ms > spdlog_timer_start_ms_[chip])
        {
            measured_window_ms = now_ms - spdlog_timer_start_ms_[chip];
        }

        closeSpdlogWindow(chip, now_ms, &passcnt, &failcnt);
        checkSpdlogWindowLength(measured_window_ms, now_ms);
    }
    else
    {
        serviceOpenSpdlogWindow(chip, timer, now_ms);
    }

    spdlog_backoff_until_ms_ = 0U;

    const bool hashrate_updated =
        timer_window_completed && (chip == (detected_chip_count_ - 1U));
    publishSpdlogHashrateIfLastChip(chip, timer_window_completed);

    if (hashrate_updated && ((now_ms - last_spdlog_debug_log_ms_) >= 5000U))
    {
        last_spdlog_debug_log_ms_ = now_ms;
        ESP_LOGD(TAG,
                 "spdlog chip=%u timer=0x%08lx pass=%lu fail=%lu(ema %lu tot %lu) miss=%u "
                 "window=%llu ms "
                 "hashrate=%llu H/s",
                 static_cast<unsigned int>(chip), static_cast<unsigned long>(timer),
                 static_cast<unsigned long>(passcnt), static_cast<unsigned long>(failcnt),
                 static_cast<unsigned long>(spdlog_fail_ema_q8_[chip] >> kSpdlogPassFracBits),
                 static_cast<unsigned long>(spdlog_fail_total_),
                 static_cast<unsigned int>(spdlog_miss_count_[chip]),
                 static_cast<unsigned long long>(measured_window_ms),
                 static_cast<unsigned long long>(estimated_hashrate_hps_));
    }

    spdlog_scan_chip_index_ = static_cast<uint8_t>((chip + 1U) % detected_chip_count_);
    last_spdlog_refresh_ms_ = now_ms;
    return ESP_OK;
}

void A3197Driver::noteSpdlogMiss(uint8_t chip)
{
    if (spdlog_miss_count_[chip] < UINT16_MAX)
    {
        spdlog_miss_count_[chip]++;
    }
}

void A3197Driver::closeSpdlogWindow(uint8_t chip, uint64_t now_ms, uint32_t *passcnt,
                                    uint32_t *failcnt)
{
    esp_err_t err = readRegister(static_cast<uint16_t>(chip), SPDLOG_PASSCNT, passcnt);
    if (err == ESP_OK)
    {
        spdlog_miss_count_[chip] = 0U;
        err = readRegister(static_cast<uint16_t>(chip), SPDLOG_FAILCNT, failcnt);
        if (err == ESP_OK)
        {
            // SPDLOG_FAILCNT counts on-die hashes that missed the chip's own
            // self-check. That is a quality signal, not a transport fault, and
            // folding it into hardware_errors_ made that counter meaningless:
            // it mixed per-window hash failures with frame errors and dropped
            // results, and grew without bound. It is kept separately and
            // surfaces as chip quality (fail/(pass+fail)) plus the log below.
            if (*failcnt > (UINT32_MAX - spdlog_fail_total_))
            {
                spdlog_fail_total_ = UINT32_MAX;
            }
            else
            {
                spdlog_fail_total_ += *failcnt;
            }
            updateSpdlogChipRateFromPassCount(chip, *passcnt, *failcnt);
            if (*passcnt != 0U) // a chip can go on hashing with every hash wrong
            {
                last_hash_ms_[chip] = now_ms;
            }
        }
        else
        {
            noteSpdlogMiss(chip);
        }
    }
    else
    {
        noteSpdlogMiss(chip);
    }

    uint32_t pll_count = 0U;
    if (readRegister(static_cast<uint16_t>(chip), PLLCNT1, &pll_count) == ESP_OK)
    {
        for (uint8_t lane = 0U; lane < A3197Proto::PLL_LANES; lane++)
        {
            chip_lane_counts_[chip][lane] = static_cast<uint8_t>((pll_count >> (8U * lane)) & 0xFFU);
        }
    }
    if ((params_.core_mask_difficulty != 0U) &&
        ((now_ms - core_refresh_ms_[chip]) >= CORE_REFRESH_INTERVAL_MS))
    {
        core_refresh_ms_[chip] = now_ms;
        (void)configureNonceMask(static_cast<uint16_t>(chip),
                                 encodeNonceMaskFromDifficulty(coreMaskDifficulty()));
    }

    (void)writeRegister(static_cast<uint16_t>(chip), SPDLOG_TIMER, spdlogTimerRunValue());
    spdlog_timer_start_ms_[chip] = now_ms;
}

void A3197Driver::checkSpdlogWindowLength(uint64_t measured_window_ms, uint64_t now_ms)
{
    // The window length is a hardware assumption (SPDLOG_TIMER[15:0] LSB = 2^20/24 MHz);
    // keep checking it against the wall clock so a wrong prescaler model cannot silently
    // mis-scale the reported hashrate.
    const uint64_t expected_window_ms = static_cast<uint64_t>(spdlogWindowMs());
    // Expiry is only noticed on this chip's next visit, so measured can exceed the true
    // window by one round-robin period. That inflates the upper bound only -- a measurement
    // below the window is always real, and is the direction that mis-scales hashrate.
    const uint64_t detect_latency_ms = static_cast<uint64_t>(SPDLOG_REFRESH_INTERVAL_MS) *
                                       static_cast<uint64_t>(detected_chip_count_);
    if (measured_window_ms != 0U && expected_window_ms != 0U &&
        ((measured_window_ms < (expected_window_ms / 2U)) ||
         (measured_window_ms > ((expected_window_ms * 4U) + detect_latency_ms))) &&
        ((now_ms - last_spdlog_window_warn_ms_) >= 30000U))
    {
        last_spdlog_window_warn_ms_ = now_ms;
        ESP_LOGW(TAG, "spdlog window mismatch: measured=%llu ms expected=%llu ms (lsb=%lu)",
                 static_cast<unsigned long long>(measured_window_ms),
                 static_cast<unsigned long long>(expected_window_ms),
                 static_cast<unsigned long>(spdlog_window_lsb_));
    }
}

void A3197Driver::serviceOpenSpdlogWindow(uint8_t chip, uint32_t timer, uint64_t now_ms)
{
    if (timer == spdlogTimerRunValue())
    {
        // Timer reads back correctly but is not expiring. Restart it rather than letting it
        // accumulate indefinitely -- there is no wall-clock path to normalise it against.
        // Include one round-robin period: with many chips a healthy window can legitimately
        // sit unread for longer than the window itself.
        const uint64_t stuck_limit_ms =
            (static_cast<uint64_t>(spdlogWindowMs()) *
             static_cast<uint64_t>(kSpdlogStuckWindowMultiplier)) +
            (static_cast<uint64_t>(SPDLOG_REFRESH_INTERVAL_MS) *
             static_cast<uint64_t>(detected_chip_count_));
        if (spdlog_timer_start_ms_[chip] != 0U && stuck_limit_ms != 0U &&
            (now_ms - spdlog_timer_start_ms_[chip]) > stuck_limit_ms)
        {
            resetSpdlogChipState(chip, now_ms);
        }
    }
    else
    {
        noteSpdlogMiss(chip);
    }

    if (spdlog_miss_count_[chip] >= spdlogMissResetThreshold())
    {
        resetSpdlogChipState(chip, now_ms);
    }
}

esp_err_t A3197Driver::readPvtRaw(uint16_t chip_id, bool voltage_mode, uint16_t *raw12)
{
    if (raw12 == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (chip_id >= A3197Proto::MAX_CHIPS)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t mode = voltage_mode ? 0U : 1U;
    const uint8_t sel = voltage_mode ? 2U : 0U;

    uint32_t tvsenw = DEFAULT_TVSENW | (static_cast<uint32_t>(pvt_sel_cache_[chip_id]) << 3U) |
                      static_cast<uint32_t>(pvt_mode_cache_[chip_id]);
    esp_err_t err = writeRegister(chip_id, TVSENW, tvsenw);
    if (err != ESP_OK)
    {
        return err;
    }

    pvt_mode_cache_[chip_id] = mode;
    pvt_sel_cache_[chip_id] = sel;
    tvsenw = DEFAULT_TVSENW | (static_cast<uint32_t>(sel) << 3U) | static_cast<uint32_t>(mode);
    err = writeRegister(chip_id, TVSENW, tvsenw);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, TVSENW, tvsenw | 0x00000002U);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(chip_id, TVSENW, tvsenw | 0x00000006U);
    if (err != ESP_OK)
    {
        return err;
    }

    // Poll the ready bit, as Canaan does: one tick can end almost at once, and a single read
    // then finds the conversion unfinished.
    static constexpr uint8_t kPvtReadyPolls = 5U;
    uint32_t raw_word = 0U;
    for (uint8_t poll = 0U; (poll < kPvtReadyPolls) && ((raw_word & 0x01000000U) == 0U); poll++)
    {
        vTaskDelay(pdMS_TO_TICKS(1U));
        err = readRegister(chip_id, TVSENR, &raw_word);
        if (err != ESP_OK)
        {
            return err;
        }
    }
    if ((raw_word & 0x01000000U) == 0U)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (voltage_mode)
    {
        *raw12 = static_cast<uint16_t>((raw_word >> 12U) & 0x0FFFU);
    }
    else
    {
        *raw12 = static_cast<uint16_t>(raw_word & 0x0FFFU);
    }
    return ESP_OK;
}

float A3197Driver::decodePvtTemperatureC(uint16_t raw12)
{
    const double raw = static_cast<double>(raw12);
    const double temp_c = (2.28746e-10 * std::pow(raw, 4.0)) + (-2.84236e-6 * std::pow(raw, 3.0)) +
                          (1.31753e-2 * std::pow(raw, 2.0)) + (-26.70380 * raw) + 19725.61;
    if (temp_c < -50.0 || temp_c > 200.0)
    {
        return -273.0f;
    }
    return static_cast<float>(temp_c);
}

float A3197Driver::decodePvtVoltageV(uint16_t raw12)
{
    if (raw12 < 14U)
    {
        return -1.0f;
    }
    const double mv = ((static_cast<double>(raw12) * 1000.0) + 19144.2) / 3434.4847;
    return static_cast<float>(mv / 1000.0);
}

esp_err_t A3197Driver::softResetProtocol()
{
    esp_err_t err = writeRegister(CHIP_BROADCAST, UART_CFG3, DEFAULT_UART_CFG3);
    if (err != ESP_OK)
    {
        return err;
    }
    if (uart_bus_ != nullptr)
    {
        (void)uart_bus_->flushInput();
    }
    (void)writeRegister(CHIP_BROADCAST, NONCE_UPDATE, 0x80000000U);
    (void)writeRegister(CHIP_BROADCAST, CFG, DEFAULT_CFG);
    nonce_updates_enabled_ = false;
    pll_runtime_update_done_ = false;
    core_register_update_pending_ = false;
    spdlog_scan_chip_index_ = 0U;
    last_spdlog_refresh_ms_ = 0U;
    estimated_hashrate_hps_ = 0U;
    clearSpdlogState();
    hardware_errors_++;
    return ESP_OK;
}

esp_err_t A3197Driver::configurePll(uint32_t freq_mhz)
{
    const uint32_t lane0_mhz = freq_mhz;
    const uint32_t lane1_mhz = freq_mhz + PLL_LANE_INTERVAL_MHZ;
    const uint32_t lane2_mhz = lane1_mhz + PLL_LANE_INTERVAL_MHZ;
    const uint32_t lane3_mhz = lane2_mhz + PLL_LANE_INTERVAL_MHZ;
    const uint32_t pll0_value = lookupPllRegister(lane0_mhz);
    const uint32_t pll1_value = lookupPllRegister(lane1_mhz);
    const uint32_t pll2_value = lookupPllRegister(lane2_mhz);
    const uint32_t pll3_value = lookupPllRegister(lane3_mhz);
    const uint32_t bootstrap_reg_value = lookupPllRegister(100U) & 0xF7FFFFFEU;
    const uint32_t latch_mux_mode = static_cast<uint32_t>(calcA3197MuxDivMode(lane1_mhz));
    const uint32_t work_mux_mode = static_cast<uint32_t>(calcA3197MuxDivMode(lane0_mhz));
    const bool runtime_phase = nonce_updates_enabled_;
    uint32_t pll_count = 0U;

    esp_err_t err = ESP_OK;
    if (!runtime_phase)
    {
        err = writeRegister(CHIP_BROADCAST, PLL0L1, bootstrap_reg_value);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    }

    err = writeRegister(CHIP_BROADCAST, SS_CTRL, PLL_PREP_SS_CTRL);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(CHIP_BROADCAST, SPDSYC_CFG, DEFAULT_SPDSYC_CFG);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5U));

    err = readRegister(0U, PLLCNT1, &pll_count);
    if (err == ESP_OK)
    {
        if (pll_count != 0x00000098U)
        {
            ESP_LOGW(TAG, "A3197 PLL count before lane update: 0x%08lx",
                     static_cast<unsigned long>(pll_count));
        }
    }
    else
    {
        ESP_LOGW(TAG, "A3197 PLL count read before lane update failed: %s", esp_err_to_name(err));
    }

    err = writeRegister(CHIP_BROADCAST, PLL1L1, pll1_value);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(CHIP_BROADCAST, PLL2L1, pll2_value);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(CHIP_BROADCAST, PLL3L1, pll3_value);
    if (err != ESP_OK)
    {
        return err;
    }

    const uint32_t rolltime = (lane3_mhz > 0U) ? (TOAST_TIMEOUT_CONST / lane3_mhz) : DEFAULT_ROLLTIME;
    err = writeRegister(CHIP_BROADCAST, ROLLTIME, rolltime);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(1U));

    if (runtime_phase)
    {
        err = writeRegister(CHIP_BROADCAST, SS_CTRL, PLL_LATCH_SS_CTRL);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(CHIP_BROADCAST, SPDSYC_CFG, DEFAULT_SPDSYC_CFG);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(5U));

        err = readRegister(0U, PLLCNT1, &pll_count);
        if (err == ESP_OK)
        {
            if (pll_count != 0x00009800U)
            {
                ESP_LOGW(TAG, "A3197 PLL count after latch: 0x%08lx",
                         static_cast<unsigned long>(pll_count));
            }
        }
        else
        {
            ESP_LOGW(TAG, "A3197 PLL count read after latch failed: %s", esp_err_to_name(err));
        }

        err = writeRegister(CHIP_BROADCAST, MUX, (latch_mux_mode << 21U) | 0x100C001FU);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(CHIP_BROADCAST, PLL0L1, pll0_value);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));

        err = writeRegister(CHIP_BROADCAST, MUX, (work_mux_mode << 21U) | 0x100C000FU);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
    }

    err = writeRegister(CHIP_BROADCAST, SS_CTRL, params_.ss_ctrl);
    if (err != ESP_OK)
    {
        return err;
    }
    err = writeRegister(CHIP_BROADCAST, SPDSYC_CFG, DEFAULT_SPDSYC_CFG);
    if (err != ESP_OK)
    {
        return err;
    }

    current_frequency_mhz_ = freq_mhz;
    if (runtime_phase)
    {
        pll_runtime_update_done_ = true;
        core_register_update_pending_ = true;
    }
    return ESP_OK;
}

uint32_t A3197Driver::lookupPllRegister(uint32_t freq_mhz) const
{
    return calcA3197PllRegisterFromMhz(freq_mhz);
}

void A3197Driver::prepareVersionLanes(uint32_t base_version)
{
    if (version_mask_ == 0U)
    {
        for (uint8_t i = 0U; i < VERSION_LANES; i++)
        {
            active_version_lanes_[i] = bswap32(base_version);
        }
        return;
    }

    uint32_t lane_masks[VERSION_LANES] = {};
    uint8_t lane_count = 0U;

    // Match Avalon reference lane order:
    //  lane0 = 0
    //  lane1 = full mask
    //  lane2.. = single-bit masks from bit 15..28 present in mask
    lane_masks[lane_count] = 0U;
    lane_count++;

    if (lane_count < VERSION_LANES)
    {
        lane_masks[lane_count] = version_mask_;
        lane_count++;
    }

    for (uint8_t bit = 15U; bit <= 28U; bit++)
    {
        const uint32_t bit_mask = (1UL << bit);
        if ((version_mask_ & bit_mask) == 0U)
        {
            continue;
        }
        if (lane_count >= VERSION_LANES)
        {
            break;
        }
        lane_masks[lane_count] = bit_mask;
        lane_count++;
    }

    for (uint8_t i = 0U; i < VERSION_LANES; i++)
    {
        const uint32_t lane_bits = (i < lane_count) ? (lane_masks[i] & version_mask_) : 0U;
        active_version_lanes_[i] = bswap32((base_version & ~version_mask_) | lane_bits);
    }
}

esp_err_t A3197Driver::writeVersionLanesIfChanged()
{
    for (uint8_t i = 0U; i < VERSION_LANES; i++)
    {
        if (programmed_version_lanes_[i] == active_version_lanes_[i])
        {
            continue;
        }
        const uint32_t reg_addr = VERSION0 + (static_cast<uint32_t>(i) * 4U);
        esp_err_t err = writeRegister(CHIP_BROADCAST, reg_addr, active_version_lanes_[i]);
        if (err != ESP_OK)
        {
            return err;
        }
        programmed_version_lanes_[i] = active_version_lanes_[i];
    }
    return ESP_OK;
}

void A3197Driver::clearWorkContexts()
{
    for (uint8_t i = 0U; i < kContextSlots; i++)
    {
        work_contexts_[i].valid = false;
        work_contexts_[i].job_id = 0U;
        work_contexts_[i].nonce2_token = 0U;
        work_contexts_[i].ntime = 0U;
        work_contexts_[i].job_id_str[0] = '\0';
        std::memset(work_contexts_[i].extranonce2, 0, sizeof(work_contexts_[i].extranonce2));
        work_contexts_[i].extranonce2_len = 0U;
        std::memset(work_contexts_[i].header80, 0, sizeof(work_contexts_[i].header80));
    }
    next_work_context_slot_ = 0U;
}

void A3197Driver::clearBufferedResults()
{
    std::memset(buffered_results_, 0, sizeof(buffered_results_));
    buffered_head_ = 0U;
    buffered_count_ = 0U;
}

void A3197Driver::storeWorkContext(const MiningWork *work, uint32_t nonce2_token, const uint8_t merkle_root[32])
{
    if (work == nullptr)
    {
        return;
    }

    WorkContext &ctx = work_contexts_[next_work_context_slot_];
    ctx.valid = true;
    ctx.job_id = work->job_id;
    ctx.nonce2_token = nonce2_token;
    ctx.ntime = work->ntime;

    std::strncpy(ctx.job_id_str, work->job_id_str, sizeof(ctx.job_id_str) - 1U);
    ctx.job_id_str[sizeof(ctx.job_id_str) - 1U] = '\0';

    uint8_t en2_len = work->extranonce2_len;
    if (en2_len > sizeof(ctx.extranonce2))
    {
        en2_len = sizeof(ctx.extranonce2);
    }
    std::memcpy(ctx.extranonce2, work->extranonce2, en2_len);
    if (en2_len < sizeof(ctx.extranonce2))
    {
        std::memset(&ctx.extranonce2[en2_len], 0, sizeof(ctx.extranonce2) - en2_len);
    }
    ctx.extranonce2_len = en2_len;
    if (!buildDispatchHeader80(work, merkle_root, ctx.header80))
    {
        std::memset(ctx.header80, 0, sizeof(ctx.header80));
    }

    next_work_context_slot_ = static_cast<uint8_t>((next_work_context_slot_ + 1U) % kContextSlots);
}

bool A3197Driver::lookupWorkContext(uint32_t job_id, uint32_t nonce2_token, WorkContext *ctx) const
{
    if (ctx == nullptr)
    {
        return false;
    }

    // Exact match only. Ambiguous fallback can map results to stale jobs.
    for (uint8_t i = 0U; i < kContextSlots; i++)
    {
        if (work_contexts_[i].valid && work_contexts_[i].job_id == job_id &&
            (work_contexts_[i].nonce2_token == nonce2_token ||
             work_contexts_[i].nonce2_token == bswap32(nonce2_token)))
        {
            *ctx = work_contexts_[i];
            return true;
        }
    }

    return false;
}

bool A3197Driver::lookupWorkContextByNonce2(uint32_t nonce2_token, WorkContext *ctx) const
{
    if (ctx == nullptr)
    {
        return false;
    }

    // Some firmware revisions keep the echoed job tag constant while nonce2
    // continues to advance. Walk newest-to-oldest and recover by nonce2 token.
    for (uint8_t off = 0U; off < kContextSlots; off++)
    {
        const uint8_t idx = static_cast<uint8_t>((next_work_context_slot_ + kContextSlots - 1U - off) %
                                                 kContextSlots);
        if (work_contexts_[idx].valid &&
            (work_contexts_[idx].nonce2_token == nonce2_token ||
             work_contexts_[idx].nonce2_token == bswap32(nonce2_token)))
        {
            *ctx = work_contexts_[idx];
            return true;
        }
    }

    return false;
}

bool A3197Driver::enqueueBufferedResult(const MiningResult &result)
{
    if (buffered_count_ >= kBufferedResults)
    {
        return false;
    }

    const uint8_t index = static_cast<uint8_t>((buffered_head_ + buffered_count_) % kBufferedResults);
    buffered_results_[index] = result;
    buffered_count_++;
    return true;
}

bool A3197Driver::dequeueBufferedResult(MiningResult *result)
{
    if (result == nullptr || buffered_count_ == 0U)
    {
        return false;
    }

    *result = buffered_results_[buffered_head_];
    buffered_head_ = static_cast<uint8_t>((buffered_head_ + 1U) % kBufferedResults);
    buffered_count_--;
    return true;
}

esp_err_t A3197Driver::dispatchWorkPacketForAllChips(const A3197WorkPacket *packet)
{
    if (packet == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (detected_chip_count_ == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }

    std::array<uint32_t, sizeof(A3197WorkPacket) / sizeof(uint32_t)> packet_words = {};
    A3197WorkPacket packet_local = *packet;
    for (uint8_t chip = 0U; chip < detected_chip_count_; chip++)
    {
        if (packet->note[2] == 0U)
        {
            packet_local.note[2] = bswap32(static_cast<uint32_t>(chip));
        }
        std::memcpy(packet_words.data(), &packet_local, sizeof(packet_local));
        esp_err_t err = writeFifo(static_cast<uint16_t>(chip), WORK_FIFO, packet_words.data(),
                                  static_cast<uint32_t>(packet_words.size()), MODE_WRITE);
        if (err != ESP_OK)
        {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t A3197Driver::dispatchRollingWorkIfDue()
{
    if (!has_rolling_work_template_)
    {
        return ESP_OK;
    }
    if (detected_chip_count_ == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (last_work_dispatch_ms_ != 0U &&
        (now_ms - last_work_dispatch_ms_) < static_cast<uint64_t>(WORK_DISPATCH_INTERVAL_MS))
    {
        return ESP_OK;
    }

    MiningWork dispatch_work = rolling_work_template_;
    const uint32_t nonce2_token = rolling_next_nonce2_token_;
    /* Only work this driver rebuilds takes the token as its extranonce2. Other work (a
     * coinbase too large for the rebuild context, such as OCEAN's) is mined on the merkle
     * root the pool client built from its own extranonce2, which must therefore stay; the
     * token then only tags the results. */
    if (dispatch_work.rebuild_context_valid)
    {
        applyNonce2TokenToWork(&dispatch_work, nonce2_token);
    }

    // One merkle resolve serves the packet and the stored context (each rebuilt it, every 16 ms).
    uint8_t merkle_root[32] = {};
    A3197WorkPacket packet = {};
    bool built = resolveWorkMerkleRoot(&dispatch_work, merkle_root);
    if (built)
    {
        built = buildWorkPacket(&dispatch_work, nonce2_token, merkle_root, &packet);
    }
    if (!built)
    {
        has_rolling_work_template_ = false;
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = dispatchWorkPacketForAllChips(&packet);
    if (err != ESP_OK)
    {
        return err;
    }

    storeWorkContext(&dispatch_work, nonce2_token, merkle_root);
    rolling_next_nonce2_token_ = nonce2_token + 1U;
    rolled_job_valid_ = true;
    rolled_job_id_ = dispatch_work.job_id;
    rolled_job_next_token_ = rolling_next_nonce2_token_;
    last_work_dispatch_ms_ = now_ms;

    if (!nonce_updates_enabled_)
    {
        err = writeRegister(CHIP_BROADCAST, NONCE_UPDATE, 0x80000000U);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(CHIP_BROADCAST, NONCE_UPDATE, 0x80000000U);
        if (err != ESP_OK)
        {
            return err;
        }
        nonce_updates_enabled_ = true;
        enterWorkMode();
        if (!pll_runtime_update_done_)
        {
            err = configurePll(current_frequency_mhz_);
            if (err != ESP_OK)
            {
                return err;
            }
        }
    }

    if (!rolling_work_template_.rebuild_context_valid)
    {
        has_rolling_work_template_ = false;
    }

    return ESP_OK;
}

esp_err_t A3197Driver::pollChipForNonces(uint16_t chip_id, MiningResult *first_result,
                                         bool *has_result, uint32_t timeout_ms)
{
    if (first_result == nullptr || has_result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *has_result = false;
    uint32_t nonce_buf[NONCE_FIFO_WORDS] = {};
    uint32_t nonce_num = 0U;
    esp_err_t err = readNonceFifo(chip_id, nonce_buf, &nonce_num, timeout_ms);
    if (err != ESP_OK || nonce_num == 0U)
    {
        return err;
    }

    const uint32_t raw_nonce2_word = nonce_buf[0];
    const uint32_t raw_job_id_word = nonce_buf[1];
    const uint32_t nonce2_token = bswap32(raw_nonce2_word);
    const uint32_t decoded_job_id = bswap32(raw_job_id_word);
    const uint32_t raw_chip_note = bswap32(nonce_buf[2]);
    // Reference parser (big/asic/a3197/toast.c) reads nonce entries from
    // &nonce_buf[4], i.e. byte offset 16 from the start of FIFO payload words.
    const uint32_t payload_base_offset = 16U;

    for (uint32_t i = 0U; i < nonce_num; i++)
    {
        const uint32_t nonce_offset = payload_base_offset + (i * 10U);
        MiningResult result = {};
        const uint32_t ntime_offset = decodeNonceEntry(nonce_buf, nonce_offset, raw_chip_note, &result);
        applyWorkContext(decoded_job_id, nonce2_token, raw_job_id_word, raw_nonce2_word, ntime_offset,
                         &result);

        // Do not drop ASIC hits in the driver based on host-side diff1 replay.
        // Reference flow forwards nonce results to upper layer and performs
        // validation/submission there.
        deliverNonceResult(result, first_result, has_result);
    }

    return ESP_OK;
}

esp_err_t A3197Driver::readNonceFifo(uint16_t chip_id, uint32_t *nonce_buf, uint32_t *nonce_num,
                                     uint32_t timeout_ms)
{
    *nonce_num = 0U;
    uint32_t fifo_words = NONCE_FIFO_WORDS;
    esp_err_t err =
        readFifo(chip_id, NONCEBUF_FIFO, nonce_buf, &fifo_words, true, (timeout_ms == 0U) ? 1U : timeout_ms);
    if (err != ESP_OK)
    {
        if (err != ESP_ERR_TIMEOUT)
        {
            (void)softResetProtocol();
        }
        return err;
    }

    if (fifo_words < 7U)
    {
        if (fifo_words == 4U)
        {
            return ESP_OK;
        }
        hardware_errors_++;
        (void)softResetProtocol();
        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint32_t payload_bytes = (fifo_words * 4U) - 16U;
    uint32_t count = payload_bytes / 10U;
    if (count > MAX_NONCES_PER_READ)
    {
        count = MAX_NONCES_PER_READ;
    }
    *nonce_num = count;
    return ESP_OK;
}

uint32_t A3197Driver::decodeNonceEntry(const uint32_t *nonce_buf, uint32_t nonce_offset,
                                       uint32_t raw_chip_note, MiningResult *result) const
{
    result->nonce_entry_valid = true;
    for (uint32_t j = 0U; j < 10U; j++)
    {
        result->nonce_entry_raw[j] = readPackedByte(nonce_buf, nonce_offset + j);
    }
    // Reference Avalon flow byte-swaps nonce before forwarding it above
    // the UART layer (see big/mmu/mmu.c read_result()).
    result->nonce = bswap32(readPackedLe32(nonce_buf, nonce_offset));
    const uint32_t ntime_offset = static_cast<uint32_t>(readPackedByte(nonce_buf, nonce_offset + 8U));

    // The version the chip hashed, as written to VERSIONn (byte-swapped). Taken from the record
    // rather than the current lanes, which may have changed since the nonce was found.
    const uint32_t version_word = bswap32(readPackedLe32(nonce_buf, nonce_offset + 4U));

    result->chip_id = static_cast<uint16_t>(raw_chip_note & 0x03FFU);
    if (version_mask_ != 0U)
    {
        const uint32_t shift = static_cast<uint32_t>(__builtin_ctz(version_mask_));
        result->version_bits = static_cast<uint16_t>((version_word & version_mask_) >> shift);
    }
    else
    {
        result->version_bits = 0U;
    }
    result->difficulty = (ticket_difficulty_ >= 1U) ? ticket_difficulty_ : 1U;
    result->timestamp_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    return ntime_offset;
}

void A3197Driver::applyWorkContext(uint32_t decoded_job_id, uint32_t nonce2_token,
                                   uint32_t raw_job_id_word, uint32_t raw_nonce2_word,
                                   uint32_t ntime_offset, MiningResult *result)
{
    WorkContext ctx = {};
    bool has_ctx = lookupWorkContext(decoded_job_id, nonce2_token, &ctx);
    if (!has_ctx)
    {
        // Compatibility path for any pre-existing byte-order mismatch.
        has_ctx = lookupWorkContext(raw_job_id_word, raw_nonce2_word, &ctx);
    }
    if (!has_ctx)
    {
        // Last-resort recovery only. Known-good primarily carries job_id
        // through the nonce record and checks job slots before retrying.
        // lookupWorkContextByNonce2 matches both byte orders of the token.
        has_ctx = lookupWorkContextByNonce2(nonce2_token, &ctx);
    }

    if (has_ctx)
    {
        result->job_id = ctx.job_id;
        result->ntime = static_cast<uint32_t>(ctx.ntime + ntime_offset);
        std::strncpy(result->job_id_str, ctx.job_id_str, sizeof(result->job_id_str) - 1U);
        result->job_id_str[sizeof(result->job_id_str) - 1U] = '\0';
        std::memcpy(result->extranonce2, ctx.extranonce2, sizeof(result->extranonce2));
        result->extranonce2_len = ctx.extranonce2_len;
        result->dispatch_header_valid = true;
        std::memcpy(result->dispatch_header80, ctx.header80, sizeof(result->dispatch_header80));
    }
    else
    {
        result->job_id = decoded_job_id;
        result->ntime = ntime_offset;
        result->job_id_str[0] = '\0';
        std::memset(result->extranonce2, 0, sizeof(result->extranonce2));
        result->extranonce2_len = 0U;
        result->dispatch_header_valid = false;
        std::memset(result->dispatch_header80, 0, sizeof(result->dispatch_header80));
    }
}

void A3197Driver::deliverNonceResult(const MiningResult &result, MiningResult *first_result,
                                     bool *has_result)
{
    valid_nonces_++;

    if (result.difficulty > 0U &&
        result.difficulty <= static_cast<uint32_t>(UINT64_MAX / kHashesPerDifficulty))
    {
        total_hashes_ += (static_cast<uint64_t>(result.difficulty) * kHashesPerDifficulty);
    }

    if (!(*has_result))
    {
        *first_result = result;
        *has_result = true;
    }
    else
    {
        if (!enqueueBufferedResult(result))
        {
            hardware_errors_++;
        }
    }
}

// ===================================================================
// UART/GPIO helpers
// ===================================================================

esp_err_t A3197Driver::sendBytes(const uint8_t *data, size_t len)
{
    if (uart_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == nullptr || len == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return uart_bus_->write(data, len);
}

int A3197Driver::receiveBytes(uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (uart_bus_ == nullptr)
    {
        return -1;
    }
    if (data == nullptr || len == 0U)
    {
        return -1;
    }
    return uart_bus_->read(data, len, timeout_ms);
}

void A3197Driver::assertReset()
{
    if (config_.reset_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.reset_pin, 0);
    }
}

void A3197Driver::deassertReset()
{
    if (config_.reset_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.reset_pin, 1);
    }
}

void A3197Driver::enterConfigMode()
{
    if (config_.mode_pin == GPIO_NUM_NC)
    {
        return;
    }
    gpio_set_level(config_.mode_pin, CONFIG_MODE_LEVEL_HIGH ? 1 : 0);
}

void A3197Driver::enterWorkMode()
{
    if (config_.mode_pin == GPIO_NUM_NC)
    {
        return;
    }
    gpio_set_level(config_.mode_pin, CONFIG_MODE_LEVEL_HIGH ? 0 : 1);
}

void A3197Driver::pulseConfigMode()
{
    if (config_.mode_pin == GPIO_NUM_NC)
    {
        return;
    }
    enterWorkMode();
    vTaskDelay(pdMS_TO_TICKS(MODE_PULSE_MS));
    enterConfigMode();
    vTaskDelay(pdMS_TO_TICKS(MODE_PULSE_MS));
}

} // namespace PMAsic

// ===================================================================
// Auto-registration with AsicRegistry
// ===================================================================

#include "asic/asic_registry.h"

static struct A3197Registrar
{
    A3197Registrar()
    {
        PMAsic::AsicRegistry::instance().registerDriver(
            "a3197", [](const BoardConfig::AsicConfig &cfg) -> PMAsic::IAsicDriver *
            {
                // Driver-owned board fields; generated per instance name.
                const BoardConfig::A3197Params *params = BoardConfig::findA3197Params(cfg.name);
                if (params == nullptr)
                {
                    ESP_LOGE(TAG, "No A3197 driver params generated for '%s'",
                             (cfg.name != nullptr) ? cfg.name : "(null)");
                    return nullptr;
                }
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMAsic::A3197Driver>, 4U> s_pool;
                for (auto &slot : s_pool)
                {
                    if (!slot.has_value())
                    {
                        slot.emplace(cfg, *params);
                        return &slot.value();
                    }
                }
                return nullptr;
            });
    }
} a3197_registrar;
