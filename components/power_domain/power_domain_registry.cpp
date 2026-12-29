// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_domain_registry.cpp
 * @brief Power-domain driver registry instantiation
 *
 * The implementation lives in core/driver_registry.h; this translation unit
 * pins one explicit instantiation per driver family.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "power_domain_registry.h"

template class PMCore::DriverRegistry<PMPowerDomain::PowerDomainRegistryTraits>;
