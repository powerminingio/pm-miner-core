// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file vr_registry.h
 * @brief Voltage Regulator Driver Registry
 *
 * Factory for creating voltage regulator driver instances by platform name.
 * An instance of the shared PMCore::DriverRegistry template; drivers register
 * themselves at static initialization time:
 *
 * @code
 *   // In driver implementation file:
 *   static bool registered = []() {
 *       VRRegistry::instance().registerDriver("tps546d24a",
 *           [](const BoardConfig::VRConfig &cfg) -> IVoltageRegulator * {
 *               static TPS546Driver driver(cfg, TPS546Driver::Variant::D24A);
 *               return &driver;
 *           });
 *       return true;
 *   }();
 *
 *   // Creating a driver at runtime:
 *   auto *driver = VRRegistry::instance().createDriver("tps546d24a", vr_config);
 * @endcode
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "vr_interface.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMVoltageRegulator
{

struct VRRegistryTraits
{
    using Product = IVoltageRegulator *;
    using Config = BoardConfig::VRConfig;
    static constexpr size_t kMaxFactories = 16U;
    static constexpr const char *kLogTag = "VRRegistry";
};

using VRRegistry = PMCore::DriverRegistry<VRRegistryTraits>;

/**
 * @brief VR driver factory function type
 */
using VRDriverFactory = VRRegistry::Factory;

} // namespace PMVoltageRegulator
