// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_chip_count.h
 * @brief Report a chain on which fewer chips answered than the board declares
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic_interface.h"

namespace PMAsic
{

/**
 * @brief Raise asic_chip_count_mismatch when fewer chips answered than declared
 *
 * Call after a successful initialize(). The fault latches (catalogue policy) and
 * a later full count does not clear it: the remedy is a reboot. A driver that
 * does not declare a count (getDeclaredChipCount() == 0) is never reported.
 *
 * @return true when a shortfall was found and reported
 */
bool reportChipCountShortfall(const IAsicDriver &asic);

} // namespace PMAsic
