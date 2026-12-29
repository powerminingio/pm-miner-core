// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_voltage_resolver.h
 * @brief Board-agnostic resolution of the ASIC core voltage
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include <cmath>
#include <cstdint>

namespace PMGateway
{

/// Upper plausibility bound for a per-ASIC core voltage, in Volts.
static constexpr float kAsicVoltageMaxPlausibleV = 3.0f;

/**
 * @brief Is @p voltage_v a plausible per-ASIC core voltage?
 *
 * Zero is rejected, which is where this differs from the temperature rule: 0 C is a real cold-start
 * reading, but a 0 V core rail means the chip is not powered, and "0.000 V" printed beside a 0.930
 * V target reads like a measurement rather than the absence of one. Negatives are rejected because
 * every source signals "no reading" with -1.0f: the IAsicDriver::getChipVoltage() default, the
 * A3197's out-of-range cache, and the dumb/gpio_pgood/SiC450 regulator getters.
 *
 * The upper bound catches two things a per-chip readout must never show: a corrupt PMBus word that
 * still decoded inside the SiC450's own 0..48 V acceptance window, and a rail voltage that was
 * never divided by the series chip count. The highest legitimate per-ASIC setpoint is Bitaxe
 * Gamma's 1.166 V, so this bound cannot reject a real reading.
 */
inline bool isPlausibleAsicVoltageV(float voltage_v)
{
    return std::isfinite(static_cast<double>(voltage_v)) && voltage_v > 0.0f &&
           voltage_v <= kAsicVoltageMaxPlausibleV;
}

/**
 * @brief Resolve the ASIC core voltage for one chip.
 *
 * Drivers with on-die voltage telemetry (the A3197's PVT) report it through
 * IAsicDriver::getChipVoltage(), and that value wins so per-chip resolution is kept.
 *
 * The BM13xx drivers have no on-die voltage register at all and inherit the interface
 * default of -1.0f. On those boards the only real measurement of the core rail is the
 * regulator's own ADC -- PMBus READ_VOUT on the SiC450/TPS546/TPS536 boards -- which the
 * gateway already publishes as mining.voltage. Falling back to it is what lets every
 * ASIC-labelled voltage readout show a value without per-board special-casing, and it is a
 * genuine measurement (934-939 mV against a 930 mV setpoint on Bitcube BM1373), not the
 * setpoint echoed back. Callers must not pass a regulator that only reports its setpoint;
 * see IVoltageRegulator::hasOutputVoltageTelemetry().
 *
 * Unlike resolveAsicTemperatureC(), the fallback is validated too rather than passed
 * through: its source shares the -1.0f sentinel with the ASIC side, so an unvalidated
 * pass-through would put -1 V in the JSON. The result is therefore always either plausible
 * or NAN.
 *
 * Takes the fallback as a value rather than a registry or a regulator so callers resolve
 * the regulator once per status build instead of once per chip, so this header stays free
 * of the voltage_regulator dependency, and so the decision itself stays unit-testable.
 *
 * @param asic          ASIC driver, may be nullptr
 * @param chip_index    Chip index (0-based)
 * @param vr_per_asic_v Fallback from the primary regulator, already converted to per-ASIC
 *                      volts by the caller; may be NAN
 * @return Voltage in Volts, or NAN when no source has a plausible reading
 */
inline float resolveAsicVoltageV(const PMAsic::IAsicDriver *asic, uint8_t chip_index,
                                 float vr_per_asic_v)
{
    if (asic != nullptr)
    {
        const float on_die_v = asic->getChipVoltage(chip_index);
        if (isPlausibleAsicVoltageV(on_die_v))
        {
            return on_die_v;
        }
    }
    if (isPlausibleAsicVoltageV(vr_per_asic_v))
    {
        return vr_per_asic_v;
    }
    return NAN;
}

} // namespace PMGateway
