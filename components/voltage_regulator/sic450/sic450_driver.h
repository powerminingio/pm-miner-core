// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sic450_driver.h
 * @brief Vishay SiC450 PMBus voltage regulator driver
 *
 * Driver for the Vishay SiC450 PMBus-controlled buck regulator.
 *
 * Register semantics, data formats and limits follow the Vishay SiC450/SiC451/SiC453 datasheet,
 * Document Number 77863, S23-1166 Rev. D (25-Dec-2023).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "voltage_regulator/pmbus/pmbus_vr_driver.h"
#include "core/generated/board_config.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <cstdint>

namespace PMVoltageRegulator
{

namespace SiC450Reg
{
static constexpr uint8_t OPERATION = 0x01U;
static constexpr uint8_t ON_OFF_CONFIG = 0x02U;
static constexpr uint8_t CLEAR_FAULTS = 0x03U;
static constexpr uint8_t WRITE_PROTECT = 0x10U;
static constexpr uint8_t CAPABILITY = 0x19U;
static constexpr uint8_t VOUT_MODE = 0x20U;
static constexpr uint8_t VOUT_COMMAND = 0x21U;
static constexpr uint8_t VOUT_TRIM = 0x22U;
static constexpr uint8_t VOUT_SCALE_LOOP = 0x29U;
static constexpr uint8_t VIN_ON = 0x35U;
static constexpr uint8_t VIN_OFF = 0x36U;
static constexpr uint8_t VIN_OV_FAULT_LIMIT = 0x55U;
static constexpr uint8_t VIN_UV_WARN_LIMIT = 0x58U;
static constexpr uint8_t POWER_GOOD_ON = 0x5EU;
static constexpr uint8_t POWER_GOOD_OFF = 0x5FU;
static constexpr uint8_t TON_MAX_FAULT_LIMIT = 0x62U;
static constexpr uint8_t VOUT_OV_FAULT_LIMIT = 0x40U;
static constexpr uint8_t VOUT_OV_WARN_LIMIT = 0x42U;
static constexpr uint8_t VOUT_UV_WARN_LIMIT = 0x43U;
static constexpr uint8_t VOUT_UV_FAULT_LIMIT = 0x44U;
static constexpr uint8_t IOUT_OC_FAULT_LIMIT = 0x46U;
static constexpr uint8_t IOUT_OC_WARN_LIMIT = 0x4AU;
static constexpr uint8_t STATUS_BYTE = 0x78U;
static constexpr uint8_t STATUS_WORD = 0x79U;
static constexpr uint8_t STATUS_VOUT = 0x7AU;
static constexpr uint8_t STATUS_IOUT = 0x7BU;
static constexpr uint8_t STATUS_INPUT = 0x7CU;
static constexpr uint8_t STATUS_TEMPERATURE = 0x7DU;
static constexpr uint8_t STATUS_CML = 0x7EU;
static constexpr uint8_t READ_VIN = 0x88U;
static constexpr uint8_t READ_VOUT = 0x8BU;
static constexpr uint8_t READ_IOUT = 0x8CU;
static constexpr uint8_t READ_TEMPERATURE = 0x8DU;
static constexpr uint8_t READ_POUT = 0x96U;
static constexpr uint8_t READ_PIN = 0x97U;
static constexpr uint8_t PMBUS_REVISION = 0x98U;
static constexpr uint8_t IC_DEVICE_ID = 0xADU;
static constexpr uint8_t FREQUENCY_SWITCH = 0x33U;
} // namespace SiC450Reg

// Host tests drive the power-good monitor's steps directly (the stubbed tasks never run).
#if defined(PM_TEST_ACCESS_PRIVATE)
#define PM_SIC450_PRIVATE public
#else
#define PM_SIC450_PRIVATE private
#endif

class SiC450Driver : public PMBusVRDriver
{
  public:
    explicit SiC450Driver(const BoardConfig::VRConfig &config);
    ~SiC450Driver() override;

    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;

    esp_err_t setVoltage(uint32_t voltage_mv) override;
    /// One VOUT_COMMAND code (VOUT_SCALE_LOOP is 1.0): the same 2^N V as a trim count.
    uint32_t getVoltageStepUv() const override
    {
        return trimStepMicrovolts();
    }
    esp_err_t setVoltageTrimSteps(int32_t trim_steps) override;
    int32_t getVoltageTrimSteps() const override;
    esp_err_t getVoltageTrimStepsRange(int32_t *out_min_steps,
                                       int32_t *out_max_steps) const override;
    esp_err_t setSwitchingFrequencyKHz(uint32_t frequency_khz) override;
    uint32_t getSwitchingFrequencyKHz() const override;
    esp_err_t getSwitchingFrequencyRangeKHz(uint32_t *out_min_khz,
                                            uint32_t *out_max_khz) const override;
    esp_err_t setCurrentLimit(uint32_t current_ma) override;
    esp_err_t enable() override;
    esp_err_t disable() override;
    float getInputPower() const override;
    esp_err_t clearFaults() override;
    esp_err_t waitForPowerGood(uint32_t timeout_ms) override;
    /// Accepted when the board declares a power-good pin: the driver then watches it at
    /// runtime and calls @p callback once the rail is back after a drop (FUTURE-01).
    esp_err_t setPowerGoodRecoveryCallback(PowerGoodRecoveryCallback callback,
                                           void *ctx) override;

    // ===== Device facts =====
    float getInputOverVoltageLimitV() const override;
    uint32_t getSupplyStepBusGraceMs() const override;

  PM_SIC450_PRIVATE:
    esp_err_t validateDevice();

    /// Configure the power-good pin as an input with an edge interrupt (disabled until the monitor
    /// starts), once.
    void configurePowerGoodPin();
    /// Raw level of the power-good pin, -1 when there is none or it is not configured.
    int readPowerGoodPinLevel() const;
    /// Log the power-good pin level next to the rail state.
    void logPowerGoodPinLevel(const char *rail_state) const;

    // ---- Power-good runtime monitor (as the TPS53679 driver has) ----
    /// Task and edge interrupt; started once the rail is good, idempotent.
    esp_err_t startPowerGoodMonitor();
    void stopPowerGoodMonitor();
    /// The pin shows good (true without a configured pin); false while an injected
    /// vr_pg_lost is armed, so the injection exercises the monitor.
    bool isPowerGoodPinAsserted() const;
    /// Flag the loss and log the status registers, under the driver lock.
    void handlePowerGoodPinDrop();
    /// Wait for the pin to show good again; false if the rail was switched off meanwhile.
    bool waitForPowerGoodPinRecovery();
    void notifyPowerGoodRecovered();
    /// STATUS_* registers and VOUT/VIN, for a timeout or a pin drop.
    void logStatusSnapshot(const char *reason) const;
    static void IRAM_ATTR powerGoodIsr(void *arg);
    static void powerGoodMonitorTask(void *arg);

    /**
     * @brief Write VOUT_TRIM as the cached factory baseline plus @p trim_steps
     *
     * The SiC450 ships with a per-part factory trim already loaded in this
     * register, so a trim is a delta around that baseline and never an
     * absolute write. Datasheet section VOUT_TRIM (22h).
     */
    esp_err_t writeTrimStepsToDevice(int32_t trim_steps) const;

    /// Rewrite the registers an EN power cycle reverts to NVM defaults.
    esp_err_t programVolatileConfig();
    // programVolatileConfig() steps, in order; the first failure ends it.
    esp_err_t programControlRegisters();
    esp_err_t programInputLimits();
    esp_err_t programOutputSetpoint();
    esp_err_t programCurrentAndFrequency();

    /// Read back the registers that decide VOUT and log them, once per excursion.
    void reportVoutDeviationLocked(uint32_t measured_mv, uint32_t expected_mv) const;
    /// IOUT_OC_WARN_LIMIT at K_OC_WARN_PERCENT_OF_FAULT of @p fault_limit_ma; best effort.
    void writeOcWarnLimit(uint32_t fault_limit_ma) const;

    /**
     * @brief Re-derive the VOUT fault/warn/power-good window
     *
     * @param effective_mv Commanded voltage plus the active trim offset, i.e.
     *                     the voltage the rail actually regulates to.
     */
    esp_err_t applyVoutLimits(uint32_t effective_mv) const;

    /// One VOUT_TRIM count in microvolts, derived from VOUT_MODE.
    uint32_t trimStepMicrovolts() const;

    /// Signed millivolt offset contributed by @p trim_steps counts.
    int32_t trimStepsToMv(int32_t trim_steps) const;

    /// Commanded voltage plus the active trim, clamped to zero.
    uint32_t effectiveVoltageMv(uint32_t target_mv, int32_t trim_steps) const;

    /**
     * @brief Map the cached STATUS_WORD onto fault flags
     *
     * Only issues the STATUS_VOUT/IOUT/TEMPERATURE/CML sub-reads for summary
     * bits that are actually set, and at most once per refresh rather than once
     * per caller. Caller must hold @ref lock.
     */
    esp_err_t updateFaultStatusLocked() const;

    /// Reads the SiC450 telemetry registers into the shared cache. Lock held.
    esp_err_t refreshTelemetryLocked() const override;
    // refreshTelemetryLocked() steps, in order. Lock held.
    /// READ_VIN..READ_TEMPERATURE; returns the first read error, sets *any_ok on a read.
    esp_err_t readTelemetryFieldsLocked(bool *any_ok) const;
    /// Re-assert FREQUENCY_SWITCH when an NVM reload moved it.
    void holdSwitchingFrequencyLocked() const;
    void readStatusWordLocked(bool *any_ok) const;
    /// Report VOUT straying from the setpoint, once per excursion.
    void checkVoutDeviationLocked() const;

    uint16_t mvToPmbus(uint32_t voltage_mv) const;
    uint32_t pmbusToMv(uint16_t raw_value) const;

    static float ulinear11ToFloat(uint16_t raw_value);
    static uint32_t snapFrequencyKHz(uint32_t requested_khz);
    static uint32_t snapCurrentLimitMa(uint32_t requested_ma);

    /// True while VOUT is away from its setpoint, so each excursion logs once.
    mutable bool vout_deviation_active_ = false;
    /// Set while the part is running a switching frequency other than the one
    /// it was programmed with, so the recovery is logged once per excursion.
    mutable bool switching_frequency_drift_ = false;

    bool voltage_programmed_ = false;
    int32_t trim_steps_ = 0;

    // VOUT_TRIM (0x22) powers up holding a per-device factory calibration
    // value. It is read once at init and every trim write is baseline + steps,
    // so a user trim never discards the factory calibration.
    uint16_t trim_baseline_ = 0U;
    bool trim_baseline_valid_ = false;
    uint32_t current_limit_ma_ = 0U;
    uint32_t switching_frequency_khz_ = 0U;
    int8_t vout_exponent_ = -9;
    bool power_good_pin_ready_ = false;
    bool power_good_isr_added_ = false;
    volatile bool power_good_monitor_running_ = false;
    // Set by disable() before the rail is commanded off and cleared by enable(), so
    // the monitor does not treat our own power-down as a lost rail.
    volatile bool pgood_expected_low_ = false;
    TaskHandle_t power_good_monitor_task_ = nullptr;
    uint8_t power_good_monitor_task_slot_ = 0xFFU;
    PowerGoodRecoveryCallback power_good_recovery_callback_ = nullptr;
    void *power_good_recovery_ctx_ = nullptr;
};

} // namespace PMVoltageRegulator
