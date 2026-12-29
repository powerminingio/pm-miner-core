// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file display_registry.h
 * @brief Display Driver Registry
 *
 * Factory for creating display driver instances by platform name. An instance
 * of the shared PMCore::DriverRegistry template; drivers register themselves
 * using a static initializer.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "display_interface.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMDisplay
{

struct DisplayRegistryTraits
{
    using Product = IDisplayDriver *;
    using Config = BoardConfig::DisplayConfig;
    static constexpr size_t kMaxFactories = 8U;
    static constexpr const char *kLogTag = "DisplayRegistry";
};

using DisplayRegistry = PMCore::DriverRegistry<DisplayRegistryTraits>;

} // namespace PMDisplay
