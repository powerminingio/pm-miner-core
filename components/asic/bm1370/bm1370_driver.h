// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1370_driver.h
 * @brief BM1370 ASIC Driver for Bitaxe Gamma
 *
 * Driver implementation for the Bitmain BM1370 Bitcoin mining ASIC.
 * Communicates over UART using the BM13xx serial register protocol.
 *
 * BM1370 specifications:
 *   - 80 cores per chip, 16 small cores per core
 *   - Default frequency ~485 MHz
 *   - Default core voltage ~1166 mV (managed by VR component)
 *   - 25 MHz reference clock (CLKI pin)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "asic/bm13xx/bm13xx_driver_base.h"
#include "core/generated/board_config.h"
#include "pm_hal/uart_bus.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <cstddef>
#include <cstdint>

namespace PMAsic
{

// ===== BM1370 Register Map =====

namespace BM1370Reg
{
/// CHIP_ID, PLL_PARAM, TICKET_MASK, FAST_UART_CONFIG, VERSION_MASK
using namespace BM13xxReg;
static constexpr uint8_t HASH_COUNTING = 0x10;
static constexpr uint8_t MISC_CONTROL = 0x18;
static constexpr uint8_t CORE_REGISTER = 0x3C;
static constexpr uint8_t ERROR_COUNT = 0x4C;
static constexpr uint8_t DOMAIN_0_COUNT = 0x88;
static constexpr uint8_t DOMAIN_1_COUNT = 0x89;
static constexpr uint8_t DOMAIN_2_COUNT = 0x8A;
static constexpr uint8_t DOMAIN_3_COUNT = 0x8B;
static constexpr uint8_t TOTAL_COUNT = 0x8C;
static constexpr uint8_t ANALOG_MUX = 0x54;
static constexpr uint8_t IO_DRIVER_STRENGTH = 0x58;
static constexpr uint8_t PLL1_PARAM = 0x60;
static constexpr uint8_t REG_A8 = 0xA8;
static constexpr uint8_t REG_B9 = 0xB9;
static constexpr uint8_t REG_68 = 0x68;
} // namespace BM1370Reg

// ===== BM1370 Protocol Constants =====

namespace BM1370Proto
{
/// Framing, header bits and response length are shared by every BM13xx part.
using namespace BM13xxProto;

// Expected chip ID
static constexpr uint16_t EXPECTED_CHIP_ID = 0x1370;
} // namespace BM1370Proto

// ===== Work packet and response frames (shared BM13xx layout) =====

using BM1370Job = BM13xxJob;
using BM1370AsicResultJob = BM13xxAsicResultJob;
using BM1370AsicResultCmd = BM13xxAsicResultCmd;
using BM1370AsicResult = BM13xxAsicResult;

/**
 * @brief BM1370 ASIC Driver
 *
 * Implements IAsicDriver for the Bitmain BM1370 mining ASIC used in
 * Bitaxe Gamma boards. Communication is via UART using the BM13xx
 * serial register protocol (compatible with BM1366/BM1368 command set).
 *
 * Voltage regulation is handled by the separate VR component;
 * this driver only controls frequency and manages work submission.
 * The protocol and shared state live in BM13xxDriverBase.
 */
#if defined(PM_TEST_ACCESS_PRIVATE)
#define PM_BM1370_PRIVATE public
#else
#define PM_BM1370_PRIVATE private
#endif

class BM1370Driver : public BM13xxDriverBase
{
  public:
    explicit BM1370Driver(const BoardConfig::AsicConfig &config);

    BM1370Driver(const BM1370Driver &) = delete;
    BM1370Driver &operator=(const BM1370Driver &) = delete;
    BM1370Driver(BM1370Driver &&) = delete;
    BM1370Driver &operator=(BM1370Driver &&) = delete;

    // ===== Status & Monitoring =====
    float getChipQuality(uint8_t chip_index) const override;

    // ===== Difficulty & Version Rolling =====
    esp_err_t setDifficultyMask(uint32_t difficulty) override;

    // ===== Diagnostics =====
    void logDiagnostics() override;

  PM_BM1370_PRIVATE:
    // ===== Constants =====
    static constexpr const char *DRIVER_VERSION = "0.2.0";
    static constexpr const char *HARDWARE_REV = "BM1370-AG";
    /// Settle time after the FAST_UART_CONFIG write before the host switches baud.
    static constexpr uint32_t kBaudSettleMs = 10U;

    // ===== Chip hooks =====
    bool isKnownCommandRegister(uint8_t reg_addr) const override;
    /// Broadcast pre-address configuration (REG_A8, MISC_CONTROL, chain inactive).
    esp_err_t sendInitSequence() override;
    /// Count, address (256 / chip count apart) and configure the chips.
    esp_err_t enumerateChips() override;
    /// HASH_COUNTING (0x10) = 0x00001EB5.
    esp_err_t configureAfterPll() override;
    void clearChipCounters() override;
    /// TOTAL_COUNT (0x8C) drives hashrate; ERROR_COUNT (0x4C) with it drives quality.
    void handleRegisterResponse(uint8_t asic_nr, uint8_t reg, uint32_t value,
                                uint64_t now_ms) override;
    void onCounterSampleAccepted(uint8_t asic_nr, uint32_t delta_counter) override;
    void logImplausibleCounterSample(uint8_t asic_nr, uint32_t value, uint32_t prev_val,
                                     uint32_t delta_counter, uint64_t elapsed_ms,
                                     uint64_t chip_hps) const override;

    void updateChipQualityFromPendingDeltas(uint8_t asic_nr);

    // ===== Statistics (BM1370 only) =====
    // The hashrate counter baseline (TOTAL_COUNT, 0x8C) is last_total_count_ in the base.
    uint32_t last_error_count_[kMaxChips];
    bool has_error_baseline_[kMaxChips];
    float chip_quality_[kMaxChips];
    uint32_t pending_total_delta_[kMaxChips];
    bool pending_total_delta_valid_[kMaxChips];
    uint32_t pending_error_delta_[kMaxChips];
    bool pending_error_delta_valid_[kMaxChips];
};

#undef PM_BM1370_PRIVATE

} // namespace PMAsic
