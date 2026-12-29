// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tmp1075_driver.cpp
 * @brief TMP1075 I2C temperature sensor driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "thermal/tmp1075/tmp1075_driver.h"
#include "esp_log.h"
#include <cmath>

static const char *const TAG = "TMP1075";

namespace PMThermal
{

TMP1075Driver::TMP1075Driver(const BoardConfig::TempSensorConfig &temp_config)
    : name_(temp_config.name), i2c_bus_id_(temp_config.i2c_bus),
      i2c_address_(temp_config.i2c_address), update_interval_ms_(temp_config.update_interval)
{
    ESP_LOGI(TAG, "TMP1075 driver created: %s (addr=0x%02X bus=%s)", name_, i2c_address_,
             i2c_bus_id_ ? i2c_bus_id_ : "null");
}

TMP1075Driver::~TMP1075Driver()
{
    if (running_)
    {
        stop();
    }
}

const char *TMP1075Driver::getName() const
{
    return name_;
}

esp_err_t TMP1075Driver::initialize()
{
    ESP_LOGI(TAG, "Initializing TMP1075: %s", name_);

    esp_err_t err = device_.attach(i2c_bus_id_, i2c_address_, TAG);
    if (err != ESP_OK)
    {
        return err;
    }

    // Ensure continuous conversion mode and default conversion rate.
    err = device_.write16BE(TMP1075Reg::CONFIG, 0x0000U);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to configure TMP1075: %s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

esp_err_t TMP1075Driver::start()
{
    running_ = true;
    sensor_valid_ = true;

    // Prime one read at startup so invalid wiring fails early.
    (void)getTemperature();
    return ESP_OK;
}

esp_err_t TMP1075Driver::stop()
{
    running_ = false;
    sensor_valid_ = false;
    return ESP_OK;
}

bool TMP1075Driver::isRunning() const
{
    return running_;
}

float TMP1075Driver::getTemperature() const
{
    if (!running_)
    {
        return NAN;
    }

    uint16_t raw = 0U;
    esp_err_t err = device_.read16BE(TMP1075Reg::TEMPERATURE, &raw);
    if (err != ESP_OK)
    {
        sensor_valid_ = false;
        return NAN;
    }

    sensor_valid_ = true;
    return regToTempC(raw);
}

bool TMP1075Driver::isValid() const
{
    return running_ && sensor_valid_;
}

float TMP1075Driver::regToTempC(uint16_t raw)
{
    // 12-bit two's-complement, left-justified in bits [15:4], 0.0625C/LSB.
    int16_t signed_raw = static_cast<int16_t>(raw);
    int16_t code = static_cast<int16_t>(signed_raw >> 4U);
    return static_cast<float>(code) * 0.0625f;
}

} // namespace PMThermal

// ===================================================================
// Auto-registration with ThermalRegistry
// ===================================================================

#include "thermal/thermal_registry.h"
#include "esp_attr.h"
#include <array>
#include <optional>

static struct TMP1075Registrar
{
    TMP1075Registrar()
    {
        PMThermal::ThermalRegistry::instance().registerDriver(
            "tmp1075",
            [](const BoardConfig::ThermalDeviceConfig &cfg) -> PMThermal::ThermalDeviceFacets
            {
                if (cfg.sensor == nullptr)
                {
                    return {};
                }
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMThermal::TMP1075Driver>, 8U>
                    s_pool;
                for (auto &slot : s_pool)
                {
                    if (!slot.has_value())
                    {
                        slot.emplace(*cfg.sensor);
                        PMThermal::TMP1075Driver *driver = &slot.value();
                        return {driver, driver, nullptr};
                    }
                }
                return {};
            });
    }
} tmp1075_registrar;
