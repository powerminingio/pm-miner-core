// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pixel_led_interface.h
 * @brief Addressable pixel LED driver interface
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "core/generated/board_capacity.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMPixelLed
{

static constexpr size_t kPixelLedGrbChannels = 3U;
// Generated from the board yaml (string count, at least one) and the LED driver
// manifests (max_led_count of the board's drivers).
static constexpr size_t kMaxPixelLedStrings = BoardConfig::kPixelLedStringCapacity;
static constexpr size_t kMaxLedsPerString = BoardConfig::kPixelLedMaxLedsPerString;

/**
 * @brief Addressable pixel LED driver interface
 */
class IPixelLedDriver : public PMCore::IComponent
{
  public:
    virtual ~IPixelLedDriver() = default;

    virtual esp_err_t setPixel(uint8_t index, const uint8_t grb[kPixelLedGrbChannels]) = 0;
    virtual esp_err_t clear() = 0;
    virtual esp_err_t refresh() = 0;
};

} // namespace PMPixelLed
