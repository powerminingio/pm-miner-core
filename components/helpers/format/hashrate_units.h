// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hashrate_units.h
 * @brief A hashrate in H/s scaled to the unit people read (H/s .. QH/s)
 *
 * The one unit table and scaling loop for the stats log and the display status line. Each caller
 * keeps its own format.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMHelpers
{

/// SI steps of 1000 from H/s; the last one absorbs anything larger.
inline constexpr const char *kHashrateUnits[] = {"H/s",  "KH/s", "MH/s", "GH/s",
                                                 "TH/s", "PH/s", "EH/s", "ZH/s",
                                                 "YH/s", "RH/s", "QH/s"};
inline constexpr size_t kHashrateUnitCount = sizeof(kHashrateUnits) / sizeof(kHashrateUnits[0]);

struct ScaledHashrate
{
    double value;     ///< hashrate in unit
    const char *unit; ///< one of kHashrateUnits
};

/// Divides by 1000 while the value is at least 1000 and a larger unit exists.
inline ScaledHashrate scaleHashrate(uint64_t hashrate_hs)
{
    double value = static_cast<double>(hashrate_hs);
    size_t unit_index = 0U;
    while ((value >= 1000.0) && ((unit_index + 1U) < kHashrateUnitCount))
    {
        value /= 1000.0;
        unit_index++;
    }
    return {value, kHashrateUnits[unit_index]};
}

} // namespace PMHelpers
