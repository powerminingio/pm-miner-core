// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ws2812b_driver.h
 * @brief WS2812B addressable RGB LED string driver (RMT peripheral)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "ui_devices/pixel_led/pixel_led_interface.h"
#include "core/generated/board_config.h"

#include "driver/gpio.h"
#include "driver/rmt_types.h"

#include <cstddef>
#include <cstdint>

namespace PMPixelLed
{

class Ws2812bDriver : public IPixelLedDriver
{
  public:
    Ws2812bDriver();

    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    esp_err_t setPixel(uint8_t index, const uint8_t grb[kPixelLedGrbChannels]) override;
    esp_err_t clear() override;
    esp_err_t refresh() override;

    /** Takes @p config and @p symbols, this slot's frame buffer of @p symbol_words words (PSRAM). */
    bool allocateSlot(const BoardConfig::PixelLedStringConfig &config, uint32_t *symbols,
                      size_t symbol_words);

  private:
    void releaseRmt();

    bool slot_allocated_;
    const char *name_;
    gpio_num_t data_pin_;
    uint8_t led_count_;
    bool running_;
    rmt_channel_handle_t channel_;
    rmt_encoder_handle_t encoder_;
    uint32_t *symbols_;
    size_t symbol_words_;
    uint8_t grb_buffer_[kMaxLedsPerString * kPixelLedGrbChannels];
};

} // namespace PMPixelLed
