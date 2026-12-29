// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file frequency_governor.cpp
 * @brief Frequency governor policy (see frequency_governor.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "frequency_governor.h"

namespace PMCore
{

namespace
{

uint8_t countBad(bool bad, uint8_t count)
{
    if (!bad)
    {
        return 0U;
    }
    return (count < UINT8_MAX) ? static_cast<uint8_t>(count + 1U) : count;
}

} // namespace

const char *governorCauseName(GovernorCause cause)
{
    switch (cause)
    {
    case GovernorCause::THERMAL:
        return "thermal";
    case GovernorCause::PD_BUDGET:
        return "pd budget";
    case GovernorCause::VR_CURRENT:
        return "vr current";
    case GovernorCause::VR_INPUT:
    default:
        return "input voltage";
    }
}

void FrequencyGovernor::resetLimits()
{
    throttled_ = false;
    power_limited_ = false;
    current_limited_ = false;
    input_limited_ = false;
    clear_cycles_ = 0U;
}

void FrequencyGovernor::holdWhileRailGated()
{
    cycles_since_step_ = 0U;
    current_warn_samples_ = 0U;
    powerMedianReset(&input_power_median_);
    current_warn_sustained_ = false;
    input_warn_samples_ = 0U;
    input_warn_sustained_ = false;
}

void FrequencyGovernor::updateWarnDebounce(const GovernorInputs &in)
{
    // A single sample over the line is a glitch: the regulator's warning bits
    // latch on a sub-second current peak or supply sag.
    current_warn_samples_ = countBad(in.vr_current_warn, current_warn_samples_);
    current_warn_sustained_ = current_warn_samples_ >= kGovernorGlitchSamples;
    input_warn_samples_ = countBad(in.vr_input_warn, input_warn_samples_);
    input_warn_sustained_ = input_warn_samples_ >= kGovernorGlitchSamples;
}

float FrequencyGovernor::medianInputPower(const GovernorInputs &in)
{
    // Power: what the regulator pulls on its input against the contract. READ_PIN
    // is one reading and sometimes reads high, so the draw is the median of the
    // last few: 0 until there are enough of them.
    float input_w = 0.0f;
    if (in.budget_w > 0.0f)
    {
        if (in.has_power_sample)
        {
            powerMedianAdd(&input_power_median_, in.power_sample_w);
        }
        if (!powerMedianGet(input_power_median_, &input_w))
        {
            input_w = 0.0f;
        }
    }
    return input_w;
}

void FrequencyGovernor::noteExternalClockMove(uint32_t live_freq, GovernorStep *out)
{
    // While not holding a back-off, whatever the operator has set IS the target.
    // A clock more than a step away from what the governor set was moved by
    // someone else (a mode change, a manual frequency): that is the new target,
    // so the restore must not climb back to the old mode's frequency.
    if (throttled_ && (last_set_mhz_ != 0U))
    {
        const uint32_t moved =
            (live_freq > last_set_mhz_) ? (live_freq - last_set_mhz_) : (last_set_mhz_ - live_freq);
        if (moved > kGovernorStepMhz)
        {
            out->clock_moved_externally = true;
            resetLimits();
        }
    }
    if (!throttled_)
    {
        base_freq_mhz_ = live_freq;
    }
}

void FrequencyGovernor::backOffStep(const GovernorInputs &in, float input_w, bool power_backoff,
                                    bool may_step, GovernorStep *out)
{
    const uint32_t live_freq = in.live_freq_mhz;
    clear_cycles_ = 0U;
    const uint32_t floor_mhz =
        static_cast<uint32_t>(static_cast<float>(base_freq_mhz_) * kGovernorMinFraction);
    // A fixed step is too slow when the overshoot is large: against an undersized supply contract
    // the board can brown out before it converges. Power is close to linear in frequency at fixed
    // voltage, so aim at the frequency that fits the budget; the fixed step is the minimum move.
    uint32_t step_mhz = kGovernorStepMhz;
    if (power_backoff && (input_w > 0.0f) && (in.budget_w > 0.0f))
    {
        const float scale = (in.budget_w * kPdBudgetTarget) / input_w;
        const uint32_t proportional = static_cast<uint32_t>(static_cast<float>(live_freq) * scale);
        if (proportional < live_freq)
        {
            const uint32_t drop = live_freq - proportional;
            step_mhz = (drop > kGovernorStepMhz) ? drop : kGovernorStepMhz;
        }
    }

    // Nothing is moving air: go straight to the floor.
    if (in.fans_all_stalled && (live_freq > floor_mhz))
    {
        step_mhz = live_freq - floor_mhz;
    }

    // Over the contract must not wait out the settle interval either.
    const bool urgent = power_backoff || in.fans_all_stalled;
    if ((may_step || urgent) && (live_freq > floor_mhz))
    {
        out->action = GovernorAction::BACK_OFF;
        out->target_mhz = (live_freq > (floor_mhz + step_mhz)) ? (live_freq - step_mhz) : floor_mhz;
        if (in.thermal_backoff)
        {
            out->cause = GovernorCause::THERMAL;
        }
        else if (power_backoff)
        {
            out->cause = GovernorCause::PD_BUDGET;
        }
        else
        {
            out->cause = current_warn_sustained_ ? GovernorCause::VR_CURRENT : GovernorCause::VR_INPUT;
        }
    }
}

void FrequencyGovernor::restoreStep(const GovernorInputs &in, float input_w, bool may_step,
                                    GovernorStep *out)
{
    const uint32_t live_freq = in.live_freq_mhz;
    // Restore gate: what the draw would be one step up. A PD back-off unwinds only
    // with hysteresis below the back-off line; any other back-off only must not
    // step straight into a PD back-off. Gating every cause on the present draw
    // held turbo throttled forever after one warning, and each later warning
    // ratcheted it another step down.
    bool power_clear = true;
    if ((in.budget_w > 0.0f) && (input_w > 0.0f))
    {
        const float projected_w =
            (input_w * static_cast<float>(live_freq + kGovernorStepMhz)) / static_cast<float>(live_freq);
        const float clear_fraction = (throttled_ && power_limited_) ? kPdBudgetClear : kPdBudgetBackoff;
        power_clear = projected_w < (in.budget_w * clear_fraction);
    }

    if (!power_clear)
    {
        // The next step up would land over the clear line: hold, do not restore.
        clear_cycles_ = 0U;
        return;
    }

    clear_cycles_++;
    if (clear_cycles_ < kGovernorClearCycles)
    {
        return;
    }

    // Sustained clear: the protection may fire again, and any back-off unwinds.
    out->sustained_clear = true;

    if (may_step && (live_freq < base_freq_mhz_))
    {
        out->action = GovernorAction::RESTORE;
        out->target_mhz =
            ((live_freq + kGovernorStepMhz) < base_freq_mhz_) ? (live_freq + kGovernorStepMhz) : base_freq_mhz_;
    }
    else if (live_freq >= base_freq_mhz_)
    {
        // Already back at the target (or the operator moved it there themselves).
        throttled_ = false;
    }
}

GovernorStep FrequencyGovernor::step(const GovernorInputs &in)
{
    GovernorStep out = {GovernorAction::NONE, 0U, GovernorCause::THERMAL, 0.0f, false, false};

    // Nothing to govern while the hash rail is down. Reset the step timer so the
    // first step after the rail comes back is not taken instantly.
    if (in.rail_gated)
    {
        holdWhileRailGated();
        return out;
    }

    updateWarnDebounce(in);

    const float input_w = medianInputPower(in);
    out.input_w = input_w;
    const bool power_backoff = (input_w > 0.0f) && (input_w > (in.budget_w * kPdBudgetBackoff));

    const uint32_t live_freq = in.live_freq_mhz;
    if (live_freq == 0U)
    {
        return out;
    }

    noteExternalClockMove(live_freq, &out);

    cycles_since_step_++;
    const bool may_step = cycles_since_step_ >= kGovernorStepIntervalCycles;
    // Near the regulator's current limit, or the supply sagging toward its
    // under-voltage limit: step down before it trips. Fixed steps, since neither
    // is a budget to aim at the way the PD contract is.
    const bool current_backoff = current_warn_sustained_ || input_warn_sustained_;

    if (in.thermal_backoff || power_backoff || current_backoff)
    {
        backOffStep(in, input_w, power_backoff, may_step, &out);
    }
    else
    {
        restoreStep(in, input_w, may_step, &out);
    }
    return out;
}

void FrequencyGovernor::applied(const GovernorStep &step, bool ok)
{
    if (!ok || (step.action == GovernorAction::NONE))
    {
        return;
    }

    // The readings describe the old clock; urgent steps skip the settle interval,
    // so they must not step again on them.
    powerMedianReset(&input_power_median_);
    last_set_mhz_ = step.target_mhz;
    cycles_since_step_ = 0U;

    if (step.action == GovernorAction::BACK_OFF)
    {
        throttled_ = true;
        power_limited_ = (step.cause == GovernorCause::PD_BUDGET);
        current_limited_ = (step.cause == GovernorCause::VR_CURRENT);
        input_limited_ = (step.cause == GovernorCause::VR_INPUT);
        return;
    }

    clear_cycles_ = 0U;
    if (step.target_mhz >= base_freq_mhz_)
    {
        throttled_ = false;
    }
}

} // namespace PMCore
