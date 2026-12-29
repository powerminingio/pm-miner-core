// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_temperature_resolver.h
 * @brief Board-agnostic resolution of the ASIC die temperature
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include <cmath>
#include <cstdint>

namespace PMGateway
{

/**
 * @brief Resolve the ASIC die temperature for one chip.
 *
 * Drivers with an on-die sensor (the A3197's PVT) report it through
 * IAsicDriver::getChipTemperature(), and that value wins so per-chip resolution is kept.
 *
 * The BM13xx drivers have no on-die sensor and return a negative sentinel (-1.0f; A3197 uses
 * -273.0f when its PVT read is out of range). On those boards the die temperature is measured by an
 * external sensor wired to the ASIC's temperature-diode pins and bound to the "asic" thermal zone:
 * the EMC2101 remote-diode channel on Bitaxe Gamma, a TMP1075 on NerdQAxe++. Falling back to that
 * zone is what lets every ASIC-labelled readout show a value without per-board special-casing.
 *
 * Takes the fallback as a value rather than a controller so callers resolve the zone once
 * per chain instead of once per chip, and so the decision itself stays unit-testable.
 *
 * @param asic             ASIC driver, may be nullptr
 * @param chip_index       Chip index (0-based)
 * @param asic_zone_temp_c Fallback from asicZoneTemperatureC(), may be NAN
 * @return Temperature in degrees C, or NAN when no source has a reading
 */
inline float resolveAsicTemperatureC(const PMAsic::IAsicDriver *asic, uint8_t chip_index,
                                     float asic_zone_temp_c)
{
    if (asic != nullptr)
    {
        const float on_die_c = asic->getChipTemperature(chip_index);
        if (std::isfinite(static_cast<double>(on_die_c)) && on_die_c >= 0.0f)
        {
            return on_die_c;
        }
    }
    return asic_zone_temp_c;
}

} // namespace PMGateway
