// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file vr_interface.h
 * @brief Voltage Regulator Driver Interface
 *
 * Abstract interface that all voltage regulator drivers must implement.
 * Provides standardized access to PMBus-based and other voltage regulators
 * used in Bitcoin mining hardware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include <cstdint>

namespace PMVoltageRegulator
{

using PowerGoodRecoveryCallback = esp_err_t (*)(void *ctx);

/**
 * @brief Voltage regulator status
 */
enum class VRStatus
{
    UNINITIALIZED, ///< Driver not yet initialized
    INITIALIZING,  ///< Driver is initializing
    READY,         ///< Initialized and ready (output may be disabled)
    ENABLED,       ///< Output is enabled and regulating
    FAULTED,       ///< Fault condition detected
    ERROR          ///< Communication or driver error
};

/**
 * @brief Voltage regulator fault flags
 */
enum class VRFault : uint16_t
{
    NONE = 0x0000,           ///< No faults
    OVER_VOLTAGE = 0x0001,   ///< Output voltage too high
    UNDER_VOLTAGE = 0x0002,  ///< Output voltage too low
    OVER_CURRENT = 0x0004,   ///< Output current exceeded limit
    OVER_TEMP = 0x0008,      ///< Temperature exceeded limit
    COMMUNICATION = 0x0010,  ///< I2C communication failure
    POWER_GOOD_LOST = 0x0020, ///< Power good signal lost
    /// Output current crossed the warning limit (STATUS_IOUT bit 5). Not a
    /// fault: the rail is still on. The governor backs off; nothing holds.
    OVER_CURRENT_WARN = 0x0040,
    /// Supply below the regulator's VIN_UV warning limit (STATUS_INPUT bit 5).
    INPUT_UV_WARN = 0x0080,
    /// Supply too low to run (STATUS_INPUT VIN_UV_FAULT or "off for low input").
    INPUT_UV_FAULT = 0x0100,
    /// Supply over voltage (STATUS_INPUT VIN_OV_FAULT).
    INPUT_OV = 0x0200
};

/// VRFault bits that never make the regulator FAULTED: warnings, and supply
/// conditions, which are not the regulator's fault and are held on their own.
static constexpr uint16_t kVrWarningFaultMask =
    static_cast<uint16_t>(static_cast<uint16_t>(VRFault::OVER_CURRENT_WARN) |
                          static_cast<uint16_t>(VRFault::INPUT_UV_WARN) |
                          static_cast<uint16_t>(VRFault::INPUT_UV_FAULT) |
                          static_cast<uint16_t>(VRFault::INPUT_OV));

/// The supply-side bits.
static constexpr uint16_t kVrInputFaultMask =
    static_cast<uint16_t>(static_cast<uint16_t>(VRFault::INPUT_UV_WARN) |
                          static_cast<uint16_t>(VRFault::INPUT_UV_FAULT) |
                          static_cast<uint16_t>(VRFault::INPUT_OV));

/// True when @p flags hold a real fault, not only warnings. A FAULTED driver
/// refuses start(), so a warning must never put it there.
inline bool vrFlagsHaveFault(uint16_t flags)
{
    return (flags & static_cast<uint16_t>(~kVrWarningFaultMask)) != 0U;
}

/**
 * @brief Cumulative health counters for a regulator's bus transport
 *
 * Counters are the primary diagnostic channel: on production builds
 * CONFIG_LOG_MAXIMUM_LEVEL is INFO, so per-transaction debug logging is
 * compiled out entirely. These survive and can be surfaced over the API.
 */
struct VRTransportStats
{
    uint32_t transactions;   ///< Transactions attempted
    uint32_t retried;        ///< Transactions that needed more than one attempt
    uint32_t recovered;      ///< Transactions that succeeded after a retry
    uint32_t failed;         ///< Transactions that exhausted every retry
    uint32_t contended;      ///< Attempts that lost the bus mutex to another task
    uint32_t reconnects;     ///< Device handle re-adds
    uint32_t bus_resets;     ///< Full bus resets
    uint32_t implausible;    ///< Telemetry samples rejected by range checks
    uint8_t last_status_cml; ///< STATUS_CML captured after the last exhaustion
    esp_err_t last_error;    ///< Last non-OK transaction error
};

/**
 * @brief Voltage Regulator Driver Interface
 *
 * All voltage regulator drivers must implement this interface to be
 * compatible with the PM-Miner framework. Extends IComponent for
 * lifecycle management through the ComponentRegistry.
 */
class IVoltageRegulator : public PMCore::IComponent
{
  public:
    virtual ~IVoltageRegulator() = default;

    // ===== Voltage Control =====

    /**
     * @brief Set output voltage
     *
     * Sets the target output voltage. The driver should validate the
     * voltage is within the configured min/max range.
     *
     * @param voltage_mv Target voltage in millivolts
     * @return ESP_OK on success, ESP_ERR_INVALID_ARG if out of range
     */
    virtual esp_err_t setVoltage(uint32_t voltage_mv) = 0;

    /**
     * @brief Whether this VR supports programmable voltage control
     *
     * GPIO-only regulators that only provide on/off should override this
     * to return false so DVFS and mining voltage paths can skip them.
     *
     * @return true when setVoltage()/getVoltage() are meaningful
     */
    virtual bool supportsVoltageControl() const
    {
        return true;
    }

    /**
     * @brief Smallest change setVoltage() makes to the output, in microvolts
     *
     * One VOUT_COMMAND or VID code. The voltage autotune steps the rail by this
     * much. 0: unknown, or the regulator cannot move its rail.
     */
    virtual uint32_t getVoltageStepUv() const
    {
        return 0U;
    }

    /**
     * @brief Whether disable() actually removes output power from the rail
     *
     * Deliberately separate from supportsVoltageControl(): the two are not
     * correlated, and in one case they invert. A regulator that only trims an
     * externally switched rail (a feedback-divider DAC, for example) reports
     * true from supportsVoltageControl() but its disable() moves the setpoint
     * rather than the power state. Conversely an enable-pin-only rail reports
     * false from supportsVoltageControl() while being a real power gate.
     *
     * Callers that need to de-energise a rail must use this predicate.
     *
     * @return true when disable() de-energises the output
     */
    virtual bool supportsOutputGating() const
    {
        return true;
    }

    /**
     * @brief Set optional voltage trim in device-specific steps
     *
     * Drivers that support programmable VID offset/trim can override this.
     * Unsupported drivers return ESP_ERR_NOT_SUPPORTED.
     *
     * @param trim_steps Signed trim steps in driver-defined LSB units
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t setVoltageTrimSteps(int32_t trim_steps)
    {
        (void)trim_steps;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Get configured target voltage
     *
     * Returns the currently configured target voltage, not the
     * actual measured output voltage.
     *
     * @return Target voltage in millivolts
     */
    virtual uint32_t getVoltage() const = 0;

    /**
     * @brief Get configured voltage trim steps
     *
     * @return Signed trim steps (0 when unsupported)
     */
    virtual int32_t getVoltageTrimSteps() const
    {
        return 0;
    }

    /**
     * @brief Get supported voltage-trim range in device-specific steps
     *
     * Drivers that support trim should report inclusive min/max limits so
     * callers advertise what the hardware can actually apply rather than a
     * generic protocol range.
     *
     * @param out_min_steps Output min trim steps
     * @param out_max_steps Output max trim steps
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t getVoltageTrimStepsRange(int32_t *out_min_steps,
                                               int32_t *out_max_steps) const
    {
        (void)out_min_steps;
        (void)out_max_steps;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Set switching frequency in kHz
     *
     * Drivers with programmable PWM switching frequency can override this.
     * Unsupported drivers return ESP_ERR_NOT_SUPPORTED.
     *
     * @param frequency_khz Target switching frequency in kHz
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t setSwitchingFrequencyKHz(uint32_t frequency_khz)
    {
        (void)frequency_khz;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Get configured switching frequency in kHz
     *
     * @return Switching frequency in kHz, or 0 when unsupported
     */
    virtual uint32_t getSwitchingFrequencyKHz() const
    {
        return 0U;
    }

    /**
     * @brief Get supported switching-frequency range in kHz
     *
     * Drivers that support programmable switching frequency should report
     * inclusive min/max limits through output pointers.
     *
     * @param out_min_khz Output min frequency in kHz
     * @param out_max_khz Output max frequency in kHz
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t getSwitchingFrequencyRangeKHz(uint32_t *out_min_khz,
                                                    uint32_t *out_max_khz) const
    {
        (void)out_min_khz;
        (void)out_max_khz;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Set VOUT slew rate in mV/us
     *
     * Drivers with programmable output voltage transition rate can override this.
     * Unsupported drivers return ESP_ERR_NOT_SUPPORTED.
     *
     * @param slew_rate_mv_per_us Target slew rate in millivolts per microsecond
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t setSlewRateMvPerUs(float slew_rate_mv_per_us)
    {
        (void)slew_rate_mv_per_us;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Get configured VOUT slew rate in mV/us
     *
     * @return Slew rate in mV/us, or 0.0f when unsupported
     */
    virtual float getSlewRateMvPerUs() const
    {
        return 0.0f;
    }

    /**
     * @brief Get supported VOUT slew-rate range in mV/us
     *
     * @param out_min_mv_per_us Output min slew rate
     * @param out_max_mv_per_us Output max slew rate
     * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED if unsupported
     */
    virtual esp_err_t getSlewRateRangeMvPerUs(float *out_min_mv_per_us,
                                              float *out_max_mv_per_us) const
    {
        (void)out_min_mv_per_us;
        (void)out_max_mv_per_us;
        return ESP_ERR_NOT_SUPPORTED;
    }

    // ===== Derived capability predicates (non-virtual) =====
    //
    // Implemented once in terms of the range queries above so a driver cannot
    // answer "supported" here while its range query says otherwise. These are
    // what callers (the gateway's availability JSON, system init) ask instead
    // of keeping platform-name lists.

    /// true when setVoltageTrimSteps() is meaningful on this device.
    bool hasVoltageTrim() const
    {
        int32_t min_steps = 0;
        int32_t max_steps = 0;
        return getVoltageTrimStepsRange(&min_steps, &max_steps) == ESP_OK;
    }

    /// true when setSwitchingFrequencyKHz() is meaningful on this device.
    bool hasSwitchingFrequencyControl() const
    {
        uint32_t min_khz = 0U;
        uint32_t max_khz = 0U;
        return getSwitchingFrequencyRangeKHz(&min_khz, &max_khz) == ESP_OK;
    }

    /// true when setSlewRateMvPerUs() is meaningful on this device.
    bool hasSlewRateControl() const
    {
        float min_mv_per_us = 0.0f;
        float max_mv_per_us = 0.0f;
        return getSlewRateRangeMvPerUs(&min_mv_per_us, &max_mv_per_us) == ESP_OK;
    }

    // ===== Device-fact queries =====

    /**
     * @brief Silicon default switching frequency, before any override
     *
     * For UIs that show "default" when no frequency has been persisted.
     *
     * @return kHz, or 0 when the device has no programmable switching
     *         frequency
     */
    virtual uint32_t getDefaultSwitchingFrequencyKHz() const
    {
        return 0U;
    }

    /**
     * @brief Programmed input over-voltage fault limit
     *
     * The value this driver wrote to its VIN_OV fault limit from board
     * config, for supervisors that watch the input rail.
     *
     * @return Volts, or negative when the device has no input-OV protection
     */
    virtual float getInputOverVoltageLimitV() const
    {
        return -1.0f;
    }

    /**
     * @brief How long the device may legitimately drop off its bus after a
     *        supply step
     *
     * A USB-PD renegotiation steps VBUS; some regulators brown out their
     * management interface for a while and come back on their own. The
     * supervisor must not count that window as a communication fault.
     *
     * @return Milliseconds of grace after a supply step; 0 when the device
     *         rides through supply steps
     */
    virtual uint32_t getSupplyStepBusGraceMs() const
    {
        return 0U;
    }

    /**
     * @brief Set output current limit
     *
     * @param current_ma Current limit in milliamps
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t setCurrentLimit(uint32_t current_ma) = 0;

    // ===== Output Control =====

    /**
     * @brief Enable voltage regulator output
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t enable() = 0;

    /**
     * @brief Disable voltage regulator output
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t disable() = 0;

    /**
     * @brief Check if output is enabled
     *
     * @return true if output is enabled, false otherwise
     */
    virtual bool isEnabled() const = 0;

    // ===== Telemetry =====

    /**
     * @brief Get measured input voltage
     *
     * Reads the input voltage supplied to the regulator when the device
     * exposes VIN telemetry.
     *
     * @return Measured input voltage in volts, negative if not supported
     */
    virtual float getInputVoltage() const
    {
        return -1.0f;
    }

    /**
     * @brief Get measured output voltage
     *
     * Reads the actual output voltage from the regulator's ADC.
     *
     * @return Measured output voltage in volts, negative on error
     */
    virtual float getOutputVoltage() const = 0;

    /**
     * @brief Does getOutputVoltage() return a measurement?
     *
     * Most drivers read VOUT back from the device (PMBus READ_VOUT) or report the -1.0f
     * "unavailable" sentinel, so callers can trust a non-negative return to be measured.
     * A driver whose part has no VOUT readback may instead echo its own setpoint, which is
     * indistinguishable from a measurement by value alone. Such a driver must override this
     * to false so consumers that specifically need a measured voltage -- the per-chip
     * "actual voltage" fallback in the gateway -- can skip it rather than present a
     * setpoint as a reading.
     *
     * @return true when getOutputVoltage() is a real measurement
     */
    virtual bool hasOutputVoltageTelemetry() const
    {
        return true;
    }

    /**
     * @brief Get measured output current
     *
     * Reads the actual output current from the regulator's current sense.
     *
     * @return Measured output current in amps, negative on error
     */
    virtual float getOutputCurrent() const = 0;

    /**
     * @brief Get regulator temperature
     *
     * Reads the internal temperature sensor of the regulator.
     *
     * @return Temperature in degrees Celsius, negative on error
     */
    virtual float getTemperature() const = 0;

    /**
     * @brief Get measured input power
     *
     * Returns input power in watts. Not all VRs support this —
     * requires both input voltage and input current sensing.
     *
     * @return Input power in watts, negative if not supported
     */
    virtual float getInputPower() const
    {
        return -1.0f;
    }

    /**
     * @brief Get measured output power
     *
     * Returns output power in watts. Default computes from
     * getOutputVoltage() * getOutputCurrent() if both are available.
     *
     * @return Output power in watts, negative on error
     */
    virtual float getOutputPower() const
    {
        float v = getOutputVoltage();
        float i = getOutputCurrent();
        if (v < 0.0f || i < 0.0f)
        {
            return -1.0f;
        }
        return v * i;
    }

    // ===== Fault Management =====

    /**
     * @brief Check if regulator is in fault state
     *
     * @return true if any fault is active
     */
    virtual bool isFaulted() const = 0;

    /**
     * @brief Get active fault flags
     *
     * @return Bitmask of active VRFault flags
     */
    virtual uint16_t getFaults() const = 0;

    /**
     * @brief Clear fault conditions
     *
     * Attempts to clear latched faults. May not succeed if
     * the fault condition is still present.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t clearFaults() = 0;

    // ===== Power Good =====

    /**
     * @brief Wait for power good indication
     *
     * Polls the regulator's power-good status with a configurable
     * timeout. Replaces fixed delays after enabling output.
     *
     * @param timeout_ms Maximum time to wait in milliseconds
     * @return ESP_OK if power good, ESP_ERR_TIMEOUT if not within timeout
     */
    virtual esp_err_t waitForPowerGood(uint32_t timeout_ms) = 0;

    /**
     * @brief Register callback invoked after a runtime PGOOD loss recovers.
     *
     * The callback executes from the VR monitor task, not from the GPIO ISR.
     * Implementations that do not monitor PGOOD may return ESP_ERR_NOT_SUPPORTED.
     *
     * @param callback Callback to invoke when PGOOD returns, or nullptr to clear
     * @param ctx User-provided context pointer
     * @return ESP_OK on success
     */
    virtual esp_err_t setPowerGoodRecoveryCallback(PowerGoodRecoveryCallback callback,
                                                   void *ctx)
    {
        (void)callback;
        (void)ctx;
        return ESP_ERR_NOT_SUPPORTED;
    }

    // ===== Status =====

    /**
     * @brief Get voltage regulator status
     *
     * @return Current VR status
     */
    virtual VRStatus getStatus() const = 0;

    /**
     * @brief Log a one-line summary of this regulator's transport health.
     *
     * Bus-backed implementations report their I2C/PMBus error counters here.
     * Called periodically from the stats task; implementations without a
     * transport to report on leave this empty.
     */
    virtual void logHealthSummary() const
    {
    }

    /**
     * @brief Read this regulator's transport health counters.
     *
     * @param out Destination, written only when this returns true
     * @return false for implementations with no bus transport to report on
     */
    virtual bool getTransportStats(VRTransportStats *out) const
    {
        (void)out;
        return false;
    }
};

} // namespace PMVoltageRegulator
