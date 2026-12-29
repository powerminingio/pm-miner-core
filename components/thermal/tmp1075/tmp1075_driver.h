// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tmp1075_driver.h
 * @brief TMP1075 I2C temperature sensor driver
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/sensor_interface.h"
#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "pm_hal/i2c_register_device.h"
#include "esp_err.h"
#include <cstdint>
#include <cmath>

namespace PMThermal
{

namespace TMP1075Reg
{
static constexpr uint8_t TEMPERATURE = 0x00; ///< Temperature register (read-only)
static constexpr uint8_t CONFIG = 0x01;      ///< Configuration register
} // namespace TMP1075Reg

/**
 * @brief TMP1075 digital temperature sensor driver
 *
 * Supports standalone thermal sensing over I2C. Threshold callbacks are
 * software-evaluated by the thermal controller.
 */
class TMP1075Driver : public PMCore::IComponent, public ITemperatureSensor
{
  public:
    explicit TMP1075Driver(const BoardConfig::TempSensorConfig &temp_config);
    ~TMP1075Driver() override;

    // ===== IComponent =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== ITemperatureSensor =====
    float getTemperature() const override;
    bool isValid() const override;

  private:
    static float regToTempC(uint16_t raw);

    const char *name_ = "tmp1075";
    const char *i2c_bus_id_ = nullptr;
    uint8_t i2c_address_ = 0;
    uint32_t update_interval_ms_ = 1000;

    PMHAL::I2cRegisterDevice device_; ///< Removed from the bus when the driver is destroyed

    bool running_ = false;
    mutable bool sensor_valid_ = false;
};

} // namespace PMThermal
