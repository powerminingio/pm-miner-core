// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_registry.cpp
 * @brief ASIC Driver Registry instantiation
 *
 * The implementation lives in core/driver_registry.h; this translation unit
 * pins one explicit instantiation per driver family.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic_registry.h"

template class PMCore::DriverRegistry<PMAsic::AsicRegistryTraits>;
