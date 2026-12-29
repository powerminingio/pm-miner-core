// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gpio_manager.h
 * @brief GPIO Manager
 *
 * Manages GPIO pin allocation and configuration. Prevents conflicts
 * by tracking which pins are in use.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <array>
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "core/generated/board_capacity.h"

namespace PMHAL
{

/**
 * @brief GPIO pin usage type
 */
enum class GPIOUsage
{
    UNUSED,
    INPUT,
    OUTPUT,
    I2C_SDA,
    I2C_SCL,
    UART_TX,
    UART_RX,
    PWM
};

/**
 * @brief GPIO pin information
 */
struct GPIOInfo
{
    gpio_num_t pin;
    GPIOUsage usage;
    const char *owner;
    bool allocated;
};

/**
 * @brief GPIO Manager (Singleton)
 *
 * Centralized GPIO pin allocation and management. Prevents pin conflicts
 * by tracking usage.
 */
class GPIOManager
{
  public:
    /**
     * @brief Get singleton instance
     * @return Reference to GPIOManager instance
     */
    static GPIOManager &instance();

    /**
     * @brief Allocate GPIO pin
     *
     * @param pin GPIO pin number
     * @param usage Pin usage type
     * @param owner Owner identifier (component name)
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if pin already allocated
     */
    esp_err_t allocate(gpio_num_t pin, GPIOUsage usage, const char *owner);

    /**
     * @brief Free GPIO pin
     *
     * @param pin GPIO pin number
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t free(gpio_num_t pin);

    /**
     * @brief Configure GPIO as output
     *
     * @param pin GPIO pin number
     * @param initial_level Initial output level (0 or 1)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t configureOutput(gpio_num_t pin, uint32_t initial_level = 0);

  private:
    GPIOManager();
    ~GPIOManager();

    // Delete copy/move constructors and assignment
    GPIOManager(const GPIOManager &) = delete;
    GPIOManager &operator=(const GPIOManager &) = delete;
    GPIOManager(GPIOManager &&) = delete;
    GPIOManager &operator=(GPIOManager &&) = delete;

    size_t findPinIndex(gpio_num_t pin) const;

    std::array<GPIOInfo, BoardConfig::kHalMaxGpioAllocations> pins_;
    size_t pin_count_;
    SemaphoreHandle_t mutex_;
    StaticSemaphore_t mutex_storage_;
};

} // namespace PMHAL
