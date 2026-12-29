// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file vr_supervision_policy.cpp
 * @brief Hash-regulator hold decisions (see vr_supervision_policy.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "vr_supervision_policy.h"

#include "vr_interface.h"

namespace PMVoltageRegulator
{

namespace
{

bool has(uint16_t faults, VRFault bit)
{
    return (faults & static_cast<uint16_t>(bit)) != 0U;
}

} // namespace

uint8_t countConsecutiveBad(bool bad, uint8_t count)
{
    if (!bad)
    {
        return 0U;
    }
    return (count < UINT8_MAX) ? static_cast<uint8_t>(count + 1U) : count;
}

VrVerdict evaluateVrSample(const VrSample &sample, const VrSupervisionContext &context,
                           VrDebounce *debounce)
{
    VrVerdict verdict = {};
    const uint16_t faults = sample.faults;

    // Silence is tracked gated or not: a hold for it can only end once the
    // regulator has been heard from again.
    verdict.silent = has(faults, VRFault::COMMUNICATION);
    if (debounce != nullptr)
    {
        debounce->comm_bad =
            countConsecutiveBad(verdict.silent && !context.pd_vr_grace, debounce->comm_bad);
        verdict.comm_trip = debounce->comm_bad >= kVrCommTripSamples;
    }

    // The supply, gated or not: it is the same supply either way. The STATUS
    // bits latch, so clear them once seen and judge the next sample afresh;
    // READ_VIN is live and catches a source that switched voltage.
    if (sample.answering)
    {
        verdict.clear_input_faults = (faults & kVrInputFaultMask) != 0U;
        verdict.input_warn = has(faults, VRFault::INPUT_UV_WARN);
        verdict.input_low = has(faults, VRFault::INPUT_UV_FAULT);
        verdict.input_high = (sample.vin_v > context.input_ov_limit_v) || has(faults, VRFault::INPUT_OV);
    }

    // The rest only while the rail runs (a regulator may count its own gated
    // 0 V output as a fault) and while the regulator is actually answering. A
    // contract change drops the rail before the gate closes; that is not a
    // power-good fault of the regulator's.
    if (context.gated || verdict.silent || context.pd_hold)
    {
        if (debounce != nullptr)
        {
            debounce->power_good_bad = 0U;
        }
        return verdict;
    }

    // Over-current is decoded from the fault bit alone (the warning has its own
    // flag), so it trips with or without power-good: a regulator set to retry
    // after an OC fault can come back up between two polls.
    verdict.over_current_trip = has(faults, VRFault::OVER_CURRENT);
    // The warning latches until CLEAR_FAULTS: clear it once seen so the next
    // pass tells "still near the limit" from "was, once".
    verdict.over_current_warn = has(faults, VRFault::OVER_CURRENT_WARN);

    const bool pg_lost = has(faults, VRFault::POWER_GOOD_LOST);
    const bool under_voltage = has(faults, VRFault::UNDER_VOLTAGE);
    // A supply problem drops the rail too; it is reported as the input.
    const uint16_t named_causes = static_cast<uint16_t>(
        static_cast<uint16_t>(VRFault::OVER_TEMP) | static_cast<uint16_t>(VRFault::OVER_VOLTAGE) |
        static_cast<uint16_t>(VRFault::OVER_CURRENT) | static_cast<uint16_t>(VRFault::INPUT_UV_FAULT) |
        static_cast<uint16_t>(VRFault::INPUT_OV));

    // A rail that dropped out (or sagged) on its own, with no PMBus cause named,
    // for two samples in a row. A cause that is named is reported as itself
    // below. A regulator that watches its own PGOOD pin gets ten samples for its
    // monitor to see the rail return; one that stays down holds all the same.
    if (debounce != nullptr)
    {
        const bool bad = (pg_lost || under_voltage) && ((faults & named_causes) == 0U);
        debounce->power_good_bad = countConsecutiveBad(bad, debounce->power_good_bad);
        // Only a power-good loss waits for the monitor; it does nothing for a sag.
        const uint8_t trip_samples = (sample.monitors_own_power_good && pg_lost)
                                         ? kVrPowerGoodSelfMonitoredTripSamples
                                         : kVrPowerGoodTripSamples;
        verdict.power_good_trip = debounce->power_good_bad >= trip_samples;
        verdict.power_good_lost = pg_lost;
    }

    // Over-temperature and over-voltage only count when they shut the rail off,
    // on every regulator. A warning alone is not trusted: a regulator's OV warning
    // can latch on every voltage move (VOUT_COMMAND is written before the limits
    // follow), which would hold hashing at every boot.
    if (pg_lost)
    {
        verdict.over_temp_trip = has(faults, VRFault::OVER_TEMP);
        verdict.over_voltage_trip = has(faults, VRFault::OVER_VOLTAGE);
    }
    // An OV bit while power-good holds is history. The SiC450 latches a real OV *fault*
    // and restarts in ~13 ms on every A3197 reset; left latched, the next power-good
    // loss, however caused, would be named an over-voltage.
    verdict.clear_latched_over_voltage = !pg_lost && has(faults, VRFault::OVER_VOLTAGE);
    return verdict;
}

bool inputSupplyTrips(bool input_low, bool input_high, bool pd_changed, bool pd_reasserted,
                      uint8_t *bad_samples)
{
    const bool input_bad = (input_low || input_high) && !pd_changed && !pd_reasserted;
    *bad_samples = countConsecutiveBad(input_bad, *bad_samples);
    return *bad_samples >= kVrInputTripSamples;
}

} // namespace PMVoltageRegulator
