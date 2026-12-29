// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file dumb_vr_driver.h
 * @brief GPIO-only voltage regulator driver
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/generated/board_config.h"
#include "voltage_regulator/vr_interface.h"

namespace PMVoltageRegulator
{

/**
 * @brief GPIO-only voltage regulator driver
 *
 * Supports hardware enable/disable sequencing only. Voltage/current
 * programming and telemetry are not supported.
 */
class DumbVRDriver : public IVoltageRegulator
{
  public:
    explicit DumbVRDriver(const BoardConfig::VRConfig &config);
    ~DumbVRDriver() override = default;

    // ===== IComponent =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== IVoltageRegulator =====
    esp_err_t setVoltage(uint32_t voltage_mv) override;
    bool supportsVoltageControl() const override;
    uint32_t getVoltage() const override;
    esp_err_t setCurrentLimit(uint32_t current_ma) override;
    esp_err_t enable() override;
    esp_err_t disable() override;
    bool isEnabled() const override;
    float getOutputVoltage() const override;
    float getOutputCurrent() const override;
    float getTemperature() const override;
    bool isFaulted() const override;
    uint16_t getFaults() const override;
    esp_err_t clearFaults() override;
    esp_err_t waitForPowerGood(uint32_t timeout_ms) override;
    VRStatus getStatus() const override;

  private:
    esp_err_t setEnableLevel(bool level);

    BoardConfig::VRConfig config_;
    VRStatus status_ = VRStatus::UNINITIALIZED;
    bool running_ = false;
    bool output_enabled_ = false;
};

} // namespace PMVoltageRegulator
