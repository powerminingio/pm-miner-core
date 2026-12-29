// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps53647_driver.h
 * @brief TPS53647 PMBus Voltage Regulator Driver
 *
 * Driver for the Texas Instruments TPS53647 dual-phase DC-DC converter.  Communicates over I2C using the PMBus protocol with
 * VR13 VID encoding for output-voltage control.
 *
 * Key differences from TPS546D24A:
 *  - Single channel: no PAGE register; readPage()/setPage() always mean channel A.
 *  - Voltage format is VR13 VID (5 mV or 10 mV steps), not ULINEAR16.
 *  - Output enable is GPIO-only (ON_OFF_CONFIG = CONTROL-pin mode).
 *  - No VOUT_SCALE_LOOP, MFR_SPECIFIC_02 or MFR_SPECIFIC_13 setup (TPS53679Driver
 *    writes those); MFR_SPECIFIC_05 carries the VID trim.
 *
 * The register map, VID conversion and the code both TPS536 drivers share live in
 * TPS536DriverBase (tps536_driver_base.h).
 *
 * Written from the TI TPS53647 datasheet.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "tps536_driver_base.h"
#include "core/generated/board_config.h"
#include "esp_err.h"
#include <cstdint>

namespace PMVoltageRegulator
{

// =========================================================================
// TPS53647 Driver
// =========================================================================

/**
 * @brief TPS53647 PMBus Voltage Regulator Driver
 *
 * Implements IVoltageRegulator for the single-channel TPS53647 (TPS53679Driver is the
 * dual-channel part).
 *
 * Output enable/disable is purely GPIO-based (the OPERATION command
 * is not used for output gating — ON_OFF_CONFIG = CONTROL-pin only).
 */
class TPS53647Driver : public TPS536DriverBase
{
  public:
    explicit TPS53647Driver(const BoardConfig::VRConfig &config);
    ~TPS53647Driver() override;

    // ===== IComponent =====
    esp_err_t initialize() override;

    // ===== IVoltageRegulator =====
    esp_err_t setSwitchingFrequencyKHz(uint32_t frequency_khz) override;
    esp_err_t enable() override;
    esp_err_t disable() override;
    esp_err_t clearFaults() override;

  private:
    // ---- PAGE management (no PAGE register: always channel A) ----
    uint8_t readPage() const override;
    esp_err_t setPage(uint8_t page) override;

    // ---- Device validation ----
    esp_err_t validateDeviceId();

    // ---- VID trim and scale (TPS536DriverBase hooks) ----
    uint8_t encodeVidOffsetSteps(int16_t steps) const override;
    float trimStepMv() const override;
    void cacheScaleLoopFromDevice() override;

    // ---- PGOOD GPIO (TPS536DriverBase hooks): read while enabling, no runtime monitor ----
    esp_err_t startPowerGoodMonitor() override;
    void stopPowerGoodMonitor() override;
    bool powerGoodPinShowsGood() const override;
    /// Configure the board's power_good_pin as a plain input; leaves it unused on failure.
    void configurePowerGoodPin();

    /// power_good_pin is configured and waitForPowerGood() may read it.
    bool power_good_pin_ready_ = false;

    // ---- Full register programming ----
    esp_err_t writeEntireConfig();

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
};

} // namespace PMVoltageRegulator
