// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file vr_registry.cpp
 * @brief Voltage Regulator Driver Registry instantiation
 *
 * The implementation lives in core/driver_registry.h; this translation unit
 * pins one explicit instantiation per driver family.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "vr_registry.h"

template class PMCore::DriverRegistry<PMVoltageRegulator::VRRegistryTraits>;
