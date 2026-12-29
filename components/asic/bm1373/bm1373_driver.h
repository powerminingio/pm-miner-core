// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1373_driver.h
 * @brief BM1373 ASIC Driver
 *
 * Driver implementation for the Bitmain BM1373 Bitcoin mining ASIC, the
 * successor revision to the BM1370. Communicates over UART using the BM13xx
 * serial register protocol.
 *
 * The wire protocol is identical to the BM1370: same 0x55 0xAA framing, CRC5
 * for command frames and CRC16-CCITT for job frames, same 80-byte job packet,
 * same 11-byte response frames, and the same PLL/ticket-mask/version-mask
 * register encodings. Those encodings are therefore reused from
 * PMAsic::BM1370Algo rather than forked.
 *
 * BM1373 differences from BM1370 (see bm1373_driver.cpp init sequence):
 *   - Silicon reports chip ID 0x1372 (not 0x1373, and not 0x1370)
 *   - Version-rolling mask is primed with the enable bit clear (0x80),
 *     and only enabled (0x90) as the final step of initialization
 *   - MISC_CONTROL is 0xFF00C100 (BM1370 uses 0xF000C100)
 *   - Daisy-chain address interval is a fixed 16, not 256/chip_count
 *   - CORE_REGISTER write 0x80008B00 is dropped (global and per-chip)
 *   - REG_B9 (0x00004480) and CORE_REGISTER 0x80008DEE writes are dropped
 *   - Version-rolling frequency register 0x10 is 0x000015A4 (BM1370: 0x00001EB5)
 *   - Chip counting happens before the REG_A8/MISC_CONTROL/chain-inactive writes
 *
 * Two writes differ from BM1370's in value and are required:
 *   - Fast soft reset REG_A8 is 0xF00701F0, not 0x000701F0
 *   - IO_DRIVER_STRENGTH 0x0001F111 is written to the last chip of each
 *     voltage domain, on top of the 0x00011111 broadcast
 *
 * Do not "simplify" either back to the BM1370 form: the BM1373 then sometimes boots at a fraction
 * of its rate.
 *
 * BM1373 specifications:
 *   - 128 cores per chip, 6912 small cores (128 x 54)
 *   - 25 MHz reference clock (CLKI pin)
 *   - Core voltage managed by the VR component
 *
 * The small-core count belongs in the board YAML (`small_core_count: 6912`, 128 x 54 small cores);
 * it is recorded here so it is available when a board is added.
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

// ===== BM1373 Register Map =====

namespace BM1373Reg
{
/// CHIP_ID, PLL_PARAM, TICKET_MASK, FAST_UART_CONFIG, VERSION_MASK
using namespace BM13xxReg;
/// Version-rolling frequency register. Named HASH_COUNTING in the BM1370
/// driver, but the reference implementations write it via setVrFrequency().
static constexpr uint8_t VERSION_ROLL_FREQ = 0x10;
static constexpr uint8_t MISC_CONTROL = 0x18;
/// Misc control add / CRR disable. Written only when kInitCrrDisable is set.
static constexpr uint8_t MISC_CONTROL_ADD = 0x19;
/// Auto-work configuration. Written only when kInitAutoWorkConfig is set.
static constexpr uint8_t AUTO_WORK_CONFIG = 0xC4;
static constexpr uint8_t CORE_REGISTER = 0x3C;
/// Named ERROR_COUNT in the BM13xx reference headers, but it carries no error information on this
/// silicon: it always equals 0x8C - 0x90. 0x8C is a fixed ~93.6 k/s time base (it ignores core
/// frequency), not work done. Read as an error rate, 0x4C/0x8C moves the wrong way: it *rises* as
/// throughput falls. Never divide it by 0x90: that is a unit mismatch and pins quality at 0.
/// Quality comes from recordNonceOutcome().
static constexpr uint8_t ERROR_COUNT = 0x4C;
/// The other error-register candidates from the BM13xx reference headers carry nothing on BM1373
/// silicon: 0x44 always reads 0, 0x48 is a constant 0x0F200000, and 0x50 sits at 0xFF from the
/// first seconds of mining and is neither read-to-clear nor write-to-clear.
static constexpr uint8_t EXTERNAL_TEMP_SENSOR_READ = 0x44;
static constexpr uint8_t ERROR_FLAG = 0x48;
static constexpr uint8_t NONCE_OVERFLOW_COUNT = 0x50;
static constexpr uint8_t DOMAIN_0_COUNT = 0x88;
static constexpr uint8_t DOMAIN_1_COUNT = 0x89;
static constexpr uint8_t DOMAIN_2_COUNT = 0x8A;
static constexpr uint8_t DOMAIN_3_COUNT = 0x8B;
static constexpr uint8_t TOTAL_COUNT = 0x8C;
/// Nonce counter polled by every reference firmware for hashrate:
/// NerdQAxePlus + bitfortun `REG_NONCE_TOTAL_CNT` (hashrate_monitor_task.cpp),
/// NMAxe `BM1373_REG_POLL_ADDR` (decoded by decode_hcn_response_0x90).
/// All three define 0x8C but never read it. Settled by measurement on Bitcube
/// BM1373 silicon: 0x90 tracks hashing, 0x8C does not (see ERROR_COUNT above).
/// NerdQAxePlus computes hashrate as delta * 2^32 / elapsed from this
/// register, which is byte-for-byte what pollResults() does.
static constexpr uint8_t NONCE_TOTAL_COUNT = 0x90;
static constexpr uint8_t ANALOG_MUX = 0x54;
static constexpr uint8_t IO_DRIVER_STRENGTH = 0x58;
static constexpr uint8_t PLL1_PARAM = 0x60;
static constexpr uint8_t REG_A8 = 0xA8;
static constexpr uint8_t REG_68 = 0x68;
} // namespace BM1373Reg

// ===== BM1373 Protocol Constants =====

namespace BM1373Proto
{
/// Framing, header bits and response length are shared by every BM13xx part.
using namespace BM13xxProto;

/// Expected chip ID. BM1373 silicon self-reports 0x1372, confirmed by both
/// the NerdQAxe+ and NMAxe reference drivers.
static constexpr uint16_t EXPECTED_CHIP_ID = 0x1372;
} // namespace BM1373Proto

// ===== Work packet and response frames (shared BM13xx layout) =====

using BM1373Job = BM13xxJob;
using BM1373AsicResultJob = BM13xxAsicResultJob;
using BM1373AsicResultCmd = BM13xxAsicResultCmd;
using BM1373AsicResult = BM13xxAsicResult;

/**
 * @brief BM1373 ASIC Driver
 *
 * Implements IAsicDriver for the Bitmain BM1373 mining ASIC. Communication is
 * via UART using the BM13xx serial register protocol.
 *
 * Voltage regulation is handled by the separate VR component; this driver only
 * controls frequency and manages work submission. All bus access is serialized
 * externally by AsicCommandQueue, so no internal bus locking is required.
 * The protocol and shared state live in BM13xxDriverBase.
 */
#if defined(PM_TEST_ACCESS_PRIVATE)
#define PM_BM1373_PRIVATE public
#else
#define PM_BM1373_PRIVATE private
#endif

class BM1373Driver : public BM13xxDriverBase
{
  public:
    explicit BM1373Driver(const BoardConfig::AsicConfig &config);

    BM1373Driver(const BM1373Driver &) = delete;
    BM1373Driver &operator=(const BM1373Driver &) = delete;
    BM1373Driver(BM1373Driver &&) = delete;
    BM1373Driver &operator=(BM1373Driver &&) = delete;

    // ===== Status & Monitoring =====
    float getChipQuality(uint8_t chip_index) const override;
    bool getBootDiagnostics(uint8_t chip_index, BootDiagnostics *out) const override;
    esp_err_t setInitVariant(uint32_t mask) override;

    /**
     * @brief Optional init-sequence writes, selected at runtime
     *
     * Init steps the chip accepts and this driver leaves out, and values it accepts instead of
     * the ones used here.
     *
     * Selected by the NVS key "asic_init_mask" so variants can be compared
     * across reboots without reflashing. Zero is the shipped sequence,
     * which is the default and the safe value.
     */
    enum InitMaskBit : uint32_t
    {
        kInitCrrDisable = 0x01U,     ///< write 0x19 = 0
        kInitAutoWorkConfig = 0x02U, ///< write 0xC4 = 0
        kInitClockSelect = 0x04U,    ///< core cmd 0x80008B00 before the others
        kInitClockDelay5A = 0x08U,   ///< core clock delay 0x5A instead of 0x0C
        // 0x10 and 0x20 are retired and must not be reused: a value already stored in NVS must
        // not mean something new. kInitMaskAll masks them off.
        kInitVersionRoll1EB5 = 0x40U, ///< 0x10 = 0x1EB5 instead of 0x15A4
        kInitMaskAll = 0x4FU,
    };
    void recordNonceOutcome(uint8_t chip_index, uint32_t achieved_difficulty) override;

    // ===== Power Sequencing =====
    bool softResetRecoversDegradedState() const override;
    uint32_t getWorkRotationIntervalMs() const override;

    // ===== Difficulty & Version Rolling =====
    esp_err_t setDifficultyMask(uint32_t difficulty) override;

    // ===== Diagnostics =====
    void logDiagnostics() override;

  PM_BM1373_PRIVATE:
    // ===== Constants =====
    static constexpr const char *DRIVER_VERSION = "0.1.0";
    static constexpr const char *HARDWARE_REV = "BM1373";

    /// BM1373 assigns chip addresses at a fixed interval of 16, unlike the
    /// BM1370 which spreads 256/chip_count. Both reference drivers agree.
    static constexpr uint8_t kAddressInterval = 16;
    /// Version-rolling frequency register (0x10) value. BM1370 uses 0x00001EB5.
    static constexpr uint32_t kVersionRollFreqValue = 0x000015A4U;
    /// Register 0x10 is a duty cycle, not a sweep period: duty = min(1, reg / 2672). Below the knee
    /// the chip idles proportionally; above it the value is irrelevant.
    static constexpr uint32_t kVersionRollDutyKnee = 2672U;
    /// Small cores per chip (128 x 54), for board YAML `small_core_count`.
    static constexpr uint16_t kSmallCoreCount = 6912;
    /// Settle time after the FAST_UART_CONFIG write before the host switches
    /// baud. The NMAxe reference uses 500 ms (reduced from 1000 ms); the
    /// BM1370 driver's 10 ms is not known to be sufficient on this silicon.
    static constexpr uint32_t BAUD_SETTLE_MS = 500;

    /// Nonces counted per chip before quality is reported at all. One early
    /// bad nonce must not read as a broken chip, and at diff-tracked ticket
    /// masks a chip reports only a few hundred nonces per minute.
    static constexpr uint32_t QUALITY_MIN_SAMPLES = 16U;
    /// When pass+fail reaches this, both halve. Keeps the ratio responsive to
    /// recent behaviour instead of averaging over the whole session, without
    /// keeping a sample history.
    static constexpr uint32_t QUALITY_DECAY_SAMPLES = 256U;

    // ===== Chip hooks =====
    bool isKnownCommandRegister(uint8_t reg_addr) const override;
    /// Version-mask priming with rolling disabled (0x80), four times.
    esp_err_t sendInitSequence() override;
    /// Count, then REG_A8/MISC_CONTROL/chain inactive, address (interval 16)
    /// and configure the chips.
    esp_err_t enumerateChips() override;
    /// VERSION_ROLL_FREQ (0x10), then enable version rolling (0x90).
    esp_err_t configureAfterPll() override;
    /// CORE_REGISTER readback (readCoreRegisters()).
    void recordBootDiagnostics() override;
    /// PLL_PARAM readback against the programmed value (verifyPllProgramming()).
    void onPllConfigured(float target_freq_mhz) override;
    void clearChipCounters() override;
    /// ticket_filter_difficulty_ back to 1.
    void clearChipResetState() override;
    /// NONCE_TOTAL_COUNT (0x90) drives hashrate; DOMAIN_n_COUNT feeds boot diagnostics.
    void handleRegisterResponse(uint8_t asic_nr, uint8_t reg, uint32_t value,
                                uint64_t now_ms) override;
    void logImplausibleCounterSample(uint8_t asic_nr, uint32_t value, uint32_t prev_val,
                                     uint32_t delta_counter, uint64_t elapsed_ms,
                                     uint64_t chip_hps) const override;

    // ===== Init Sequence =====
    esp_err_t primeVersionMask();

    /// Read PLL_PARAM back from every detected chip and record it against the
    /// value the driver believes it programmed.
    void verifyPllProgramming();

    /// Read CORE_REGISTER back, if the part answers at all.
    void readCoreRegisters();

    // ===== State (BM1373 only) =====
    /// Difficulty the ticket mask actually filters on: the register encoding
    /// floors to a power of two, so a pool difficulty of e.g. 3000 leaves the
    /// chip reporting everything above 2048. recordNonceOutcome() must compare
    /// against this, or every nonce in between reads as a hardware error.
    uint32_t ticket_filter_difficulty_;

    // ===== Statistics (BM1373 only) =====
    // Boot diagnostics. The PLL ramp is otherwise unverified: nothing reads
    // PLL_PARAM back, so a dropped or mis-latched write leaves the chip on an
    // intermediate ramp step undetectably.
    static constexpr uint8_t kDomainCount = 4;
    /// Bit 31 comes back set on a healthy boot when the driver programmed it
    /// clear, on every chip: it is status the part owns (PLL lock/enable), not
    /// something we wrote. Compare the configuration bits only, and report the
    /// status bit separately -- it may itself distinguish a degraded boot.
    static constexpr uint32_t kPllStatusBitMask = 0x80000000U;
    static constexpr uint32_t kPllConfigMask = 0x7FFFFFFFU;
    /// Active init-sequence variant, set via setInitVariant() before initialize()
    /// (system_init reads it from NVS; the driver has no NVS access).
    uint32_t init_mask_ = 0U;
    uint32_t pll_expected_value_ = 0U;
    uint32_t pll_readback_[kMaxChips] = {};
    bool pll_readback_valid_[kMaxChips] = {};
    uint32_t core_register_readback_[kMaxChips] = {};
    bool core_register_valid_[kMaxChips] = {};
    uint32_t last_domain_count_[kMaxChips][kDomainCount] = {};
    uint64_t last_domain_time_ms_[kMaxChips][kDomainCount] = {};
    uint32_t domain_delta_[kMaxChips][kDomainCount] = {};
    uint32_t domain_window_ms_[kMaxChips][kDomainCount] = {};
    bool domain_valid_[kMaxChips] = {};

    // The hashrate counter baseline (NONCE_TOTAL_COUNT, 0x90) is last_total_count_
    // in the base.
    // Per-chip nonce outcomes from recordNonceOutcome(). Integer counts only:
    // this runs on the mining task for every reported nonce.
    uint32_t chip_pass_count_[kMaxChips];
    uint32_t chip_fail_count_[kMaxChips];
};

#undef PM_BM1373_PRIVATE

} // namespace PMAsic
