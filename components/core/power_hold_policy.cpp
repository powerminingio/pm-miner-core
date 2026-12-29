// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_hold_policy.cpp
 * @brief Hold and restart policy for thermal, regulator and fan faults
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "power_hold_policy.h"

namespace PMCore
{

namespace
{

/// What a hold waits on besides its minimum time, and for how long it must hold.
enum class ResumeWhen : uint8_t
{
    MIN_HOLD_ONLY = 0U,
    COOL,      ///< kHoldCoolS of cool readings
    VR_COMM,   ///< kHoldVrCommGoodS of answers from the regulators
    INPUT_OK,  ///< kHoldInputGoodS of good supply voltage
    PD_CONTRACT_OK, ///< kHoldPdContractGoodS of the boot contract and a good supply
};

struct CauseRule
{
    uint32_t window_s;     ///< Restart budget window
    uint8_t max_restarts;  ///< Automatic restarts per window; the next trip latches
    bool latches;          ///< false: the budget is never enforced
    uint32_t min_hold_s;   ///< Shortest hold
    ResumeWhen resume;     ///< The condition that must also have held
};

constexpr CauseRule kRules[static_cast<uint8_t>(HoldCause::COUNT)] = {
    {kHoldHourS, 3U, true, kHoldThermalMinS, ResumeWhen::COOL},               // THERMAL
    {kHoldHourS, 2U, true, kHoldThermalMinS, ResumeWhen::COOL},               // VR_OVER_TEMP
    {kHoldDayS, 1U, true, kHoldVrElectricalMinS, ResumeWhen::MIN_HOLD_ONLY},  // VR_OVER_CURRENT
    {kHoldDayS, 1U, true, kHoldVrElectricalMinS, ResumeWhen::MIN_HOLD_ONLY},  // VR_OVER_VOLTAGE
    {kHoldHourS, 3U, true, kHoldVrElectricalMinS, ResumeWhen::MIN_HOLD_ONLY}, // VR_POWER_GOOD
    {kHoldHourS, 3U, true, kHoldVrElectricalMinS, ResumeWhen::VR_COMM},       // VR_COMM
    {kHoldHourS, 0U, false, kHoldVrElectricalMinS, ResumeWhen::INPUT_OK},     // INPUT_POWER
    {0U, 0U, false, 0U, ResumeWhen::PD_CONTRACT_OK},                          // PD_CONTRACT
    {0U, 0U, false, 0U, ResumeWhen::COOL},                                    // THERMAL_SENSORS
    {0U, 0U, false, 0U, ResumeWhen::MIN_HOLD_ONLY},                           // FANS (level)
};

/// Whether @p when is met this second, and how long it must stay met.
bool conditionMet(ResumeWhen when, const HoldInputs &in, uint32_t *out_good_s)
{
    switch (when)
    {
    case ResumeWhen::COOL:
        *out_good_s = kHoldCoolS;
        return in.cool;
    case ResumeWhen::VR_COMM:
        *out_good_s = kHoldVrCommGoodS;
        return in.vr_comm_ok;
    case ResumeWhen::INPUT_OK:
        *out_good_s = kHoldInputGoodS;
        return in.input_ok;
    case ResumeWhen::PD_CONTRACT_OK:
        *out_good_s = kHoldPdContractGoodS;
        return in.pd_contract_ok;
    case ResumeWhen::MIN_HOLD_ONLY:
    default:
        *out_good_s = 0U;
        return true;
    }
}

} // namespace

PowerHoldPolicy::PowerHoldPolicy() : causes_{}
{
}

void PowerHoldPolicy::onTrip(HoldCause cause, uint32_t now_s)
{
    const uint8_t index = static_cast<uint8_t>(cause);
    if ((index >= static_cast<uint8_t>(HoldCause::COUNT)) || (cause == HoldCause::FANS))
    {
        return;
    }
    CauseState &state = causes_[index];
    if (state.holding)
    {
        return;
    }

    // Drop the oldest trip once the history is full; it is always the one
    // furthest outside the window.
    if (state.trip_count == kHoldTripHistory)
    {
        for (uint8_t i = 1U; i < kHoldTripHistory; i++)
        {
            state.trips_s[i - 1U] = state.trips_s[i];
        }
        state.trip_count = static_cast<uint8_t>(kHoldTripHistory - 1U);
    }
    state.trips_s[state.trip_count] = now_s;
    state.trip_count = static_cast<uint8_t>(state.trip_count + 1U);

    uint8_t recent = 0U;
    for (uint8_t i = 0U; i < state.trip_count; i++)
    {
        if ((now_s - state.trips_s[i]) < kRules[index].window_s)
        {
            recent = static_cast<uint8_t>(recent + 1U);
        }
    }

    state.holding = true;
    state.held_since_s = now_s;
    state.good_since_s = 0U;
    if (kRules[index].latches && (recent > kRules[index].max_restarts))
    {
        state.latched = true;
    }
}

void PowerHoldPolicy::tick(uint32_t now_s, const HoldInputs &inputs)
{
    causes_[static_cast<uint8_t>(HoldCause::FANS)].holding = inputs.fans_all_stalled;

    for (uint8_t index = 0U; index < static_cast<uint8_t>(HoldCause::FANS); index++)
    {
        CauseState &state = causes_[index];
        if (!state.holding || state.latched)
        {
            continue;
        }
        const CauseRule &rule = kRules[index];

        uint32_t needed_good_s = 0U;
        bool good = true;
        if (!conditionMet(rule.resume, inputs, &needed_good_s))
        {
            state.good_since_s = 0U;
            good = false;
        }
        else if (needed_good_s > 0U)
        {
            if (state.good_since_s == 0U)
            {
                state.good_since_s = (now_s == 0U) ? 1U : now_s;
            }
            good = (now_s - state.good_since_s) >= needed_good_s;
        }
        else
        {
            // No condition beyond the minimum hold.
        }

        if (good && ((now_s - state.held_since_s) >= rule.min_hold_s))
        {
            state.holding = false;
            state.good_since_s = 0U;
        }
    }
}

void PowerHoldPolicy::restartMining()
{
    for (CauseState &state : causes_)
    {
        state = CauseState{};
    }
}

bool PowerHoldPolicy::holding() const
{
    for (const CauseState &state : causes_)
    {
        if (state.holding)
        {
            return true;
        }
    }
    return false;
}

bool PowerHoldPolicy::holding(HoldCause cause) const
{
    const uint8_t index = static_cast<uint8_t>(cause);
    return (index < static_cast<uint8_t>(HoldCause::COUNT)) && causes_[index].holding;
}

bool PowerHoldPolicy::latched(HoldCause cause) const
{
    const uint8_t index = static_cast<uint8_t>(cause);
    return (index < static_cast<uint8_t>(HoldCause::COUNT)) && causes_[index].latched;
}

bool PowerHoldPolicy::anyLatched() const
{
    for (const CauseState &state : causes_)
    {
        if (state.latched)
        {
            return true;
        }
    }
    return false;
}

} // namespace PMCore
