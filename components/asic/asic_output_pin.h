// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_output_pin.h
 * @brief An ASIC control output (reset, mode) configured once, driven on every init
 *
 * ESP-IDF 6.1's gpio_config() logs "conflict found for GPIO" when a pin it already
 * configured is configured again, and every ASIC driver's initialize() runs again on
 * each hash-rail re-arm. Each driver keeps one of these per control pin, so the pin
 * is configured on the first init only while its level is still driven every time.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "driver/gpio.h"
#include "esp_err.h"
#include <cstdint>

namespace PMAsic
{

class AsicOutputPin
{
  public:
    /**
     * @brief Configure @p pin as a plain push-pull output (first call only), then drive @p level
     *
     * GPIO_NUM_NC does nothing and returns ESP_OK. A failed configure is retried on the
     * next call.
     */
    esp_err_t configureAndSet(gpio_num_t pin, uint32_t level)
    {
        if (pin == GPIO_NUM_NC)
        {
            return ESP_OK;
        }
        if (!configured_)
        {
            gpio_config_t io_conf = {};
            io_conf.pin_bit_mask = (1ULL << static_cast<uint32_t>(pin));
            io_conf.mode = GPIO_MODE_OUTPUT;
            io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
            io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
            io_conf.intr_type = GPIO_INTR_DISABLE;
            const esp_err_t err = gpio_config(&io_conf);
            if (err != ESP_OK)
            {
                return err;
            }
            configured_ = true;
        }
        (void)gpio_set_level(pin, level);
        return ESP_OK;
    }

  private:
    bool configured_ = false;
};

} // namespace PMAsic
