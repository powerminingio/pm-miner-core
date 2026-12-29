// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm13xx_driver_base.h
 * @brief Shared base of the BM1370 and BM1373 ASIC drivers
 *
 * Both chips speak the same BM13xx serial register protocol: 0x55 0xAA framing,
 * CRC5 on command frames and CRC16-CCITT on job frames, the same 80-byte job
 * packet and the same 11-byte response frames. This class owns that protocol
 * and the driver state the two chips share. Each chip driver keeps its own
 * init sequence, register map and monitoring, and supplies what differs through
 * BM13xxChipIdentity and the protected hooks.
 *
 * Only code that is byte-identical for both drivers (apart from the part number) lives here. Where
 * the two drivers differ, each keeps its own version, even when one looks like a fix the other
 * missed: a change needs a check on both chips first.
 *
 * Compiled only on boards that use one of the two chips: both driver manifests
 * list this source.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "asic/asic_output_pin.h"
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

// ===== Registers shared by every BM13xx part (used by the base) =====

namespace BM13xxReg
{
static constexpr uint8_t CHIP_ID = 0x00;
static constexpr uint8_t PLL_PARAM = 0x08;
static constexpr uint8_t TICKET_MASK = 0x14;
static constexpr uint8_t FAST_UART_CONFIG = 0x28;
static constexpr uint8_t VERSION_MASK = 0xA4;
} // namespace BM13xxReg

// ===== BM13xx Protocol Constants =====

namespace BM13xxProto
{
// Frame preamble
static constexpr uint8_t PREAMBLE_HI = 0x55;
static constexpr uint8_t PREAMBLE_LO = 0xAA;

// Response preamble (reversed)
static constexpr uint8_t RESP_PREAMBLE_HI = 0xAA;
static constexpr uint8_t RESP_PREAMBLE_LO = 0x55;

// Header type bits
static constexpr uint8_t TYPE_JOB = 0x20;
static constexpr uint8_t TYPE_CMD = 0x40;

// Header group bits
static constexpr uint8_t GROUP_SINGLE = 0x00;
static constexpr uint8_t GROUP_ALL = 0x10;

// Header command bits
static constexpr uint8_t CMD_SETADDRESS = 0x00;
static constexpr uint8_t CMD_WRITE = 0x01;
static constexpr uint8_t CMD_READ = 0x02;
static constexpr uint8_t CMD_INACTIVE = 0x03;

// Response length
static constexpr size_t RESPONSE_LENGTH = 11;
} // namespace BM13xxProto

// ===== Work Packet Structure =====

#if defined(_MSC_VER) && !defined(__clang__)
#define PM_BM13XX_PACKED
#pragma pack(push, 1)
#else
#define PM_BM13XX_PACKED __attribute__((__packed__))
#endif

struct PM_BM13XX_PACKED BM13xxJob
{
    uint8_t job_id;              // Increments by 24, mod 128
    uint8_t num_midstates;       // Always 0x01
    uint8_t starting_nonce[4];   // Starting nonce
    uint8_t nbits[4];            // Difficulty bits
    uint8_t ntime[4];            // Block timestamp
    uint8_t merkle_root[32];     // Merkle root (from midstate computation)
    uint8_t prev_block_hash[32]; // Previous block hash
    uint8_t version[4];          // Block version
};

// ===== Nonce Response Structures =====

struct PM_BM13XX_PACKED BM13xxAsicResultJob
{
    uint32_t nonce; // Found nonce (big-endian)
    uint8_t midstate_num;
    uint8_t id;       // Upper nibble: encoded job-id bits, lower nibble: small core
    uint16_t version; // Rolled version bits (big-endian)
};

struct PM_BM13XX_PACKED BM13xxAsicResultCmd
{
    uint32_t value; // Register value
    uint8_t asic_address;
    uint8_t register_address;
    uint16_t padding;
};

struct PM_BM13XX_PACKED BM13xxAsicResult
{
    uint16_t preamble; // 0xAA55
    union
    {
        BM13xxAsicResultJob job;
        BM13xxAsicResultCmd cmd;
    };
    uint8_t flags; // [4:0]=CRC5, [7]=is_job_response
};

#if defined(_MSC_VER) && !defined(__clang__)
#pragma pack(pop)
#endif
#undef PM_BM13XX_PACKED

/**
 * @brief What the shared code needs to know about one BM13xx part
 */
struct BM13xxChipIdentity
{
    /// Part name ("BM1370"). Also the ESP_LOG tag, the default getName() and
    /// the name in log text, as each driver had it before the base existed.
    const char *model;
    const char *driver_version;
    const char *hardware_revision;
    /// Upper 16 bits of CHIP_ID that this part reports.
    uint16_t expected_chip_id;
    /// Wait after the FAST_UART_CONFIG write before the host switches baud.
    uint32_t baud_settle_ms;
};

#if defined(PM_TEST_ACCESS_PRIVATE)
#define PM_BM13XX_PROTECTED public
#else
#define PM_BM13XX_PROTECTED protected
#endif

/**
 * @brief Shared protocol and state of the BM1370 and BM1373 drivers
 *
 * All bus access is serialized externally by AsicCommandQueue, so no internal
 * bus locking is required.
 */
class BM13xxDriverBase : public IAsicDriver
{
  public:
    ~BM13xxDriverBase() override;

    BM13xxDriverBase(const BM13xxDriverBase &) = delete;
    BM13xxDriverBase &operator=(const BM13xxDriverBase &) = delete;
    BM13xxDriverBase(BM13xxDriverBase &&) = delete;
    BM13xxDriverBase &operator=(BM13xxDriverBase &&) = delete;

    // ===== IComponent =====
    /// Reset, chip init sequence, enumeration, PLL, chip registers, baud upgrade.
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
    /// Decodes nonce responses; register responses go to handleRegisterResponse().
    esp_err_t pollResults(MiningResult *result, uint32_t timeout_ms = 0) override;
    esp_err_t flushWork() override;

    // ===== Status & Monitoring =====
    AsicStatus getStatus() const override;
    uint64_t getHashrate() const override;
    esp_err_t getStatistics(AsicStats *stats) const override;
    float getChipTemperature(uint8_t chip_index) const override;
    /// On-die readout not implemented (getChipTemperature() is always -1).
    bool hasOnDieTemperatureSensor() const override
    {
        return false;
    }
    uint8_t getChipCount() const override;
    uint8_t getDeclaredChipCount() const override;

    // ===== Identification =====
    const char *getChipModel() const override;
    const char *getDriverVersion() const override;
    const char *getHardwareRevision() const override;

    // ===== Power Sequencing =====
    PowerSequence getPowerSequence() const override;
    bool requiresPeriodicMaintenanceReset() const override;
    uint32_t getPeriodicMaintenanceIntervalMs() const override;
    bool allowsNoWorkHashGate() const override;
    uint64_t getNominalHashrate() const override;

    // ===== Version Rolling =====
    esp_err_t setVersionMask(uint32_t mask) override;

    // ===== Diagnostics =====
    esp_err_t selfTest() override;
    esp_err_t reset() override;

    // ===== Command queue =====
    void bindStopRequest(const std::atomic<bool> *stop_requested) override;

  PM_BM13XX_PROTECTED:
    BM13xxDriverBase(const BoardConfig::AsicConfig &config, const BM13xxChipIdentity &chip);

    // ===== Constants =====
    static constexpr uint32_t RESET_PULSE_MS = 100;
    static constexpr uint32_t RESET_SETTLE_MS = 200;
    static constexpr float PLL_STEP_MHZ = 6.25f;
    static constexpr float PLL_EPSILON_MHZ = 0.0001f;
    static constexpr uint32_t PLL_STEP_DELAY_MS = 100;
    static constexpr uint64_t kHashCounterLsb = 4294967296ULL; // 2^32 hashes
    /// Shortest counter window that may produce a hashrate sample. Without
    /// this, a duplicated or closely-spaced GROUP_ALL response gives
    /// elapsed_ms == 1, and a single count then implies 4.29e12 H/s.
    static constexpr uint64_t kMinCounterWindowMs = 1000U;
    /// Plausibility ceiling is small_core_count * max_frequency * this. Deliberately loose: it is a
    /// disaster catch for counter garbage, NOT a scale correction. Tightening it would mask a wrong
    /// kHashCounterLsb.
    static constexpr uint32_t kPlausibleHashrateMargin = 4U;
    static constexpr uint32_t kDefaultVersionMask = 0x1FFFE000U;
    static constexpr uint8_t kMaxChips = 64;
    static constexpr size_t INTERNAL_JOB_SLOTS = 128;

    // ===== Chip hooks =====

    /// Registers whose command responses this part's driver accepts.
    virtual bool isKnownCommandRegister(uint8_t reg_addr) const = 0;

    /// initialize(): the part's pre-enumeration writes, after the hardware reset.
    virtual esp_err_t sendInitSequence() = 0;

    /// initialize(): count, address and configure the chips; sets
    /// detected_chip_count_ and address_interval_.
    virtual esp_err_t enumerateChips() = 0;

    /// initialize(): the part's register writes after the PLL is programmed.
    /// Logs its own failure; initialize() then sets ERROR and returns it.
    virtual esp_err_t configureAfterPll() = 0;

    /// initialize(): last step before IDLE, after the baud upgrade.
    virtual void recordBootDiagnostics()
    {
    }

    /// configurePLL(): called after a ramp to @p target_freq_mhz has settled.
    virtual void onPllConfigured(float target_freq_mhz)
    {
        (void)target_freq_mhz;
    }

    /// Zero the part's own per-chip counters (start() and reset()).
    virtual void clearChipCounters() = 0;

    /// reset(): return any other part-specific state to its power-on value.
    virtual void clearChipResetState()
    {
    }

    /// pollResults(): a register (command) response from chip @p asic_nr, which
    /// is below kMaxChips. handleRegisterFrame() then logs it and pollResults()
    /// returns ESP_ERR_TIMEOUT (no nonce).
    virtual void handleRegisterResponse(uint8_t asic_nr, uint8_t reg, uint32_t value,
                                        uint64_t now_ms) = 0;

    /// sampleTotalCounter(): an accepted sample, after the chip rate and total hashes are
    /// stored and before the out-of-band check (BM1370 feeds its quality deltas here).
    virtual void onCounterSampleAccepted(uint8_t asic_nr, uint32_t delta_counter)
    {
        (void)asic_nr;
        (void)delta_counter;
    }

    /// sampleTotalCounter(): the warning for a sample above maxPlausibleChipHps() (each
    /// part words it itself).
    virtual void logImplausibleCounterSample(uint8_t asic_nr, uint32_t value, uint32_t prev_val,
                                             uint32_t delta_counter, uint64_t elapsed_ms,
                                             uint64_t chip_hps) const = 0;

    // ===== Register responses =====

    /// The hash-counter sample of the part's total-count register (BM1370 TOTAL_COUNT
    /// 0x8C, BM1373 NONCE_TOTAL_COUNT 0x90), called from handleRegisterResponse(): a
    /// window shorter than kMinCounterWindowMs keeps the baseline, an implausible sample
    /// is discarded but re-baselines, an accepted one sets the chip rate and total hashes;
    /// then the summed estimate is refreshed.
    void sampleTotalCounter(uint8_t asic_nr, uint32_t value, uint64_t now_ms);

    /// pollResults(): a register (command) frame: hand it to handleRegisterResponse() and
    /// log it. Always ESP_ERR_TIMEOUT (no nonce).
    esp_err_t handleRegisterFrame(const BM13xxAsicResult &resp);

    /// pollResults(): fill result from a job (nonce) frame and count the nonce.
    void decodeJobResponse(const BM13xxAsicResult &resp, MiningResult *result);

    // ===== enumerateChips() steps (the parts keep their own write scripts) =====

    /// Auto-detect the chain and reconcile with the board: the board's chip count is
    /// addressed when it is larger (up to kMaxChips). Returns the count to address, or 0
    /// (after "No chips detected") when nothing answered; *detected gets the detected count.
    uint8_t detectChipsToAddress(uint8_t *detected);

    /// SETADDRESS i * address_interval_ to each of count slots, 5 ms apart.
    esp_err_t assignChipAddresses(uint8_t count);

    /// Read CHIP_ID from each addressed slot and count chip_.expected_chip_id answers;
    /// detected_chip_count_ becomes that count, or @p detected when none verified.
    void verifyChipIds(uint8_t addressed_chip_count, uint8_t detected);

    // ===== Hashrate guards =====

    /// Upper bound on a single chip's hashrate, derived from board config.
    /// Samples above this are discarded rather than reported.
    uint64_t maxPlausibleChipHps() const;

    /// Warn (rate-limited) when an accepted sample leaves 0.5x-2x of the
    /// theoretical rate for the CURRENT frequency. The plausibility
    /// ceiling catches disasters; this catches quiet mis-scaling, e.g. a
    /// wrong kHashCounterLsb, which would otherwise never be noticed.
    void warnIfHashrateOutOfBand(uint8_t chip_index, uint64_t chip_hps, uint64_t now_ms);

    // ===== CRC =====
    static uint8_t crc5(const uint8_t *data, size_t len);
    static uint16_t crc16(const uint8_t *data, size_t len);

    // ===== Protocol Layer =====

    /**
     * @brief Send a raw BM13xx frame (preamble + header + length + payload + CRC)
     *
     * @param header Header byte (TYPE | GROUP | CMD)
     * @param data Payload data
     * @param data_len Payload length
     * @return ESP_OK on success
     */
    esp_err_t sendFrame(uint8_t header, const uint8_t *data, size_t data_len);

    /**
     * @brief Receive a response frame (11 bytes)
     *
     * @param result Output response structure
     * @param timeout_ms Read timeout
     * @return ESP_OK if response received, ESP_ERR_TIMEOUT if none
     */
    esp_err_t receiveFrame(BM13xxAsicResult *result, uint32_t timeout_ms);

    /// A known register with zero padding: command responses keep bytes [8:9]
    /// zero, job responses carry version bits there.
    bool isLikelyCommandResponse(const BM13xxAsicResult &resp) const;

    // ===== Register Operations =====
    esp_err_t writeRegister(uint8_t chip_addr, uint8_t reg_addr, uint32_t value);
    esp_err_t writeRegisterAll(uint8_t reg_addr, uint32_t value);
    esp_err_t readRegister(uint8_t chip_addr, uint8_t reg_addr, uint32_t *value);
    esp_err_t readRegisterAll(uint8_t reg_addr, uint32_t *value);

    // ===== Init Sequence =====
    esp_err_t configurePLL(uint32_t freq_mhz);
    esp_err_t applyPllFrequency(float target_freq_mhz, uint32_t *programmed_mhz);
    esp_err_t upgradeBaudRate(uint32_t target_baud);
    uint8_t autoDetectChipCount();

    // ===== UART =====
    esp_err_t sendBytes(const uint8_t *data, size_t len);
    int receiveBytes(uint8_t *data, size_t len, uint32_t timeout_ms);

    // ===== GPIO =====
    esp_err_t initResetPin();
    AsicOutputPin reset_pin_; ///< configured once (initResetPin)
    void assertReset();
    void deassertReset();

    // ===== State =====
    const BM13xxChipIdentity chip_;
    BoardConfig::AsicConfig config_;
    AsicStatus status_;
    bool running_;
    uint32_t current_frequency_mhz_;
    uint8_t detected_chip_count_;
    uint8_t address_interval_;
    uint8_t next_job_id_;
    uint64_t start_time_ms_;
    uint32_t ticket_difficulty_; ///< Current ASIC ticket mask difficulty (1 = accept all)
    float pll_current_frequency_mhz_;

    struct JobContext
    {
        uint32_t job_id;
        char job_id_str[kMaxJobIdStringLength];
        uint32_t ntime;
        uint8_t extranonce2[32];
        uint8_t extranonce2_len;
        bool valid;
    };
    JobContext job_contexts_[INTERNAL_JOB_SLOTS];
    SemaphoreHandle_t job_context_mutex_;
    StaticSemaphore_t job_context_mutex_storage_;

    // ===== Statistics =====
    uint64_t total_hashes_;
    uint32_t valid_nonces_;
    uint32_t hardware_errors_;
    uint64_t estimated_hashrate_hps_;
    uint64_t last_counter_sample_ms_;
    uint64_t last_hashrate_band_warn_ms_;
    bool has_counter_baseline_;
    /// Hashrate counter baseline per chip (the register differs per part).
    uint32_t last_total_count_[kMaxChips];
    uint64_t last_total_count_time_ms_[kMaxChips];
    uint64_t chip_hashrate_hps_[kMaxChips];

    // ===== Bus =====
    PMHAL::UartBus *uart_bus_ = nullptr;

    // ===== Command queue =====
    /// The queue's stop request; the PLL ramp gives up between steps once it is set.
    const std::atomic<bool> *stop_request_ = nullptr;
    bool stopRequested() const;
};

#undef PM_BM13XX_PROTECTED

} // namespace PMAsic
