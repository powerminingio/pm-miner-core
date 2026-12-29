// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pmbus_vr_driver.h
 * @brief Shared PMBus voltage-regulator driver helpers
 *
 * Provides common I2C/PMBus register access primitives for PMBus-backed
 * voltage regulators. Chip-specific drivers inherit this class and implement
 * device behavior on top.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "voltage_regulator/vr_interface.h"
#include "core/generated/board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pm_hal/i2c_bus.h"
#include <cstddef>
#include <cstdint>

namespace PMVoltageRegulator
{

/// PMBus drivers report the interface-level transport counters directly.
using PMBusBusStats = VRTransportStats;

/**
 * @brief One consistent sample of a regulator's telemetry registers.
 *
 * All fields come from a single refresh pass, so a caller reading voltage and
 * current sees the same instant. Reading each register on demand instead put
 * every unsynchronised consumer on the bus independently.
 */
struct PMBusTelemetry
{
    float vin_v = -1.0f;
    float vout_v = -1.0f;
    float iout_a = -1.0f;
    float pin_w = -1.0f;
    float pout_w = -1.0f;
    float temp_c = -1.0f;
    uint16_t status_word = 0U;
    bool status_word_valid = false;
    TickType_t sampled_at = 0;
    bool valid = false;
};

class PMBusVRDriver : public IVoltageRegulator
{
  public:
    /// Age at which a cached sample is refreshed on the next read
    static constexpr uint32_t K_TELEMETRY_CACHE_MS = 500U;
    /// Age at which a cached sample stops being reported at all
    static constexpr uint32_t K_TELEMETRY_STALE_MS = 3000U;

    /**
     * @brief Snapshot of this device's bus health counters
     */
    const PMBusBusStats &getBusStats() const
    {
        return stats_;
    }

    bool getTransportStats(VRTransportStats *out) const override
    {
        if (out == nullptr)
        {
            return false;
        }
        *out = stats_;
        return true;
    }

    /**
     * @brief Clear the bus health counters
     */
    void resetBusStats() const;

    void logHealthSummary() const override
    {
        logBusStatsSummary();
    }

    // ===== State every PMBus driver serves the same way =====
    //
    // The drivers write status_, fault_flags_, running_, output_enabled_ and
    // target_voltage_mv_; these getters read them, or the shared telemetry
    // sample. A driver overrides only what its part does differently.

    const char *getName() const override;
    bool isRunning() const override;
    bool isEnabled() const override;
    /// Configured target voltage in millivolts
    uint32_t getVoltage() const override;

    // Telemetry getters read one cached sample; -1.0f when no valid sample exists.
    float getInputVoltage() const override;
    float getOutputVoltage() const override;
    float getOutputCurrent() const override;
    float getOutputPower() const override;
    float getTemperature() const override;

    bool isFaulted() const override;
    /// Fault flags decoded by the latest refresh (refreshed first when stale)
    uint16_t getFaults() const override;
    /// Status decoded by the latest refresh (refreshed first when stale)
    VRStatus getStatus() const override;

  protected:
    explicit PMBusVRDriver(const BoardConfig::VRConfig &config, const char *log_tag);
    ~PMBusVRDriver() override;

    esp_err_t connectI2CBus(uint8_t min_address = 0x08U, uint8_t max_address = 0x77U);
    void disconnectI2CBus();

    esp_err_t configureEnablePin(gpio_mode_t mode, uint32_t initial_level);

    /// Shortest time a driver keeps its rail off before it comes back. Re-enabled a few hundred
    /// milliseconds after an off, an A3197 comes up half-retained and its first init trips the
    /// regulator's over-voltage fault.
    static constexpr uint32_t K_MIN_RAIL_OFF_MS = 2000U;
    /// First thing in a driver's enable(): hold the rail off until K_MIN_RAIL_OFF_MS is over.
    /// Counts from rail_off_since_us_, which the driver sets in initialize() and disable().
    void waitForMinimumOffTime() const;

    esp_err_t writeRegister8(uint8_t reg, uint8_t value) const;
    esp_err_t writeRegister16(uint8_t reg, uint16_t value) const;
    esp_err_t readRegister8(uint8_t reg, uint8_t *value) const;
    esp_err_t readRegister16(uint8_t reg, uint16_t *value) const;
    esp_err_t sendCommand(uint8_t cmd) const;
    esp_err_t readBlock(uint8_t reg, uint8_t *buf, size_t buf_len, size_t *out_len) const;

    static float linear11ToFloat(uint16_t value);
    static uint16_t floatToLinear11(float value);
    static uint16_t floatToLinear11(float value, int fixed_exponent);

    esp_err_t reconnectI2CBus();
    esp_err_t writeWithRecovery(const uint8_t *data, size_t size) const;
    esp_err_t writeReadWithRecovery(const uint8_t *write_data, size_t write_size, uint8_t *read_data,
                                    size_t read_size) const;
    esp_err_t recoverInvalidState(const char *operation, uint8_t reg_hint) const;

    /**
     * @brief Escalating recovery after a transaction exhausted its retries
     *
     * Re-adding the device handle cannot free a bus wedged by a peripheral
     * holding SDA low, so sustained failure escalates to a full bus reset and
     * then a presence check before the caller gives up.
     *
     * @param operation Human-readable operation name for logging
     * @return ESP_OK if the device answered after recovery
     */
    esp_err_t escalateRecovery(const char *operation) const;

    /**
     * @brief Presence check that a half-wedged part cannot pass
     *
     * An address ACK is not enough: after an ESP-only reset the SiC450 has
     * ACKed its address while every register read failed. This needs the
     * probe and one plain STATUS_CML read (no retries, no recovery) to succeed.
     *
     * @return ESP_OK if the device ACKs and returns a register
     */
    esp_err_t checkDeviceResponds() const;

    /**
     * @brief RAII guard that suppresses the recovery ladder.
     *
     * Device validation wraps its own retry loop around writeReadWithRecovery,
     * so an absent or unpowered regulator would otherwise cross the escalation
     * threshold repeatedly and reset a bus shared with the display, fan and
     * temperature controllers — during boot, before anything depends on it.
     * Retries and counters still apply; only the ladder is held off.
     */
    class EscalationGuard
    {
      public:
        explicit EscalationGuard(const PMBusVRDriver *driver) : driver_(driver)
        {
            driver_->suppress_escalation_ = true;
        }
        ~EscalationGuard()
        {
            driver_->suppress_escalation_ = false;
            driver_->consecutive_failures_ = 0U;
        }
        EscalationGuard(const EscalationGuard &) = delete;
        EscalationGuard &operator=(const EscalationGuard &) = delete;

      private:
        const PMBusVRDriver *driver_;
    };

    /**
     * @brief Read STATUS_CML once to classify a communication failure
     *
     * A non-zero result means the device received the transfer and rejected it
     * (bad command, bad data, PEC mismatch); zero points at line-level noise or
     * an address NACK. Result is stored in PMBusBusStats::last_status_cml.
     * Re-entry is suppressed so the diagnostic read cannot recurse.
     *
     * This is strictly read-only — it must never clear faults.
     *
     * STATUS_CML is a device-level register, not a rail-level one, so it needs
     * no PAGE selection: TPS53679 reads it unpaged too, and annotates only
     * CLEAR_FAULTS and STATUS_WORD as paged. Left virtual so a part that does
     * page this register can override rather than get a wrong answer silently.
     */
    virtual void captureCommunicationFault() const;

    /// How long after a failed transaction the transport still counts as unhealthy
    static constexpr uint32_t K_COMM_FAULT_WINDOW_MS = 10000U;

    /**
     * @brief Whether the transport has failed recently.
     *
     * PMBus CML bits latch until CLEAR_FAULTS, so a single historical glitch
     * would otherwise pin VRFault::COMMUNICATION on forever. Drivers gate the
     * fault on this so it follows the live health of the bus.
     *
     * Deliberately a time window rather than `consecutive_failures_ > 0`: that
     * counter resets on the first success, and the very read that observes the
     * CML bit is itself a success, so an instantaneous check could never fire.
     */
    bool recentCommunicationFailure() const;

    /**
     * @brief Emit a one-line summary of the bus health counters
     *
     * Logged at INFO so it survives the production log level. Intended to be
     * called once per stats cycle rather than per transaction.
     */
    void logBusStatsSummary() const;

    // ===== Cached telemetry =====
    //
    // Every consumer (display, thermal loop, gateway, stats task, mining
    // coordinator) shares one sample instead of issuing its own reads, and the
    // driver mutex makes multi-transaction sequences atomic against each other.

    /// Take the driver mutex; returns false if it could not be acquired
    bool lock() const;
    void unlock() const;

    /**
     * @brief Read every telemetry register in one pass.
     *
     * Called with @ref lock held. Implementations decode into telemetry_,
     * range-check via @ref acceptReading, and set status_word/status_word_valid.
     */
    virtual esp_err_t refreshTelemetryLocked() const = 0;

    /// Refresh the cache if the last attempt is older than K_TELEMETRY_CACHE_MS. Lock held.
    void ensureFreshTelemetryLocked() const;

    /// Drop the cached sample so the next read resamples immediately. Lock held.
    void invalidateTelemetryLocked() const;

    /// Copy of the cached sample taken under the lock, refreshed if stale
    PMBusTelemetry sampleTelemetry() const;

    /**
     * @brief Accept a decoded reading only if it is physically possible.
     *
     * A corrupted read that still ACKs decodes to a plausible-looking float and
     * would otherwise flow straight into thermal and power control. Rejected
     * samples are counted and leave the previous good value in place.
     *
     * @param value Decoded reading
     * @param min_value Lowest accepted value, inclusive
     * @param max_value Highest accepted value, inclusive
     * @param out Destination, left untouched when the reading is rejected
     * @return true when the reading was accepted
     */
    bool acceptReading(float value, float min_value, float max_value, float *out) const;

    /// Injected VR_COMM_LOST: count a failed transaction and report it (bench only).
    bool injectedTransportFailure() const;
    /// Injected bits for an 8-bit STATUS_* register (bench only).
    static uint8_t injectedStatusBits8(uint8_t reg);
    /// Fold injected faults into a 16-bit read: STATUS_WORD bits, READ_VIN (bench only).
    void applyInjectedRead16(uint8_t reg, uint16_t *value) const;

    void logTransactionFailure(const char *operation, uint8_t reg, size_t write_size,
                               size_t read_size, uint32_t attempt, esp_err_t err) const;
    void logTransactionRecovery(const char *operation, uint8_t reg, size_t write_size,
                                size_t read_size, uint32_t failed_attempts,
                                uint32_t success_attempt) const;
    void logTransactionExhausted(const char *operation, uint8_t reg, size_t write_size,
                                 size_t read_size, uint32_t failed_attempts,
                                 esp_err_t final_error) const;

    BoardConfig::VRConfig config_;
    PMHAL::I2CBus *i2c_bus_ = nullptr;
    i2c_master_dev_handle_t dev_handle_ = nullptr;
    const char *log_tag_;
    uint8_t min_i2c_address_ = 0x08U;
    uint8_t max_i2c_address_ = 0x77U;

    // Driver state. status_ and fault_flags_ are mutable because getStatus()/
    // getFaults() are const by the IVoltageRegulator contract but refresh
    // fault state from the device.
    mutable VRStatus status_ = VRStatus::UNINITIALIZED;
    mutable uint16_t fault_flags_ = 0U;
    bool running_ = false;
    bool output_enabled_ = false;
    /// When the output last went off (esp_timer us); -1 before initialize().
    int64_t rail_off_since_us_ = -1;
    uint32_t target_voltage_mv_ = 0U;

    mutable PMBusTelemetry telemetry_ = {};
    mutable TickType_t last_refresh_tick_ = 0;
    mutable bool refresh_attempted_ = false;
    mutable SemaphoreHandle_t mutex_ = nullptr;
    mutable StaticSemaphore_t mutex_storage_ = {};

    // Transaction bookkeeping. Mutable because the register accessors are const
    // by contract and are called from const telemetry getters.
    mutable PMBusBusStats stats_ = {};
    mutable uint32_t consecutive_failures_ = 0U;
    mutable bool capturing_cml_ = false;
    mutable bool suppress_escalation_ = false;
    mutable TickType_t last_failure_tick_ = 0;
    mutable bool had_failure_ = false;
    mutable TickType_t last_recovery_log_tick_ = 0;
    mutable TickType_t last_exhausted_log_tick_ = 0;
    mutable TickType_t last_cml_capture_tick_ = 0;
    mutable uint32_t suppressed_recovery_logs_ = 0U;
    mutable uint32_t suppressed_exhausted_logs_ = 0U;
};

} // namespace PMVoltageRegulator
