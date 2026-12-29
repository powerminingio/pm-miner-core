// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pixel_led_registry.cpp
 * @brief Pixel LED driver registry instantiation
 *
 * The implementation lives in core/driver_registry.h; this translation unit
 * pins one explicit instantiation per driver family.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pixel_led_registry.h"

template class PMCore::DriverRegistry<PMPixelLed::PixelLedRegistryTraits>;
