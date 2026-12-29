// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gpio_pgood_vr_driver.cpp
 * @brief GPIO enable + power-good VR driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gpio_pgood_vr_driver.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "voltage_regulator/vr_registry.h"
#include <array>
#include <optional>

static const char *const TAG = "GpioPGoodVR";
static constexpr uint32_t K_PGOOD_POLL_INTERVAL_MS = 5U;

namespace PMVoltageRegulator
{

static bool s_registered = []()
{
    VRRegistry::instance().registerDriver(
        "gpio_pgood", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            static std::array<std::optional<GpioPowerGoodVRDriver>, 8U> s_pool;
            for (auto &slot : s_pool)
            {
                if (!slot.has_value())
                {
                    slot.emplace(config);
                    return &slot.value();
                }
            }
            return nullptr;
        });
    return true;
}();

GpioPowerGoodVRDriver::GpioPowerGoodVRDriver(const BoardConfig::VRConfig &config) : config_(config)
{
    ESP_LOGI(TAG, "GPIO PGOOD VR created: %s (enable=%d pgood=%d active_high=%d)", config_.name,
             static_cast<int>(config_.enable_pin), static_cast<int>(config_.power_good_pin),
             config_.power_good_active_high ? 1 : 0);
}

const char *GpioPowerGoodVRDriver::getName() const
{
    return config_.name;
}

esp_err_t GpioPowerGoodVRDriver::initialize()
{
    ESP_LOGI(TAG, "Initializing GPIO PGOOD VR: %s", config_.name);
    status_ = VRStatus::INITIALIZING;

    if (static_cast<int>(config_.enable_pin) < 0 || static_cast<int>(config_.power_good_pin) < 0)
    {
        status_ = VRStatus::ERROR;
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t enable_cfg = {};
    enable_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.enable_pin));
    enable_cfg.mode = GPIO_MODE_OUTPUT;
    enable_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    enable_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    enable_cfg.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&enable_cfg);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    gpio_config_t pgood_cfg = {};
    pgood_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.power_good_pin));
    pgood_cfg.mode = GPIO_MODE_INPUT_OUTPUT;
    pgood_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pgood_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pgood_cfg.intr_type = GPIO_INTR_DISABLE;
    err = gpio_config(&pgood_cfg);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    err = gpio_set_level(config_.enable_pin, 0U);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    output_enabled_ = false;
    power_good_fault_ = false;
    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t GpioPowerGoodVRDriver::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = enable();
    if (err != ESP_OK)
    {
        return err;
    }

    err = waitForPowerGood(5000U);
    if (err != ESP_OK)
    {
        return err;
    }

    running_ = true;
    return ESP_OK;
}

esp_err_t GpioPowerGoodVRDriver::stop()
{
    esp_err_t err = ESP_OK;
    if (output_enabled_)
    {
        err = disable();
    }
    running_ = false;
    if (!power_good_fault_ && status_ != VRStatus::ERROR)
    {
        status_ = VRStatus::READY;
    }
    return err;
}

bool GpioPowerGoodVRDriver::isRunning() const
{
    return running_;
}

esp_err_t GpioPowerGoodVRDriver::setVoltage(uint32_t voltage_mv)
{
    (void)voltage_mv;
    return ESP_ERR_NOT_SUPPORTED;
}

bool GpioPowerGoodVRDriver::supportsVoltageControl() const
{
    return false;
}

uint32_t GpioPowerGoodVRDriver::getVoltage() const
{
    return 0U;
}

esp_err_t GpioPowerGoodVRDriver::setCurrentLimit(uint32_t current_ma)
{
    (void)current_ma;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t GpioPowerGoodVRDriver::enable()
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = setEnableLevel(true);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    if (config_.stabilization_delay_ms > 0U)
    {
        vTaskDelay(pdMS_TO_TICKS(config_.stabilization_delay_ms));
    }

    output_enabled_ = true;
    if (!power_good_fault_)
    {
        status_ = VRStatus::ENABLED;
    }
    return ESP_OK;
}

esp_err_t GpioPowerGoodVRDriver::disable()
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = setEnableLevel(false);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    output_enabled_ = false;
    if (status_ != VRStatus::ERROR)
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

bool GpioPowerGoodVRDriver::isEnabled() const
{
    return output_enabled_;
}

float GpioPowerGoodVRDriver::getOutputVoltage() const
{
    return -1.0f;
}

float GpioPowerGoodVRDriver::getOutputCurrent() const
{
    return -1.0f;
}

float GpioPowerGoodVRDriver::getTemperature() const
{
    return -1.0f;
}

bool GpioPowerGoodVRDriver::isFaulted() const
{
    return power_good_fault_;
}

uint16_t GpioPowerGoodVRDriver::getFaults() const
{
    if (power_good_fault_)
    {
        return static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    }
    return 0U;
}

esp_err_t GpioPowerGoodVRDriver::clearFaults()
{
    power_good_fault_ = false;
    if (output_enabled_)
    {
        status_ = VRStatus::ENABLED;
    }
    else
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

esp_err_t GpioPowerGoodVRDriver::waitForPowerGood(uint32_t timeout_ms)
{
    if (!output_enabled_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t waited_ms = 0U;
    while (waited_ms <= timeout_ms)
    {
        if (isPowerGoodAsserted())
        {
            power_good_fault_ = false;
            status_ = VRStatus::ENABLED;
            return ESP_OK;
        }

        if (waited_ms >= timeout_ms)
        {
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(K_PGOOD_POLL_INTERVAL_MS));
        waited_ms += K_PGOOD_POLL_INTERVAL_MS;
    }

    power_good_fault_ = true;
    status_ = VRStatus::FAULTED;
    return ESP_ERR_TIMEOUT;
}

VRStatus GpioPowerGoodVRDriver::getStatus() const
{
    return power_good_fault_ ? VRStatus::FAULTED : status_;
}

bool GpioPowerGoodVRDriver::isPowerGoodAsserted() const
{
    const int level = gpio_get_level(config_.power_good_pin);
    return config_.power_good_active_high ? (level != 0) : (level == 0);
}

esp_err_t GpioPowerGoodVRDriver::setEnableLevel(bool level)
{
    return gpio_set_level(config_.enable_pin, level ? 1U : 0U);
}

} // namespace PMVoltageRegulator
