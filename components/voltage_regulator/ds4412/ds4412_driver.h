// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ds4412_driver.h
 * @brief DS4412 feedback-trim voltage regulator driver
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/generated/board_config.h"
#include "core/generated/driver_params.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "pm_hal/i2c_bus.h"
#include "voltage_regulator/vr_interface.h"
#include <cstdint>

namespace PMVoltageRegulator
{

class DS4412Driver : public IVoltageRegulator
{
  public:
    DS4412Driver(const BoardConfig::VRConfig &config,
                 const BoardConfig::Ds4412Params &params);
    ~DS4412Driver() override;

    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    esp_err_t setVoltage(uint32_t voltage_mv) override;
    uint32_t getVoltage() const override;
    esp_err_t setVoltageTrimSteps(int32_t trim_steps) override;
    int32_t getVoltageTrimSteps() const override;
    esp_err_t getVoltageTrimStepsRange(int32_t *out_min_steps,
                                       int32_t *out_max_steps) const override;
    esp_err_t setCurrentLimit(uint32_t current_ma) override;
    esp_err_t enable() override;
    esp_err_t disable() override;
    bool supportsOutputGating() const override;
    bool isEnabled() const override;
    float getOutputVoltage() const override;
    /// False: the DS4412 has no VOUT readback, so getOutputVoltage() echoes the setpoint.
    bool hasOutputVoltageTelemetry() const override;
    float getOutputCurrent() const override;
    float getTemperature() const override;
    bool isFaulted() const override;
    uint16_t getFaults() const override;
    esp_err_t clearFaults() override;
    esp_err_t waitForPowerGood(uint32_t timeout_ms) override;
    VRStatus getStatus() const override;

  private:
    esp_err_t connectI2CBus();
    esp_err_t reconnectI2CBus();
    void disconnectI2CBus();
    esp_err_t configureEnablePin(gpio_mode_t mode, uint32_t initial_level);
    esp_err_t setEnableLevel(bool enabled);
    esp_err_t writeOutputRegister(uint8_t reg, uint8_t value);
    esp_err_t encodeVoltageTarget(uint32_t voltage_mv, int8_t *out_steps,
                                  uint32_t *out_applied_voltage_mv) const;
    uint32_t getSelectedFsResistorOhms() const;
    uint8_t getSelectedOutputRegister() const;
    double getFullScaleCurrentUa() const;
    double getVoltageStepMv() const;
    esp_err_t validateHardwareConfig() const;

    BoardConfig::VRConfig config_;
    BoardConfig::Ds4412Params params_; ///< Driver-owned board fields (generated/driver_params.h)
    PMHAL::I2CBus *i2c_bus_ = nullptr;
    i2c_master_dev_handle_t dev_handle_ = nullptr;
    VRStatus status_ = VRStatus::UNINITIALIZED;
    bool running_ = false;
    bool output_enabled_ = false;
    bool communication_fault_ = false;
    uint32_t target_voltage_mv_ = 0U;
    int8_t applied_steps_ = 0;
};

} // namespace PMVoltageRegulator
