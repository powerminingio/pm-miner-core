// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gpio_manager.cpp
 * @brief GPIO Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gpio_manager.h"
#include "esp_log.h"

static const char *TAG = "GPIOManager";

namespace PMHAL
{

GPIOManager::GPIOManager() : pins_(), pin_count_(0U), mutex_(nullptr), mutex_storage_()
{
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
    }
}

GPIOManager::~GPIOManager()
{
    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

GPIOManager &GPIOManager::instance()
{
    static GPIOManager instance;
    return instance;
}

size_t GPIOManager::findPinIndex(gpio_num_t pin) const
{
    for (size_t i = 0U; i < pin_count_; i++)
    {
        if ((pins_[i].pin == pin) && pins_[i].allocated)
        {
            return i;
        }
    }

    return pin_count_;
}

esp_err_t GPIOManager::allocate(gpio_num_t pin, GPIOUsage usage, const char *owner)
{
    if (!GPIO_IS_VALID_GPIO(pin))
    {
        ESP_LOGE(TAG, "Invalid GPIO pin: %d", pin);
        return ESP_ERR_INVALID_ARG;
    }

    if (owner == nullptr)
    {
        ESP_LOGE(TAG, "Owner is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    const size_t index = findPinIndex(pin);
    if (index < pin_count_)
    {
        ESP_LOGE(TAG, "GPIO %d already allocated by %s (usage: %d)", pin, pins_[index].owner,
                 static_cast<int>(pins_[index].usage));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    if (pin_count_ >= pins_.size())
    {
        ESP_LOGE(TAG, "GPIO allocation table full: kHalMaxGpioAllocations=%zu", pins_.size());
        xSemaphoreGive(mutex_);
        return ESP_ERR_NO_MEM;
    }

    pins_[pin_count_] = GPIOInfo{pin, usage, owner, true};
    pin_count_++;

    xSemaphoreGive(mutex_);

    ESP_LOGI(TAG, "Allocated GPIO %d for %s (usage: %d)", pin, owner, static_cast<int>(usage));

    return ESP_OK;
}

esp_err_t GPIOManager::free(gpio_num_t pin)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    const size_t index = findPinIndex(pin);
    if (index >= pin_count_)
    {
        ESP_LOGW(TAG, "GPIO %d not allocated", pin);
        xSemaphoreGive(mutex_);
        return ESP_ERR_NOT_FOUND;
    }

    // Reset pin to default state
    gpio_reset_pin(pin);

    for (size_t i = index; (i + 1U) < pin_count_; i++)
    {
        pins_[i] = pins_[i + 1U];
    }
    pin_count_--;
    pins_[pin_count_] = GPIOInfo{};

    xSemaphoreGive(mutex_);

    ESP_LOGI(TAG, "Freed GPIO %d", pin);

    return ESP_OK;
}

esp_err_t GPIOManager::configureOutput(gpio_num_t pin, uint32_t initial_level)
{
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin))
    {
        ESP_LOGE(TAG, "GPIO %d cannot be used as output", pin);
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << pin);
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure GPIO %d as output: %s", pin, esp_err_to_name(err));
        return err;
    }

    // Set initial level
    err = gpio_set_level(pin, initial_level);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set GPIO %d level: %s", pin, esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Configured GPIO %d as output (initial: %lu)", pin, initial_level);

    return ESP_OK;
}

} // namespace PMHAL
