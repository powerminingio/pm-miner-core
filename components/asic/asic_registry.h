// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_registry.h
 * @brief ASIC Driver Registry
 *
 * Factory for creating ASIC driver instances by platform name. An instance of
 * the shared PMCore::DriverRegistry template; drivers register themselves from
 * static initializers in their own translation units.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic_interface.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMAsic
{

struct AsicRegistryTraits
{
    using Product = IAsicDriver *;
    using Config = BoardConfig::AsicConfig;
    static constexpr size_t kMaxFactories = 8U;
    static constexpr const char *kLogTag = "AsicRegistry";
};

using AsicRegistry = PMCore::DriverRegistry<AsicRegistryTraits>;

/**
 * @brief ASIC driver factory function type
 */
using AsicDriverFactory = AsicRegistry::Factory;

} // namespace PMAsic
