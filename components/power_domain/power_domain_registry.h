// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_domain_registry.h
 * @brief Power-domain driver registry
 *
 * An instance of the shared PMCore::DriverRegistry template. Factories take
 * the generated BoardConfig::PowerDomainConfig directly - the registry has no
 * config struct of its own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "power_domain_interface.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMPowerDomain
{

struct PowerDomainRegistryTraits
{
    using Product = IPowerDomain *;
    using Config = BoardConfig::PowerDomainConfig;
    static constexpr size_t kMaxFactories = 8U;
    static constexpr const char *kLogTag = "PowerDomainRegistry";
};

using PowerDomainRegistry = PMCore::DriverRegistry<PowerDomainRegistryTraits>;

using PowerDomainDriverFactory = PowerDomainRegistry::Factory;

} // namespace PMPowerDomain
