// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file a3197_driver.h
 * @brief Avalon A3197 ASIC Driver
 *
 * Driver implementation for Avalon A3197 SHA-256 mining ASICs.
 * Communicates over UART using 0x5A-framed register/FIFO protocol with CRC8.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "asic/asic_output_pin.h"
#include "core/generated/board_config.h"
#include "core/generated/driver_params.h"
#include "pm_hal/uart_bus.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMAsic
{

namespace A3197Reg
{
static constexpr uint32_t VERSION0 = 0x0000U;
static constexpr uint32_t WORK_FIFO = 0x0020U;
static constexpr uint32_t NONCEBUF_FIFO = 0x00A0U;
static constexpr uint32_t MX2_CFG = 0x0100U;
static constexpr uint32_t MX2_WR = 0x0104U;
static constexpr uint32_t NONCE_UPDATE = 0x0200U;
static constexpr uint32_t CFG = 0x0204U;
static constexpr uint32_t TARGET_LOW = 0x0208U;
static constexpr uint32_t TARGET_HIGH = 0x020CU;
static constexpr uint32_t ROLLTIME = 0x0214U;
static constexpr uint32_t CG_EN = 0x0218U;
static constexpr uint32_t SPDSYC_CFG = 0x021CU;
static constexpr uint32_t CHKDROP = 0x0238U;
static constexpr uint32_t NONCE_CNT = 0x023CU;
static constexpr uint32_t CHIP_SIGNATURE = 0x0244U;
static constexpr uint32_t SS_CTRL = 0x0400U;
static constexpr uint32_t SPDTH0 = 0x0404U;
static constexpr uint32_t SPDTH1 = 0x0408U;
static constexpr uint32_t SPDTH2 = 0x040CU;
static constexpr uint32_t SPDTH3 = 0x0410U;
static constexpr uint32_t SPDTH4 = 0x0414U;
static constexpr uint32_t PLLTABLE = 0x0418U;
/// PllCnt0[7:0] = number of gated cores (datasheet 2.4.4.1).
static constexpr uint32_t PLLCNT0 = 0x041CU;
/// PllCnt1: per-PLL core counts, 8 bits each --
/// [7:0] pll0, [15:8] pll1, [23:16] pll2, [31:24] pll3. The values configurePll()
/// checks (0x98, 0x9800) are just "152 cores on pll0" and "152 cores on pll1".
static constexpr uint32_t PLLCNT1 = 0x0420U;
/// Per-core-group speed grades: 19 words x 8 nibbles = 152 groups, one 4-bit
/// grade each. The grade selects which PLL lane the group runs on via PLLTABLE,
/// so this is the only place the chip says how its cores are actually clocked.
static constexpr uint32_t SPD_TABLE = 0x0500U;
static constexpr uint32_t SPD_TABLE_WORDS = 19U;
/// Core-group enable masks: 4 full words plus 24 bits = 152 bits.
static constexpr uint32_t CORE_MASK_0 = 0x04E0U;
static constexpr uint32_t CORE_MASK_4 = 0x04F0U;
static constexpr uint32_t SPDLOG_TIMER = 0x0428U;
static constexpr uint32_t SPDLOG_PASSCNT = 0x042CU;
static constexpr uint32_t SPDLOG_FAILCNT = 0x0430U;
static constexpr uint32_t SPDLOG_RESET = 0x0444U;
static constexpr uint32_t PLL_COM_CFG = 0x3000U;
static constexpr uint32_t PLL0L1 = 0x3004U;
static constexpr uint32_t PLL1L1 = 0x300CU;
static constexpr uint32_t PLL2L1 = 0x3014U;
static constexpr uint32_t PLL3L1 = 0x301CU;
static constexpr uint32_t MUX = 0x303CU;
static constexpr uint32_t DIVCNT_CTRL = 0x3060U;
static constexpr uint32_t TVSENW = 0x3700U;
static constexpr uint32_t TVSENR = 0x3704U;
static constexpr uint32_t UART_CFG1 = 0x3C84U;
static constexpr uint32_t UART_CFG3 = 0x3C8CU;
static constexpr uint32_t RI_WEN = 0x3F00U;
static constexpr uint32_t RI_ENABLE = 0x3F04U;
static constexpr uint32_t CORE_REG_UPDATE = 0x3F08U;
} // namespace A3197Reg

namespace A3197Proto
{
static constexpr uint16_t CHIP_BROADCAST = 0x03FFU;
static constexpr uint8_t MODE_READ = 0U;
static constexpr uint8_t MODE_WRITE = 1U;
static constexpr uint8_t MODE_BAUD = 2U;
static constexpr uint8_t MODE_INIT = 3U;

static constexpr uint32_t ASIC_SIGNATURE = 0x00A3197AU;
static constexpr uint32_t REF_CLOCK_HZ = 24000000U;
static constexpr uint32_t TOAST_TIMEOUT_CONST = 335000000U;

static constexpr uint32_t DEFAULT_ROLLTIME = 20000U;
static constexpr uint32_t DEFAULT_CFG = 0x800377FFU;
static constexpr uint32_t DEFAULT_CG_EN = 0x00000000U;
static constexpr uint32_t DEFAULT_SPDSYC_CFG = 0x80039700U;
static constexpr uint32_t DEFAULT_SS_CTRL = 0xFFFF0421U;
static constexpr uint32_t PLL_PREP_SS_CTRL = 0xFFFF0429U;
static constexpr uint32_t PLL_LATCH_SS_CTRL = 0xFFFF042AU;
/// The SS_CTRL word for mining is the board's `ss_ctrl` driver param, written at the end of every
/// PLL sequence. Fields: [2:0] glbset, [3] glbsetvld, [7:5] spdlow, [10:8] spdhigh, [11] spd_en,
/// [13:12] ss_sel, [31:16] ss_pd. The default, 0x00001C2A, has SmartSpeed on.
static constexpr uint32_t DEFAULT_PLLTABLE = 0x00004688U;
static constexpr uint32_t DEFAULT_PLL_COM_CFG = 0x005803EDU;
static constexpr uint32_t DEFAULT_PLL0L1 = 0x90084302U;
static constexpr uint32_t DEFAULT_PLL1L1 = 0x90084302U;
static constexpr uint32_t DEFAULT_PLL2L1 = 0x90084302U;
static constexpr uint32_t DEFAULT_PLL3L1 = 0x90084302U;
static constexpr uint32_t DEFAULT_MUX = 0x108C000FU;
static constexpr uint32_t DEFAULT_DIVCNT_CTRL = 0x00000001U;
static constexpr uint32_t DEFAULT_TVSENW = 0x00016380U;
static constexpr uint32_t DEFAULT_UART_CFG1 = 0x0012525AU;
static constexpr uint32_t DEFAULT_UART_CFG3 = 0x00522001U;
static constexpr uint32_t SPDLOG_TIMER_ENABLE_BIT = 0x00010000U;
static constexpr uint32_t SPDLOG_TIMER_VALID_BIT = 0x00020000U;
static constexpr uint32_t SPDLOG_TIMER_LSB_MASK = 0x0000FFFFU;
static constexpr uint32_t SPDLOG_TIMER_MID_CLK_CYCLES_PER_LSB = 1048576U; // 2^20

// SPDLOG_TIMER[15:0] is the hardware hash-counting window in units of 2^20 mid_clk cycles,
// mid_clk being the 24 MHz xclk (REF_CLOCK_HZ) -- i.e. 43.6907 ms per LSB, NOT milliseconds.
// 114 LSB = 4.9807 s. The vendor value 3000 is 131.072 s, which is where the legacy
// "256000 H/s per pass" scale came from: 2^25 / 131.072 = 256000.
static constexpr uint32_t DEFAULT_SPDLOG_WINDOW_LSB = 114U;

static constexpr uint32_t NONCE_FIFO_WORDS = 24U;
static constexpr uint8_t MAX_NONCES_PER_READ = 8U;
static constexpr uint8_t VERSION_LANES = 8U;
static constexpr uint8_t PLL_LANES = 4U;
/// Core groups per chip (SPD_TABLE_WORDS x 8 nibbles), 8 SHA cores each.
static constexpr uint8_t CORE_GROUPS = 152U;
static constexpr uint8_t MAX_CHIPS = 64U;
} // namespace A3197Proto

#if defined(PM_TEST_ACCESS_PRIVATE)
#define PM_A3197_PRIVATE public
#else
#define PM_A3197_PRIVATE private
#endif

class A3197Driver : public IAsicDriver
{
  public:
    A3197Driver(const BoardConfig::AsicConfig &config, const BoardConfig::A3197Params &params);
    ~A3197Driver() override;

    A3197Driver(const A3197Driver &) = delete;
    A3197Driver &operator=(const A3197Driver &) = delete;
    A3197Driver(A3197Driver &&) = delete;
    A3197Driver &operator=(A3197Driver &&) = delete;

    // ===== IComponent =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== Configuration =====
    esp_err_t setFrequency(uint32_t freq_mhz) override;
    uint32_t getFrequency() const override;

    // ===== Work Management =====
    esp_err_t submitWork(const MiningWork *work) override;
    esp_err_t pollResults(MiningResult *result, uint32_t timeout_ms = 0) override;
    esp_err_t flushWork() override;

    // ===== Status & Monitoring =====
    AsicStatus getStatus() const override;
    uint64_t getHashrate() const override;
    esp_err_t getStatistics(AsicStats *stats) const override;
    float getChipTemperature(uint8_t chip_index) const override;
    float getChipVoltage(uint8_t chip_index) const override;
    float getChipQuality(uint8_t chip_index) const override;
    uint8_t getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                              uint8_t max_lanes) const override;
    /// The PVT refresh pollResults() runs, for when no work is out (pool down): the
    /// cached temperature goes stale after 3 s per chip. Self-throttled; always ESP_OK.
    esp_err_t readAndCacheTemperatures() override;
    uint32_t idleTemperatureRefreshIntervalMs() const override
    {
        return SENSOR_REFRESH_INTERVAL_MS;
    }
    /// pm_bitcube declares no reset pin: reset() is the MODE pin alone.
    bool hasHardwareReset() const override
    {
        return config_.reset_pin != GPIO_NUM_NC;
    }
    /// MODE to config before the rail first comes up, so the chip never powers up hashing
    /// and drops that load when initialize() moves the pin (the boot OV hiccup).
    esp_err_t preparePinsBeforePower() override;
    uint8_t getChipCount() const override;
    uint8_t getDeclaredChipCount() const override;

    // ===== Identification =====
    const char *getChipModel() const override;
    const char *getDriverVersion() const override;
    const char *getHardwareRevision() const override;

    // ===== Difficulty & Version Rolling =====
    esp_err_t setDifficultyMask(uint32_t difficulty) override;
    esp_err_t setVersionMask(uint32_t mask) override;

    // ===== Power Sequencing =====
    PowerSequence getPowerSequence() const override;
    bool requiresPeriodicMaintenanceReset() const override;
    uint32_t getPeriodicMaintenanceIntervalMs() const override;
    bool allowsNoWorkHashGate() const override;
    uint64_t getNominalHashrate() const override;
    uint32_t getClockTuneStepMhz() const override
    {
        return params_.clock_tune_step_mhz;
    }
    bool hasStoppedHashing() const override
    {
        return stopped_hashing_.load(std::memory_order_relaxed);
    }

    // ===== Work-Dispatch Model =====
    // Reference direct-dispatch flow: the driver rolls extranonce2 and
    // dispatches work itself, so the host queue, job-change flush, periodic
    // version-mask refresh, difficulty autotune and job rotation are all off,
    // and results are only visible through a 1 ms poll.
    bool wantsHostWorkQueue() const override;
    bool wantsFlushOnJobChange() const override;
    bool wantsPeriodicVersionMaskRefresh() const override;
    bool supportsHitDifficultyAutotune() const override;
    bool wantsHostWorkRotation() const override;
    uint32_t getResultPollPeriodMs() const override;

    // ===== Diagnostics =====
    void logDiagnostics() override;
    esp_err_t selfTest() override;
    esp_err_t reset() override;

  PM_A3197_PRIVATE:
    struct A3197WorkPacket
    {
        uint32_t init;
        uint32_t data[3];
        uint32_t work[15];
        uint32_t note[4];
    };

    struct WorkContext
    {
        bool valid;
        uint32_t job_id;
        uint32_t nonce2_token;
        uint32_t ntime;
        char job_id_str[kMaxJobIdStringLength];
        uint8_t extranonce2[32];
        uint8_t extranonce2_len;
        uint8_t header80[80];
    };

    static constexpr uint32_t RESET_PULSE_MS = 100U;
    static constexpr uint32_t RESET_SETTLE_MS = 200U;
    static constexpr uint32_t MODE_PULSE_MS = 1U;
    static constexpr uint32_t MODE_SETTLE_MS = 3U;
    static constexpr uint32_t ENUM_DELAY_MS = 150U;
    /// MODE pin level that selects config mode; work mode is the opposite level.
    static constexpr bool CONFIG_MODE_LEVEL_HIGH = true;
    static constexpr uint32_t SENSOR_REFRESH_INTERVAL_MS = 1000U;
    static constexpr uint32_t SPDLOG_REFRESH_INTERVAL_MS = 100U;
    /// Canaan rewrites the core registers after every spdlog window (a3197s_config_coreregs),
    /// and its window is 131 s. Ours is 5 s: at every window that stops each core 26 times
    /// as often.
    static constexpr uint32_t CORE_REFRESH_INTERVAL_MS = 131072U;
    /// Work out and not one good hash back for this long: the chip has stopped (a healthy
    /// window is 5 s and holds ~3,600 at core mask 64).
    static constexpr uint32_t STOPPED_AFTER_MS = 30000U;

    // Hashrate identity, free of magic numbers:
    //   H = pass * ticket_difficulty * 2^24 / window_seconds
    //   window_seconds = spdlog_timer_lsb * 2^20 / REF_CLOCK_HZ
    // so H = pass * diff * (REF_CLOCK_HZ * 16) / spdlog_timer_lsb.
    // Pass counts are carried in Q8, so the /256 is folded into the scale:
    // 384000000 / 256 = 1500000, exactly.
    static constexpr uint32_t kSpdlogPassFracBits = 8U;
    static constexpr uint64_t kSpdlogHashesPerPassPerDiff = 1ULL << 24;
    static constexpr uint64_t kSpdlogHzPerPassPerDiffLsb =
        (static_cast<uint64_t>(A3197Proto::REF_CLOCK_HZ) * kSpdlogHashesPerPassPerDiff) /
        static_cast<uint64_t>(A3197Proto::SPDLOG_TIMER_MID_CLK_CYCLES_PER_LSB);
    static constexpr uint64_t kSpdlogHzPerPassQ8PerDiffLsb =
        kSpdlogHzPerPassPerDiffLsb >> kSpdlogPassFracBits;
    static_assert(kSpdlogHzPerPassPerDiffLsb == 384000000ULL, "spdlog scale drift");
    static_assert(kSpdlogHzPerPassQ8PerDiffLsb == 1500000ULL, "spdlog Q8 scale drift");

    // Smoothing depth for the pass/fail counts. This backs chip QUALITY only -- hashrate is
    // reported as the raw per-window count so it stays a true mean over the last window. Quality
    // needs it because `fail` is only a handful of counts per window, so the unsmoothed ratio
    // would swing across roughly 98.7%-100% window to window.
    static constexpr uint8_t kSpdlogEmaShift = 1U; // N = 2 windows
    static constexpr uint32_t kSpdlogMissResetWindowMs = 5000U;
    static constexpr uint32_t kSpdlogStuckWindowMultiplier = 4U;
    static constexpr uint32_t kSpdlogReadBackoffMs = 500U;
    static constexpr uint32_t kSpdlogMaxPassCount = 0x00FFFFFFU; // keeps pass<<8 in uint32_t
    static constexpr uint64_t kHashesPerDifficulty = 4294967296ULL;
    static constexpr uint32_t PLL_LANE_INTERVAL_MHZ = 20U;
    static constexpr uint8_t kContextSlots = 32U;
    static constexpr uint8_t kBufferedResults = 32U;
    static constexpr uint8_t TASK_PROCESS_CYCLES_PER_POLL = 1U;
    /// Work dispatch period. One packet lasts ~44 ms (8 lanes x 2^32 nonces at ~780 GH/s) and
    /// the chip rolls ntime past that, so 16 ms keeps it fed. Every dispatch rebuilds the merkle
    /// root in software (up to 32 KB of SHA for an external coinbase suffix): at 1 ms that
    /// took about a third of a core.
    static constexpr uint32_t WORK_DISPATCH_INTERVAL_MS = 16U;
    /// Empty nonce polls sleep this long.
    static constexpr uint32_t kResultPollPeriodMs = 8U;
    static const char *const DRIVER_VERSION;
    static const char *const HARDWARE_REV;

    static uint8_t crc8Reverse(const uint8_t *data, size_t len);
    static uint32_t bswap32(uint32_t value);
    static uint32_t readLe32(const uint8_t *data);
    static void writeLe32(uint8_t *dst, uint32_t value);
    static void applyNonce2TokenToWork(MiningWork *work, uint32_t token);
    static uint32_t extractNonce2Token(const MiningWork *work);
    static uint32_t encodeNonceMaskFromDifficulty(uint32_t difficulty);
    static uint64_t estimateHashrateFromSpdlogPassCountQ8(uint64_t pass_q8,
                                                          uint32_t ticket_difficulty,
                                                          uint32_t spdlog_timer_lsb);
    static uint64_t estimateHashrateFromSpdlogPassCount(uint64_t pass_count,
                                                        uint32_t ticket_difficulty,
                                                        uint32_t spdlog_timer_lsb);
    uint32_t spdlogTimerRunValue() const;
    uint32_t spdlogTimerValidValue() const;
    uint32_t spdlogWindowMs() const;
    uint16_t spdlogMissResetThreshold() const;
    void updateSpdlogChipRateFromPassCount(uint8_t chip, uint32_t pass_count,
                                           uint32_t fail_count);
    void resetSpdlogChipState(uint8_t chip, uint64_t now_ms);
    /// Every per-chip spdlog/quality field back to its power-on value (window start, rate,
    /// pass/fail EMAs, quality cache, miss count). One list, so a re-arm cannot miss one.
    void clearSpdlogChip(uint8_t chip);
    /// clearSpdlogChip() for every chip slot.
    void clearSpdlogState();
    /// Forget the rolling-dispatch state: template, next nonce2 token, last dispatch,
    /// runtime PLL update and pending core-register update.
    void resetRollingDispatch();
    void syncSpdlogTimers(uint64_t now_ms);
    void discardSpdlogWindows();
    void publishSpdlogHashrateIfLastChip(uint8_t chip, bool timer_window_completed);
    /// The chain's rate from every chip's last window.
    void publishSpdlogHashrate();
    /// hasStoppedHashing(): a chip that got work and closed no window with a pass in it.
    void updateStoppedHashing(uint64_t now_ms);
    static bool buildWorkPacketFromWork(const MiningWork *work, uint32_t nonce2_token,
                                        A3197WorkPacket *packet);
    /// The packet for @p work (token already applied) from its resolved @p merkle_root
    static bool buildWorkPacket(const MiningWork *work, uint32_t nonce2_token,
                                const uint8_t merkle_root[32], A3197WorkPacket *packet);

    esp_err_t sendFrame(uint16_t chip_id, uint32_t reg_addr, uint8_t mode, const uint32_t *data,
                        uint32_t word_count);
    esp_err_t readFrame(uint16_t expected_chip_id, uint32_t expected_reg_addr, uint32_t *data,
                        uint32_t *word_count, bool allow_short_len, bool allow_init_response,
                        uint32_t timeout_ms);

    // ===== readFrame() steps =====
    /// Command bytes 5..8 of a response frame, decoded.
    struct A3197FrameHeader
    {
        bool init_response; ///< FF FF FF FF: the chip-count reply to the init broadcast
        uint8_t mode;       ///< MODE_* field
        uint32_t words;     ///< Payload words (1 for an init response)
        uint16_t chip_id;   ///< 10-bit chip id (meaningless for an init response)
        uint32_t reg_addr;  ///< Register address (meaningless for an init response)
    };
    /// One UART read topping rx_buf up to want bytes, waiting until deadline_ms (at least 1 ms).
    void fillRx(uint8_t *rx_buf, size_t *rx_len, size_t want, uint64_t deadline_ms);
    /// Drop the first count bytes of rx_buf.
    static void dropRxBytes(uint8_t *rx_buf, size_t *rx_len, size_t count);
    /// Index of the first 5 x 0x5A preamble in rx_buf, or SIZE_MAX.
    static size_t findFramePreamble(const uint8_t *rx_buf, size_t rx_len);
    static A3197FrameHeader decodeFrameHeader(const uint8_t *cmd);
    /// CRC8 of each 4-byte payload word against its fifth byte (frame starts at the preamble).
    static bool framePayloadCrcOk(const uint8_t *frame, uint32_t words);
    /// Init responses only when allowed; otherwise chip and register match and MODE_READ.
    static bool frameIsWanted(const A3197FrameHeader &hdr, uint16_t expected_chip_id,
                              uint32_t expected_reg_addr, bool allow_init_response);

    esp_err_t sendChipLast(uint8_t value);
    esp_err_t sendBaudCommand(uint16_t chip_id, uint32_t baud);

    esp_err_t writeRegister(uint16_t chip_id, uint32_t reg_addr, uint32_t value);
    esp_err_t readRegister(uint16_t chip_id, uint32_t reg_addr, uint32_t *value);

    /**
     * @brief Log the registers that decide how the cores are clocked
     *
     * The board has been seen drawing 36% more current for the same hashrate and
     * the same self-check quality, with every value in /api/status identical.
     * Nothing in the driver reads the core configuration back, so the two states
     * are indistinguishable from the outside. This dumps the registers that could
     * differ -- clock gating, SmartSpeed control, the PLL lane values, the MUX
     * divider, the core-group enable masks, and a histogram of the 152 per-group
     * speed grades -- so the two states can be diffed.
     */
    void logCoreStateDiagnostics(const char *reason);
    esp_err_t writeFifo(uint16_t chip_id, uint32_t reg_addr, const uint32_t *data,
                        uint32_t word_count, uint8_t mode);
    esp_err_t readFifo(uint16_t chip_id, uint32_t reg_addr, uint32_t *data, uint32_t *word_count,
                       bool allow_short_len, uint32_t timeout_ms);

    esp_err_t initResetPin();
    esp_err_t initModePin();
    esp_err_t setUartBaud(uint32_t baud);
    esp_err_t enumerateChips();
    esp_err_t configureDefaults();
    /// One broadcast register write of a configureDefaults() table.
    struct RegisterWrite
    {
        uint32_t reg_addr;
        uint32_t value;
    };
    /// Broadcast each write in order; stop at and return the first failure.
    esp_err_t writeRegisterTable(const RegisterWrite *table, size_t count);
    esp_err_t configureNonceMask(uint16_t chip_id, uint32_t encoded_mask);
    /// The core nonce-mask difficulty: the fixed core_mask_difficulty param, else the
    /// pool-following ticket difficulty. Spdlog pass counts are counted at it.
    uint32_t coreMaskDifficulty() const;
    esp_err_t applyCoreRegisterUpdateIfPending();
    esp_err_t applyTargetFromWork(const MiningWork *work);
    esp_err_t refreshSensorTelemetryIfDue();
    esp_err_t refreshHashrateFromSpdlogIfDue();
    /// refreshHashrateFromSpdlogIfDue() steps. Saturating spdlog_miss_count_ increment.
    void noteSpdlogMiss(uint8_t chip);
    /// A window closed: read pass/fail (a failed read is a miss), fold them into the rate,
    /// quality and fail total, and restart the chip's timer.
    void closeSpdlogWindow(uint8_t chip, uint64_t now_ms, uint32_t *passcnt, uint32_t *failcnt);
    /// Warn (at most every 30 s) when the measured window is far from the configured one.
    void checkSpdlogWindowLength(uint64_t measured_window_ms, uint64_t now_ms);
    /// Timer still running (restart it when stuck) or unreadable (a miss); reset the chip's
    /// state after too many misses.
    void serviceOpenSpdlogWindow(uint8_t chip, uint32_t timer, uint64_t now_ms);
    esp_err_t readPvtRaw(uint16_t chip_id, bool voltage_mode, uint16_t *raw12);
    static float decodePvtTemperatureC(uint16_t raw12);
    static float decodePvtVoltageV(uint16_t raw12);
    esp_err_t softResetProtocol();
    esp_err_t configurePll(uint32_t freq_mhz);
    uint32_t lookupPllRegister(uint32_t freq_mhz) const;

    /**
     * @brief Take a work's external coinbase suffix into the driver's own copy
     *
     * The copy is used only if rebuilding the work's own merkle root from it matches the
     * root the pool client built, which proves it is the right job's suffix.
     *
     * @return true when the template may rebuild from the copy
     */
    bool adoptExternalSuffix(const MiningWork *work);

    void prepareVersionLanes(uint32_t base_version);
    esp_err_t writeVersionLanesIfChanged();

    void clearWorkContexts();
    void clearBufferedResults();
    void storeWorkContext(const MiningWork *work, uint32_t nonce2_token, const uint8_t merkle_root[32]);
    bool lookupWorkContext(uint32_t job_id, uint32_t nonce2_token, WorkContext *ctx) const;
    bool lookupWorkContextByNonce2(uint32_t nonce2_token, WorkContext *ctx) const;
    bool enqueueBufferedResult(const MiningResult &result);
    bool dequeueBufferedResult(MiningResult *result);
    esp_err_t dispatchWorkPacketForAllChips(const A3197WorkPacket *packet);
    esp_err_t dispatchRollingWorkIfDue();
    esp_err_t pollChipForNonces(uint16_t chip_id, MiningResult *first_result, bool *has_result,
                                uint32_t timeout_ms);
    /// pollChipForNonces() steps. Read the NONCEBUF FIFO (soft protocol reset on a bad read
    /// or a short FIFO); nonce_num is 0 for an empty FIFO, at most MAX_NONCES_PER_READ.
    esp_err_t readNonceFifo(uint16_t chip_id, uint32_t *nonce_buf, uint32_t *nonce_num,
                            uint32_t timeout_ms);
    /// Decode one 10-byte nonce slot (raw bytes, nonce, version bits, chip, difficulty,
    /// timestamp) into result; returns the slot's ntime offset.
    uint32_t decodeNonceEntry(const uint32_t *nonce_buf, uint32_t nonce_offset, uint32_t raw_chip_note,
                              MiningResult *result) const;
    /// Find the dispatched work (job/token, raw byte order, then token only) and fill the
    /// job, ntime, extranonce2 and dispatch header, or the no-context defaults.
    void applyWorkContext(uint32_t decoded_job_id, uint32_t nonce2_token, uint32_t raw_job_id_word,
                          uint32_t raw_nonce2_word, uint32_t ntime_offset, MiningResult *result);
    /// Count the nonce and hand it out: the first in first_result, the rest buffered.
    void deliverNonceResult(const MiningResult &result, MiningResult *first_result, bool *has_result);

    esp_err_t sendBytes(const uint8_t *data, size_t len);
    int receiveBytes(uint8_t *data, size_t len, uint32_t timeout_ms);
    void assertReset();
    void deassertReset();
    void enterConfigMode();
    void enterWorkMode();
    void pulseConfigMode();

    BoardConfig::AsicConfig config_;
    BoardConfig::A3197Params params_; ///< Driver-owned board fields (generated/driver_params.h)
    AsicStatus status_;
    bool running_;
    uint32_t current_frequency_mhz_;
    uint8_t detected_chip_count_;
    uint32_t ticket_difficulty_;
    uint32_t version_mask_;
    uint32_t target_low_;
    uint32_t target_high_;
    bool nonce_updates_enabled_;
    uint8_t poll_chip_index_;
    uint8_t sensor_refresh_chip_index_;
    uint8_t spdlog_scan_chip_index_;
    // initialize() runs again on every rail re-arm. ESP-IDF 6.1 reserves a pin
    // configured as output and warns ("conflict found for GPIO") when it is
    // configured again, so each pin is configured once and only driven after.
    AsicOutputPin reset_pin_; ///< configured once (initResetPin)
    AsicOutputPin mode_pin_;  ///< configured once (initModePin)
    uint64_t last_sensor_refresh_ms_;
    uint64_t last_spdlog_refresh_ms_;
    uint64_t next_core_dump_ms_;
    uint64_t start_time_ms_;
    uint64_t total_hashes_;
    uint32_t valid_nonces_;
    uint32_t hardware_errors_;
    uint64_t estimated_hashrate_hps_;
    float chip_temp_cache_[A3197Proto::MAX_CHIPS];
    float chip_voltage_cache_[A3197Proto::MAX_CHIPS];
    uint8_t pvt_sel_cache_[A3197Proto::MAX_CHIPS];
    uint8_t pvt_mode_cache_[A3197Proto::MAX_CHIPS];
    uint64_t spdlog_timer_start_ms_[A3197Proto::MAX_CHIPS];
    uint64_t spdlog_chip_rate_hps_[A3197Proto::MAX_CHIPS];
    uint32_t spdlog_pass_ema_q8_[A3197Proto::MAX_CHIPS];
    uint32_t spdlog_fail_ema_q8_[A3197Proto::MAX_CHIPS];
    bool spdlog_ema_primed_[A3197Proto::MAX_CHIPS];
    float chip_quality_cache_[A3197Proto::MAX_CHIPS];
    uint64_t chip_quality_update_ms_[A3197Proto::MAX_CHIPS];
    uint16_t spdlog_miss_count_[A3197Proto::MAX_CHIPS];
    /// PLLCNT1 per chip, read at each window close: core groups on PLL0..PLL3.
    uint8_t chip_lane_counts_[A3197Proto::MAX_CHIPS][A3197Proto::PLL_LANES];
    uint64_t core_refresh_ms_[A3197Proto::MAX_CHIPS]; ///< Last core-register rewrite
    uint64_t last_hash_ms_[A3197Proto::MAX_CHIPS];    ///< Last window with a pass in it
    std::atomic<bool> stopped_hashing_{false};
    uint32_t spdlog_fail_total_;
    uint32_t spdlog_window_lsb_;
    uint64_t spdlog_backoff_until_ms_;
    uint64_t last_spdlog_window_warn_ms_;
    uint64_t last_spdlog_debug_log_ms_; ///< Per-chain throttle of the spdlog debug line

    uint32_t active_version_lanes_[A3197Proto::VERSION_LANES];
    uint32_t programmed_version_lanes_[A3197Proto::VERSION_LANES];
    uint32_t last_work_version_;
    bool has_last_work_version_;
    MiningWork rolling_work_template_;
    bool has_rolling_work_template_;
    uint32_t rolling_next_nonce2_token_;
    // Not cleared by resetRollingDispatch(): the job last dispatched and the token after the
    // last one dispatched for it. A re-init on the same job resumes above it, or the chip
    // re-hashes those tokens and resubmits its own shares ("22 Duplicate share").
    bool rolled_job_valid_;
    uint32_t rolled_job_id_;
    uint32_t rolled_job_next_token_;
    uint64_t last_work_dispatch_ms_;
    bool pll_runtime_update_done_;
    bool core_register_update_pending_;

    WorkContext work_contexts_[kContextSlots];
    uint8_t next_work_context_slot_;

    MiningResult buffered_results_[kBufferedResults];
    uint8_t buffered_head_;
    uint8_t buffered_count_;

    PMHAL::UartBus *uart_bus_;
};

#undef PM_A3197_PRIVATE

} // namespace PMAsic
