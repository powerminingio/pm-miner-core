// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file display_registry.cpp
 * @brief Display Driver Registry instantiation
 *
 * The implementation lives in core/driver_registry.h; this translation unit
 * pins one explicit instantiation per driver family.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "display_registry.h"

template class PMCore::DriverRegistry<PMDisplay::DisplayRegistryTraits>;
