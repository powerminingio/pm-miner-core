// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_interface.h
 * @brief ASIC Driver Interface
 *
 * Abstract interface that all ASIC drivers must implement. Provides
 * standardized access to Bitcoin mining ASICs.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMAsic
{

/// NVS key of the diagnostic init-sequence variant the composition root hands
/// to IAsicDriver::setInitVariant() at boot (0 = the shipped sequence). The
/// gateway writes it; it applies on the next boot. Stored on devices: never changes.
inline constexpr const char *NVS_KEY_ASIC_INIT_MASK = "asic_init_mask";

/// Maximum job ID string length retained end-to-end for submitShare().
static constexpr size_t kMaxJobIdStringLength = 128;
/// Optional per-work context sizes used by drivers that must rebuild merkle at dispatch time.
static constexpr size_t kWorkCoinbasePrefixMax = 288;
static constexpr size_t kWorkCoinbaseSuffixMax = 256;
static constexpr size_t kWorkMerkleBranchMax = 16;
/// Largest coinbase suffix offered through MiningWork::coinbase_suffix_ext (big-payout pools)
static constexpr size_t kWorkCoinbaseSuffixExtMax = 32768;

/**
 * @brief Mining work structure
 *
 * Represents a single unit of mining work from the pool.
 */
struct MiningWork
{
    uint8_t midstate[32];                   ///< SHA256 midstate (first 64 bytes of header)
    uint8_t data[12];                       ///< Remaining header data (bytes 64-75, nonce excluded)
    uint8_t target[32];                     ///< Target difficulty (from nbits)
    uint8_t prevhash[32];                   ///< Previous block hash (block header byte order)
    uint8_t merkle_root[32];                ///< Merkle root (natural SHA256 output byte order)
    uint32_t version;                       ///< Block version
    uint32_t job_id;                        ///< Numeric job ID (hash of pool string)
    uint32_t ntime;                         ///< Block timestamp
    uint32_t nbits;                         ///< Difficulty bits (compact target)
    double pool_difficulty;                 ///< Pool difficulty (may be fractional)
    uint32_t version_mask;                  ///< Version rolling mask (0 = disabled)
    char job_id_str[kMaxJobIdStringLength]; ///< Original job ID string from pool
    uint8_t extranonce2[32];                ///< Extranonce2 value used for this work
    uint8_t extranonce2_len;                ///< Extranonce2 length in bytes (1-32)
    bool rebuild_context_valid;             ///< True when rebuild context below is populated
    uint16_t coinbase_prefix_len;           ///< Length of coinbase prefix bytes
    uint16_t coinbase_suffix_len;           ///< Length of coinbase suffix bytes
    uint8_t merkle_branch_count;            ///< Number of valid merkle branches
    uint8_t coinbase_prefix[kWorkCoinbasePrefixMax]; ///< coinb1 || extranonce1 bytes
    uint8_t coinbase_suffix[kWorkCoinbaseSuffixMax]; ///< coinb2 bytes
    uint8_t merkle_branches[kWorkMerkleBranchMax][32]; ///< Merkle branches (raw 32-byte hashes)
    /// A coinbase suffix too long for coinbase_suffix (OCEAN-style payouts), with the
    /// prefix and branches above filled but rebuild_context_valid false. It sits in the pool
    /// client's storage and is only good while that job is current, so a driver that wants
    /// to rebuild the merkle root copies it and checks the copy against merkle_root first.
    const uint8_t *coinbase_suffix_ext;
    uint32_t coinbase_suffix_ext_len; ///< Bytes at coinbase_suffix_ext (0 = none)
};

/**
 * @brief Mining result structure
 *
 * Represents a valid nonce found by the ASIC.
 */
struct MiningResult
{
    uint32_t nonce;                         ///< Found nonce
    uint32_t job_id;                        ///< Numeric job ID (chip-internal or hash)
    uint32_t ntime;                         ///< Block timestamp from the job
    uint8_t extranonce2[32];                ///< Extranonce2 value used
    uint8_t extranonce2_len;                ///< Extranonce2 length in bytes (1-32)
    uint16_t chip_id;                       ///< Chip that found the nonce (up to 10 bits)
    uint16_t version_bits;                  ///< Rolled version bits from ASIC (0 if no rolling)
    uint32_t version_mask;                  ///< Rolling mask of the hit's work (set by the coordinator for submit)
    uint32_t difficulty;                    ///< Nonce difficulty
    uint64_t timestamp_ms;                  ///< Timestamp when found
    char job_id_str[kMaxJobIdStringLength]; ///< Original job ID string (for mining.submit)
    bool dispatch_header_valid;             ///< True when dispatch_header80 contains source header bytes
    uint8_t dispatch_header80[80];          ///< Header bytes captured at dispatch (nonce field as dispatched)
    bool nonce_entry_valid;                 ///< True when nonce_entry_raw contains ASIC nonce slot bytes
    uint8_t nonce_entry_raw[10];            ///< Raw 10-byte nonce slot payload as read from ASIC FIFO
};

/**
 * @brief ASIC status
 */
enum class AsicStatus
{
    UNINITIALIZED,
    INITIALIZING,
    IDLE,
    MINING,
    ERROR,
    OVERHEAT
};

/**
 * @brief ASIC statistics
 */
struct AsicStats
{
    uint64_t hashrate;        ///< Current hashrate (H/s)
    uint64_t total_hashes;    ///< Total hashes computed
    uint32_t valid_nonces;    ///< Valid nonces found
    uint32_t hardware_errors; ///< Hardware error count
    float avg_chip_temp;      ///< Average chip temperature (°C)
    uint32_t uptime_sec;      ///< Uptime in seconds
};

/**
 * @brief Power sequencing requirement
 *
 * Declares when the voltage regulator must be enabled relative to
 * ASIC initialization. The system init orchestrator queries this
 * to determine the correct VR/ASIC startup order.
 */
enum class PowerSequence
{
    VR_BEFORE_INIT, ///< VR must be enabled before ASIC initialize() (e.g., BM1370)
    VR_AFTER_INIT   ///< VR must be enabled after ASIC initialize(), before start()
};

/**
 * @brief ASIC Driver Interface
 *
 * All ASIC drivers must implement this interface to be compatible
 * with the PM-Miner framework.
 */
class IAsicDriver : public PMCore::IComponent
{
  public:
    virtual ~IAsicDriver() = default;

    // ===== Configuration =====

    /**
     * @brief Set ASIC core frequency
     *
     * @param freq_mhz Frequency in MHz
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t setFrequency(uint32_t freq_mhz) = 0;

    /**
     * @brief Get current frequency
     * @return Frequency in MHz
     */
    virtual uint32_t getFrequency() const = 0;

    // ===== Work Management =====

    /**
     * @brief Submit work to ASIC
     *
     * @param work Pointer to work structure
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t submitWork(const MiningWork *work) = 0;

    /**
     * @brief Poll for mining results
     *
     * Non-blocking call to check for completed work.
     *
     * @param result Pointer to result structure
     * @param timeout_ms Timeout in milliseconds
     * @return ESP_OK if result available, ESP_ERR_TIMEOUT if none, error otherwise
     */
    virtual esp_err_t pollResults(MiningResult *result, uint32_t timeout_ms = 0) = 0;

    /**
     * @brief Flush all pending work
     *
     * Clears work queue when job changes.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t flushWork() = 0;

    // ===== Status & Monitoring =====

    /**
     * @brief Get ASIC status
     * @return Current ASIC status
     */
    virtual AsicStatus getStatus() const = 0;

    /**
     * @brief Get current hashrate
     * @return Hashrate in H/s
     */
    virtual uint64_t getHashrate() const = 0;

    /**
     * @brief Get result queue occupancy (0-100%)
     *
     * For queued driver wrappers, returns how full the host-side result queue
     * is. This is useful for backpressure control (e.g., adapting ASIC hit
     * difficulty to avoid overflow).
     *
     * Drivers without an internal result queue may return 0.
     *
     * @return Queue occupancy percentage [0, 100]
     */
    virtual uint8_t getResultQueueOccupancyPercent() const
    {
        return 0U;
    }

    /// Host-side transport counters of a queued driver wrapper.
    struct TransportHealth
    {
        uint32_t command_timeouts;      ///< Commands that timed out, total
        uint32_t consecutive_timeouts;  ///< Since the last command that completed
        uint32_t results_dropped;       ///< Results lost to a full result queue, total
    };

    /**
     * @brief Command-queue health, for wrappers that have one
     *
     * @return false for plain drivers, which have no host-side queue
     */
    virtual bool getTransportHealth(TransportHealth *out) const
    {
        (void)out;
        return false;
    }

    /**
     * @brief Get statistics
     *
     * @param stats Pointer to statistics structure
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t getStatistics(AsicStats *stats) const = 0;

    /**
     * @brief Get chip temperature
     *
     * @param chip_index Chip index (0-based)
     * @return Temperature in °C, negative on error
     */
    virtual float getChipTemperature(uint8_t chip_index) const = 0;

    /**
     * @brief Whether getChipTemperature() can ever return a reading
     *
     * False for chips whose on-die readout this firmware does not implement
     * (BM13xx): no ASIC temperature sensor is registered for them, so it can
     * neither count as failed nor stand in for a real one.
     */
    virtual bool hasOnDieTemperatureSensor() const
    {
        return true;
    }

    /**
     * @brief Whether reset() is a hardware reset (a reset pin)
     *
     * Without one stop() and reset() only switch the chip to config mode: on a live rail that drops
     * its whole load at once and trips the regulator's over-voltage protection. The coordinator
     * cycles the rail for such chips instead.
     */
    virtual bool hasHardwareReset() const
    {
        return true;
    }

    /**
     * @brief Drive the control pins to their idle (non-hashing) level before the hash rail
     *        first powers up
     *
     * Called once at boot, before the regulator starts. Default: nothing to do.
     */
    virtual esp_err_t preparePinsBeforePower()
    {
        return ESP_OK;
    }

    /**
     * @brief Refresh driver's cached chip temperature values
     *
     * Drivers that expose on-die temperatures via live bus transactions should
     * override this so AsicCommandQueue can refresh caches from its single
     * UART-owner task. Default implementation is a no-op.
     *
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED when unimplemented
     */
    virtual esp_err_t readAndCacheTemperatures()
    {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief How often AsicCommandQueue calls readAndCacheTemperatures() while the chip
     *        has no work (results are not being polled)
     *
     * A driver whose cached temperature goes stale sooner than this (A3197: 3 s per
     * chip) returns a shorter interval, or the thermal controller sees no reading
     * whenever the pool is down.
     */
    virtual uint32_t idleTemperatureRefreshIntervalMs() const
    {
        return 10000U;
    }

    /**
     * @brief Get chip core voltage telemetry
     *
     * Returns on-die voltage telemetry (Volts) when supported.
     *
     * @param chip_index Chip index (0-based)
     * @return Voltage in Volts, negative on error/unavailable
     */
    virtual float getChipVoltage(uint8_t chip_index) const
    {
        (void)chip_index;
        return -1.0f;
    }

    /**
     * @brief Refresh driver's cached chip voltage telemetry values
     *
     * Drivers that expose on-die voltage sensors via live bus transactions
     * should override this so AsicCommandQueue can refresh caches from its
     * single UART-owner task. Default implementation is a no-op.
     *
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED when unimplemented
     */
    virtual esp_err_t readAndCacheVoltages()
    {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Boot-time diagnostics for one chip
     *
     * Instrumentation for chips that can come up in a degraded state. All
     * fields are optional; the *_valid flags say which were actually read.
     */
    struct BootDiagnostics
    {
        uint32_t pll_expected = 0U;      ///< Encoding the driver intended to program
        uint32_t pll_readback = 0U;      ///< What the chip reports back
        bool pll_valid = false;          ///< Readback succeeded
        uint32_t core_register = 0U;     ///< CORE_REGISTER readback, if supported
        bool core_valid = false;
        uint32_t init_mask = 0U;         ///< Init-sequence variant actually applied
        uint32_t domain_delta[4] = {};   ///< Per-domain counter deltas over the window
        uint32_t domain_window_ms = 0U;
        bool domain_valid = false;
    };

    /**
     * @brief Read boot diagnostics for a chip
     *
     * @return false when the driver does not implement them (the default)
     */
    virtual bool getBootDiagnostics(uint8_t chip_index, BootDiagnostics *out) const
    {
        (void)chip_index;
        (void)out;
        return false;
    }

    /**
     * @brief Select an alternative init sequence, applied on the next initialize()
     *
     * Diagnostic hook for drivers whose documented init order differs from what
     * they implement. Meaning of the bits is driver-specific.
     *
     * @return ESP_ERR_NOT_SUPPORTED when the driver has no variants
     */
    virtual esp_err_t setInitVariant(uint32_t mask)
    {
        (void)mask;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Get chip quality factor
     *
     * Returns a normalized quality factor in range [0.0, 1.0], where
     * 1.0 means all generated hits are true hits. Returns negative when
     * unavailable.
     *
     * @param chip_index Chip index (0-based)
     * @return Quality factor [0.0, 1.0], negative on error/unavailable
     */
    virtual float getChipQuality(uint8_t chip_index) const
    {
        (void)chip_index;
        return -1.0f;
    }

    /**
     * @brief Core groups per clock lane, for a chip that runs its core groups on several
     *        PLLs at once
     *
     * @param chip_index      Chip index (0-based)
     * @param groups_per_lane Filled lowest lane first
     * @param max_lanes       Room in groups_per_lane
     * @return Lanes filled; 0 when the chip has no lanes or no reading yet
     */
    virtual uint8_t getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                                      uint8_t max_lanes) const
    {
        (void)chip_index;
        (void)groups_per_lane;
        (void)max_lanes;
        return 0U;
    }

    /**
     * @brief Report the host-validated outcome of one reported nonce
     *
     * A chip only reports a nonce once it believes the hash cleared the ticket
     * mask, and the host re-hashes every one of them, so a nonce whose
     * achieved difficulty falls below the ASIC's own ticket difficulty is a
     * hardware error by definition. This is the per-chip error signal for
     * silicon whose error registers cannot be trusted; drivers with a
     * dependable on-chip counter ignore it.
     *
     * @param chip_index Chip that reported the nonce (0-based)
     * @param achieved_difficulty Difficulty of the host re-hash
     */
    virtual void recordNonceOutcome(uint8_t chip_index, uint32_t achieved_difficulty)
    {
        (void)chip_index;
        (void)achieved_difficulty;
    }

    /**
     * @brief Get number of chips
     * @return Chip count
     */
    virtual uint8_t getChipCount() const = 0;

    /**
     * @brief Chips the board declares on this chain
     *
     * Compared with getChipCount() after initialize() to report missing chips.
     *
     * @return Declared count; 0 when the driver does not know (no check)
     */
    virtual uint8_t getDeclaredChipCount() const
    {
        return 0U;
    }

    // ===== Identification =====

    /**
     * @brief Get chip model string
     * @return Chip model (e.g., "BM1370")
     */
    virtual const char *getChipModel() const = 0;

    /**
     * @brief Get driver version
     * @return Driver version string
     */
    virtual const char *getDriverVersion() const = 0;

    /**
     * @brief Get hardware revision
     * @return Hardware revision string
     */
    virtual const char *getHardwareRevision() const = 0;

    // ===== Difficulty & Version Rolling =====

    /**
     * @brief Set ASIC-level difficulty filter (ticket mask)
     *
     * Configures the ASIC to only report nonces meeting minimum difficulty,
     * reducing UART traffic. Default no-op for ASICs without ticket filtering.
     *
     * @param difficulty Pool difficulty
     * @return ESP_OK on success
     */
    virtual esp_err_t setDifficultyMask(uint32_t difficulty)
    {
        (void)difficulty;
        return ESP_OK;
    }

    /**
     * @brief Set version rolling mask
     *
     * Configures which bits of the block version the ASIC may modify.
     * Default no-op for ASICs without version rolling support.
     *
     * @param mask Bitmask of mutable version bits (0 = disabled)
     * @return ESP_OK on success
     */
    virtual esp_err_t setVersionMask(uint32_t mask)
    {
        (void)mask;
        return ESP_OK;
    }

    // ===== Power Sequencing =====

    /**
     * @brief Get required power sequence
     *
     * Returns whether the VR must be enabled before or after ASIC
     * initialization. Default: VR_BEFORE_INIT (most ASICs).
     *
     * @return Required power sequence
     */
    virtual PowerSequence getPowerSequence() const
    {
        return PowerSequence::VR_BEFORE_INIT;
    }

    /**
     * @brief Whether frequency changes require VR output power cycling
     *
     * When true, the DVFS system will disable VR output before
     * reconfiguring the ASIC PLL, then re-enable afterward.
     * Default: false (standard DVFS voltage adjustment).
     *
     * @return true if VR must be disabled/re-enabled around frequency changes
     */
    virtual bool requiresVrCycleOnFreqChange() const
    {
        return false;
    }

    /**
     * @brief Whether the ASIC requires periodic hard-reset maintenance
     *
     * Some ASIC families can degrade over long runtimes and require
     * periodic restart/reset sequencing to recover stable behavior.
     *
     * @return true when periodic maintenance reset is required
     */
    virtual bool requiresPeriodicMaintenanceReset() const
    {
        return false;
    }

    /**
     * @brief Periodic hard-reset interval in milliseconds
     *
     * Meaningful only when requiresPeriodicMaintenanceReset() is true.
     *
     * @return Interval in milliseconds (0 when disabled/unused)
     */
    virtual uint32_t getPeriodicMaintenanceIntervalMs() const
    {
        return 0U;
    }

    /**
     * @brief Whether the hash rail may be dropped while the pool sends no work
     *
     * The no-work gate quiesces the chips and cycles the rail; it is only worth
     * it when the re-arm reliably comes back at full rate. Declared per driver
     * (manifest `no_work_hash_gate`). The network-loss gate is not affected.
     *
     * @return true when this ASIC family tolerates the no-work gate
     */
    virtual bool allowsNoWorkHashGate() const
    {
        return false;
    }

    /**
     * @brief Expected hashrate at the running clock, for the ASIC watchdog
     *
     * Small cores x running MHz x detected chips. The watchdog flags a chain
     * that stays below 70 % of it (docs/ERROR_HANDLING.md, ASIC).
     *
     * @return H/s, or 0 when unknown (the board declares no small_core_count);
     *         the low-hashrate check is then off
     */
    virtual uint64_t getNominalHashrate() const
    {
        return 0U;
    }

    /**
     * @brief Smallest clock change worth making while the fan tune moves this chip's clock
     *
     * @return MHz; 0 (the default) when the chip's clock must not be tuned at runtime
     */
    virtual uint32_t getClockTuneStepMhz() const
    {
        return 0U;
    }

    /**
     * @brief Whether a chip gets work and has returned no good hash for a while
     *
     * For a chip family that can tell in seconds (its own hash counters); AsicHealthMonitor
     * then re-initialises the chain instead of waiting for its ten-minute windows.
     *
     * @return false (the default) when hashing, idle or unknown
     */
    virtual bool hasStoppedHashing() const
    {
        return false;
    }

    /**
     * @brief Whether a reset and re-init without a rail cycle can bring a slow chip back
     *
     * False makes the recovery ladder start with a rail cycle (BM1373: its
     * 350 MHz low-rate state survives anything short of a power cycle).
     */
    virtual bool softResetRecoversDegradedState() const
    {
        return true;
    }

    /**
     * @brief How often the host should hand this ASIC a fresh job template
     *
     * BM13xx parts exhaust a job's search space once they have swept the full
     * version-rolling range; past that they re-walk ground already searched,
     * burning power without producing new nonce hits. Drivers whose silicon
     * has such a bound report it here.
     *
     * @return Interval in milliseconds, or 0 for "no preference" - the caller
     *         then applies its own shared default.
     */
    virtual uint32_t getWorkRotationIntervalMs() const
    {
        return 0U;
    }

    // ===== Work-Dispatch Model =====
    //
    // How the host feeds this ASIC family. Each query owns exactly one host
    // behaviour and defaults to the queued/rolling (BM13xx) model; drivers
    // implementing a reference direct-dispatch flow (A3197) override the ones
    // that differ. Deliberately small orthogonal queries rather than one mode
    // enum: the behaviours vary independently across families.

    /**
     * @brief Whether the host prefills and tops up a work queue
     *
     * false: the driver pulls work itself at dispatch time; the host must
     * neither prefill the work queue on new pool work nor top it up from the
     * result loop (doing so wastes UART traffic and can clash with the
     * driver's own dispatch state).
     */
    virtual bool wantsHostWorkQueue() const
    {
        return true;
    }

    /**
     * @brief Whether the host calls flushWork() when the pool job changes
     *
     * false: the driver's own dispatch supersedes stale jobs; an external
     * flush corrupts its in-flight state.
     */
    virtual bool wantsFlushOnJobChange() const
    {
        return true;
    }

    /**
     * @brief Whether the host re-pushes the version mask on a refresh timer
     *
     * false: version lanes are written only when the mask actually changes
     * (reference direct-dispatch semantics).
     */
    virtual bool wantsPeriodicVersionMaskRefresh() const
    {
        return true;
    }

    /**
     * @brief Whether host-side hit-difficulty autotune applies
     *
     * false: the driver manages its own hit rate; the host must not adjust
     * the difficulty mask behind its back.
     */
    virtual bool supportsHitDifficultyAutotune() const
    {
        return true;
    }

    /**
     * @brief Whether the host rotates the job template on nonce exhaustion
     *
     * false: the chip walks its own search space; host-side rotation is
     * wasted UART traffic. Orthogonal to getWorkRotationIntervalMs(), which
     * tunes the interval when rotation is on.
     */
    virtual bool wantsHostWorkRotation() const
    {
        return true;
    }

    /**
     * @brief Fixed result-poll period the dispatch task must honour
     *
     * @return Period in milliseconds, or 0 for the coordinator's default
     *         cadence. A chip that reports hits only through tight polling
     *         returns its required period here.
     */
    virtual uint32_t getResultPollPeriodMs() const
    {
        return 0U;
    }

    // ===== Diagnostics =====

    /**
     * @brief Log diagnostic hit/error counters
     *
     * Reads ASIC-internal counters (hit counts, dropped hits, etc.)
     * and logs them. Default no-op; override in drivers with counter registers.
     */
    virtual void logDiagnostics()
    {
    }

    /**
     * @brief Bind the owning command queue's stop request
     *
     * Multi-second loops of UART transactions (the BM13xx PLL ramp, a self-test poll) check it
     * between transactions and give up with ESP_ERR_INVALID_STATE, so a stop does not wait them
     * out. The command queue binds it while its processor task runs; nullptr unbinds. Default:
     * ignored.
     */
    virtual void bindStopRequest(const std::atomic<bool> *stop_requested)
    {
        (void)stop_requested;
    }

    /**
     * @brief Run self-test
     *
     * Performs ASIC self-test to verify functionality.
     *
     * @return ESP_OK if test passed, error code otherwise
     */
    virtual esp_err_t selfTest() = 0;

    /**
     * @brief Reset ASIC
     *
     * Performs hardware reset of ASIC.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t reset() = 0;
};

} // namespace PMAsic
