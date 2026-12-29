// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file vr_supervision_policy.h
 * @brief Which hash-regulator samples trip a hold, debounced per regulator
 *
 * Pure decisions for PMSupervision::PowerSupervisor's 1 Hz pass: the caller reads each regulator,
 * passes the sample in, and turns the verdict into holds, fault codes and CLEAR_FAULTS.
 * No driver, registry or FreeRTOS dependency, so the rules are host-testable.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMVoltageRegulator
{

/// Consecutive 1 Hz samples a regulator must be silent before `vr_comm_lost`:
/// the transport already retries and resets the bus, so a short gap is noise.
static constexpr uint8_t kVrCommTripSamples = 10U;
/// Consecutive samples of power-good lost / under-voltage on a running rail.
static constexpr uint8_t kVrPowerGoodTripSamples = 2U;
/// The same for a regulator that watches its own power-good pin: its monitor gets this
/// long to see the rail come back and reset the chips; a rail still down then holds.
static constexpr uint8_t kVrPowerGoodSelfMonitoredTripSamples = 10U;
/// Consecutive samples of a supply too low or too high before the input hold.
static constexpr uint8_t kVrInputTripSamples = 2U;

/// Count consecutive bad samples, saturating; 0 on a good one.
uint8_t countConsecutiveBad(bool bad, uint8_t count);

/// One regulator, one pass.
struct VrSample
{
    uint16_t faults;              ///< getFaults(): VRFault bits
    bool answering;               ///< Fresh telemetry (getInputVoltage() >= 0)
    float vin_v;                  ///< getInputVoltage()
    bool monitors_own_power_good; ///< Recovers its own PGOOD (a driver with its own PGOOD GPIO)
};

/// The pass as a whole.
struct VrSupervisionContext
{
    bool gated;             ///< The hash-power gate holds the rail off
    bool pd_hold;           ///< A USB-PD contract-change hold is in force
    bool pd_vr_grace;       ///< Within the grace after a contract change: silence is its symptom
    float input_ov_limit_v; ///< Highest supply voltage that is still the contract
};

/// Per-regulator debounce counters, kept by the caller between passes.
struct VrDebounce
{
    uint8_t comm_bad;
    uint8_t power_good_bad;
};

struct VrVerdict
{
    bool silent;                ///< COMMUNICATION is set (tracked gated or not)
    bool comm_trip;             ///< Silent for kVrCommTripSamples outside the PD grace
    bool clear_input_faults;    ///< Supply bits latched: CLEAR_FAULTS, judge the next sample afresh
    bool input_warn;            ///< Supply under-voltage warning
    bool input_low;             ///< Supply under-voltage fault
    bool input_high;            ///< Supply over the contract limit, or VIN_OV
    bool over_current_trip;     ///< Over-current fault, power-good or not
    bool over_current_warn;     ///< Over-current warning: back off, and CLEAR_FAULTS
    bool power_good_trip;       ///< Rail dropped or sagged on its own for two samples
    bool power_good_lost;       ///< ...reported as power-good lost (else under-voltage)
    bool over_temp_trip;        ///< Over-temperature that shut the rail off
    bool over_voltage_trip;     ///< Over-voltage that shut the rail off
    bool clear_latched_over_voltage; ///< OV bit with power-good fine: history, CLEAR_FAULTS
};

/**
 * @brief Judge one regulator sample
 *
 * @param debounce Counters for this regulator, or nullptr past the tracked count (then
 *                 nothing debounced trips: no comm or power-good trip)
 */
VrVerdict evaluateVrSample(const VrSample &sample, const VrSupervisionContext &context,
                           VrDebounce *debounce);

/**
 * @brief Whether the supply has been bad long enough to hold
 *
 * Not counted while the sink reports a changed contract, or in the pass that just
 * re-requested it: that input is the contract change, held for on its own.
 *
 * @param bad_samples consecutive bad passes, updated
 */
bool inputSupplyTrips(bool input_low, bool input_high, bool pd_changed, bool pd_reasserted,
                      uint8_t *bad_samples);

} // namespace PMVoltageRegulator
