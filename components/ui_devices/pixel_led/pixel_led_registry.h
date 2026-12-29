// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pixel_led_registry.h
 * @brief Pixel LED driver registry
 *
 * An instance of the shared PMCore::DriverRegistry template; drivers register
 * themselves using a static initializer.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "pixel_led_interface.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMPixelLed
{

struct PixelLedRegistryTraits
{
    using Product = IPixelLedDriver *;
    using Config = BoardConfig::PixelLedStringConfig;
    static constexpr size_t kMaxFactories = 8U;
    static constexpr const char *kLogTag = "PixelLedRegistry";
};

using PixelLedRegistry = PMCore::DriverRegistry<PixelLedRegistryTraits>;

} // namespace PMPixelLed
