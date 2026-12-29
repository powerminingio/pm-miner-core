// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps53679_driver.h
 * @brief TPS53679 PMBus Voltage Regulator Driver
 *
 * Driver for the Texas Instruments TPS53679 dual-phase DC-DC converter.  Communicates over I2C using the PMBus protocol with
 * VR13 VID encoding for output-voltage control.
 *
 * Key differences from TPS546D24A:
 *  - Dual-channel device — PAGE register selects channel A/B/both.
 *  - Voltage format is VR13 VID (5 mV or 10 mV steps), not ULINEAR16.
 *  - Output enable uses OPERATION ON bit.
 *  - Requires VOUT_SCALE_LOOP, MFR_SPECIFIC_02, MFR_SPECIFIC_13 setup.
 *
 * The register map, VID conversion and the code both TPS536 drivers share live in
 * TPS536DriverBase (tps536_driver_base.h).
 *
 * Written from the TI TPS53679 datasheet.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "tps536_driver_base.h"
#include "core/generated/board_config.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstdint>

namespace PMVoltageRegulator
{

// =========================================================================
// TPS53679 Driver
// =========================================================================

/**
 * @brief TPS53679 PMBus Voltage Regulator Driver
 *
 * Implements IVoltageRegulator for the dual-channel TPS53679 (TPS53647Driver is the
 * single-channel part).
 *
 * Output enable/disable uses the OPERATION command. The hardware
 * enable GPIO is still driven when present.
 */
class TPS53679Driver : public TPS536DriverBase
{
  public:
    explicit TPS53679Driver(const BoardConfig::VRConfig &config);
    ~TPS53679Driver() override;

    // ===== IComponent =====
    esp_err_t initialize() override;

    // ===== IVoltageRegulator =====
    esp_err_t setSwitchingFrequencyKHz(uint32_t frequency_khz) override;
    esp_err_t setSlewRateMvPerUs(float slew_rate_mv_per_us) override;
    float getSlewRateMvPerUs() const override;
    esp_err_t getSlewRateRangeMvPerUs(float *out_min_mv_per_us,
                                      float *out_max_mv_per_us) const override;
    esp_err_t enable() override;
    esp_err_t disable() override;
    esp_err_t clearFaults() override;
    esp_err_t setPowerGoodRecoveryCallback(PowerGoodRecoveryCallback callback, void *ctx) override;

    // ===== Device facts =====
    float getInputOverVoltageLimitV() const override;

  private:
    // ---- PAGE management ----
    uint8_t readPage() const override;
    esp_err_t setPage(uint8_t page) override;

    // ---- Device validation ----
    esp_err_t validateDeviceId();

    // ---- VID trim and scale (TPS536DriverBase hooks) ----
    uint8_t encodeVidOffsetSteps(int16_t steps) const override;
    float trimStepMv() const override;
    void cacheScaleLoopFromDevice() override;

    // ---- Full register programming ----
    esp_err_t writeEntireConfig();
    // writeEntireConfig() steps, in order. Each sets *result to an error on a failed
    // write and carries on, so one bad register does not skip the rest.
    void programControlRegisters(esp_err_t *result);
    void isolateChannelB(esp_err_t *result);
    void programVidMode(esp_err_t *result);
    void programZeroLoadLine(esp_err_t *result);
    void checkConfigCml(esp_err_t *result);
    void programVinLimits(esp_err_t *result);
    void programVoutLimits(esp_err_t *result);
    void programProtectionLimits(esp_err_t *result);

    // ---- Fault polling ----
    /**
     * @brief Decode fault flags from the device status registers.
     *
     * Runs once per telemetry refresh rather than once per caller.
     * Caller must hold the driver lock.
     */
    esp_err_t updateFaultStatusLocked() const;

    /// Reads the telemetry registers into the shared cache. Lock held.
    esp_err_t refreshTelemetryLocked() const override;
    void logFaultRegisterSnapshot(uint16_t status_word);
    void logAllStatusRegisterSnapshot(const char *reason);
    void logStartupPreClearSnapshot();
    void logControlState(const char *reason);

    // ---- PAGE B and the PGOOD GPIO monitor ----
    esp_err_t forcePageBOff();
    esp_err_t configurePowerGoodMonitor();
    esp_err_t startPowerGoodMonitor() override;
    void stopPowerGoodMonitor() override;
    bool isPowerGoodPinAsserted() const;
    void handlePowerGoodPinDrop();
    void waitForPowerGoodPinRecovery();
    void notifyPowerGoodRecovered();
    static void IRAM_ATTR powerGoodIsr(void *arg);
    static void powerGoodMonitorTask(void *arg);

    // ---- Runtime state (shared state in TPS536DriverBase and PMBusVRDriver) ----
    bool power_good_monitor_configured_ = false;
    volatile bool power_good_monitor_running_ = false;
    // Set by disable() before the rail is commanded off and cleared by enable(), so
    // the PGOOD monitor does not treat our own power-down as a lost rail.
    volatile bool pgood_expected_low_ = false;
    TaskHandle_t power_good_monitor_task_ = nullptr;
    uint8_t power_good_monitor_task_slot_ = 0xFFU;
    PowerGoodRecoveryCallback power_good_recovery_callback_ = nullptr;
    void *power_good_recovery_ctx_ = nullptr;
    float slew_rate_mv_per_us_ = 40.0f;
};

} // namespace PMVoltageRegulator
