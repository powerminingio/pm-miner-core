// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file dumb_vr_driver.cpp
 * @brief GPIO-only voltage regulator driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "dumb_vr_driver.h"
#include "voltage_regulator/vr_registry.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <optional>

static const char *const TAG = "DumbVR";

namespace PMVoltageRegulator
{

// ===== Auto-registration =====

static bool s_registered = []()
{
    VRRegistry::instance().registerDriver(
        "dumb", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            static std::array<std::optional<DumbVRDriver>, 8U> s_pool;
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

// ===== Construction =====

DumbVRDriver::DumbVRDriver(const BoardConfig::VRConfig &config) : config_(config)
{
    ESP_LOGI(TAG, "Dumb VR created: %s (enable_pin=%d, settle=%lu ms)", config_.name,
             static_cast<int>(config_.enable_pin),
             static_cast<unsigned long>(config_.stabilization_delay_ms));
}

// ===== IComponent =====

const char *DumbVRDriver::getName() const
{
    return config_.name;
}

esp_err_t DumbVRDriver::initialize()
{
    ESP_LOGI(TAG, "Initializing dumb VR: %s", config_.name);
    status_ = VRStatus::INITIALIZING;

    if (static_cast<int>(config_.enable_pin) < 0)
    {
        ESP_LOGE(TAG, "Invalid enable_pin for dumb VR: %d", static_cast<int>(config_.enable_pin));
        status_ = VRStatus::ERROR;
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t gpio_cfg = {};
    gpio_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.enable_pin));
    gpio_cfg.mode = GPIO_MODE_OUTPUT;
    gpio_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_cfg.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&gpio_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure enable GPIO %d: %s",
                 static_cast<int>(config_.enable_pin), esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    // Dumb rails are commonly prerequisite power domains (e.g. support rails
    // feeding other regulators). Enable during initialize() so downstream
    // components can probe immediately in the same init phase.
    err = setEnableLevel(true);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    ESP_LOGI(TAG, "Enabled dumb VR '%s'; settle %lu ms", config_.name,
             static_cast<unsigned long>(config_.stabilization_delay_ms));

    if (config_.stabilization_delay_ms > 0U)
    {
        vTaskDelay(pdMS_TO_TICKS(config_.stabilization_delay_ms));
    }

    status_ = VRStatus::ENABLED;
    output_enabled_ = true;
    return ESP_OK;
}

esp_err_t DumbVRDriver::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (output_enabled_)
    {
        running_ = true;
        return ESP_OK;
    }

    esp_err_t err = enable();
    if (err == ESP_OK)
    {
        running_ = true;
    }
    return err;
}

esp_err_t DumbVRDriver::stop()
{
    esp_err_t err = ESP_OK;
    if (output_enabled_)
    {
        err = disable();
    }
    running_ = false;
    if (status_ != VRStatus::ERROR)
    {
        status_ = VRStatus::READY;
    }
    return err;
}

bool DumbVRDriver::isRunning() const
{
    return running_;
}

// ===== IVoltageRegulator =====

esp_err_t DumbVRDriver::setVoltage(uint32_t voltage_mv)
{
    (void)voltage_mv;
    return ESP_ERR_NOT_SUPPORTED;
}

bool DumbVRDriver::supportsVoltageControl() const
{
    return false;
}

uint32_t DumbVRDriver::getVoltage() const
{
    return 0U;
}

esp_err_t DumbVRDriver::setCurrentLimit(uint32_t current_ma)
{
    (void)current_ma;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t DumbVRDriver::enable()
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
    status_ = VRStatus::ENABLED;
    return ESP_OK;
}

esp_err_t DumbVRDriver::disable()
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
    status_ = VRStatus::READY;
    return ESP_OK;
}

bool DumbVRDriver::isEnabled() const
{
    return output_enabled_;
}

float DumbVRDriver::getOutputVoltage() const
{
    return -1.0f;
}

float DumbVRDriver::getOutputCurrent() const
{
    return -1.0f;
}

float DumbVRDriver::getTemperature() const
{
    return -1.0f;
}

bool DumbVRDriver::isFaulted() const
{
    return false;
}

uint16_t DumbVRDriver::getFaults() const
{
    return 0U;
}

esp_err_t DumbVRDriver::clearFaults()
{
    return ESP_OK;
}

esp_err_t DumbVRDriver::waitForPowerGood(uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (!output_enabled_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

VRStatus DumbVRDriver::getStatus() const
{
    return status_;
}

esp_err_t DumbVRDriver::setEnableLevel(bool level)
{
    return gpio_set_level(config_.enable_pin, level ? 1U : 0U);
}

} // namespace PMVoltageRegulator
