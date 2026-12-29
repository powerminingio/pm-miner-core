// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file frequency_governor.h
 * @brief Thermal / power-budget / regulator-warning frequency governor (1 Hz)
 *
 * The thermal controller only actuates fans. Above the fan's authority the governor backs
 * the ASIC frequency off while the board is too hot, drawing over the USB-PD contract, or
 * near a regulator's current or input limit, and restores it once the condition has
 * cleared for a sustained period.
 *
 * Pure policy: PowerSupervisor (components/supervision) reads the inputs, applies
 * the returned step with MiningCoordinator::adjustFrequency(), and reports whether
 * it took.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

#include "power_sample_filter.h"

namespace PMCore
{

/// MHz per step. One step is ~2.5% of a 400 MHz operating point.
static constexpr uint32_t kGovernorStepMhz = 10U;
/// Never back off below this fraction of the base frequency; past that the
/// problem is not something a frequency step is going to fix.
static constexpr float kGovernorMinFraction = 0.6f;
/// Cycles (= seconds) between steps, in either direction.
static constexpr uint32_t kGovernorStepIntervalCycles = 5U;
/// Sustained clear cycles before restoring frequency or re-arming the latch.
static constexpr uint32_t kGovernorClearCycles = 30U;
/// Fraction of the PD contract above which we start backing off. The whole
/// contract: the source is rated for it, and 0.90 throttled turbo on draws
/// (27.03 W of 30 W) that the contract covers.
static constexpr float kPdBudgetBackoff = 1.00f;
/// Where a PD back-off aims, so the step does not land on the back-off line.
static constexpr float kPdBudgetTarget = 0.95f;
/// ...and below which the draw after the next restore step must land before a
/// PD back-off unwinds. Projected, not the present draw: at 0.75 of the present
/// draw, turbo (~0.8 of a 30 W contract) could never unwind any back-off at all.
static constexpr float kPdBudgetClear = 0.95f;
/// Consecutive samples with a regulator's latched warning before the governor
/// backs off: one is a glitch.
static constexpr uint8_t kGovernorGlitchSamples = 2U;

struct GovernorInputs
{
    bool rail_gated;          ///< Hash rail down: nothing to govern
    bool thermal_backoff;     ///< WARNING / CRITICAL / SHUTDOWN, or every fan stalled
    bool fans_all_stalled;    ///< Debounced all-fans-stalled: go straight to the floor
    bool vr_current_warn;     ///< A hash regulator's over-current warning this pass
    bool vr_input_warn;       ///< Its supply under-voltage warning this pass (no UV fault)
    float budget_w;           ///< USB-PD contract in watts; 0 disables the power half
    bool has_power_sample;    ///< READ_PIN was read this pass
    float power_sample_w;     ///< ...and its value
    uint32_t live_freq_mhz;   ///< The ASIC clock now; 0 = unknown, skip the pass
};

enum class GovernorAction : uint8_t
{
    NONE,
    BACK_OFF,
    RESTORE
};

/// Why a back-off is taken, in precedence order.
enum class GovernorCause : uint8_t
{
    THERMAL,    ///< Too hot, or every fan stalled
    PD_BUDGET,  ///< Drawing over the USB-PD contract
    VR_CURRENT, ///< A regulator's over-current warning, sustained
    VR_INPUT    ///< A regulator's supply under-voltage warning, sustained
};

/// "thermal", "pd budget", "vr current", "input voltage"
const char *governorCauseName(GovernorCause cause);

struct GovernorStep
{
    GovernorAction action;
    uint32_t target_mhz;      ///< BACK_OFF / RESTORE: the clock to set
    GovernorCause cause;      ///< BACK_OFF: why
    float input_w;            ///< Median input power used for the decision (0 = none)
    bool sustained_clear;     ///< Clear for kGovernorClearCycles: the thermal latch may re-arm
    bool clock_moved_externally; ///< A mode / manual change became the new base
};

class FrequencyGovernor
{
  public:
    /// One 1 Hz pass. Apply a BACK_OFF / RESTORE target, then call applied().
    GovernorStep step(const GovernorInputs &in);

    /// Whether the clock change from step() took (adjustFrequency() returned ESP_OK).
    void applied(const GovernorStep &step, bool ok);

    bool throttled() const
    {
        return throttled_;
    }
    bool powerLimited() const
    {
        return throttled_ && power_limited_;
    }
    bool currentLimited() const
    {
        return throttled_ && current_limited_;
    }
    bool inputLimited() const
    {
        return throttled_ && input_limited_;
    }
    bool currentWarnSustained() const
    {
        return current_warn_sustained_;
    }
    bool inputWarnSustained() const
    {
        return input_warn_sustained_;
    }
    /// Test probe: no firmware caller.
    uint32_t baseFrequencyMhz() const
    {
        return base_freq_mhz_;
    }
    uint32_t clearCycles() const
    {
        return clear_cycles_;
    }

  private:
    void resetLimits();
    // One helper per phase of step(), in the order it runs them.
    void holdWhileRailGated();
    void updateWarnDebounce(const GovernorInputs &in);
    /// Adds this pass's READ_PIN sample and returns the median draw (0 = none yet).
    float medianInputPower(const GovernorInputs &in);
    void noteExternalClockMove(uint32_t live_freq, GovernorStep *out);
    void backOffStep(const GovernorInputs &in, float input_w, bool power_backoff, bool may_step,
                     GovernorStep *out);
    void restoreStep(const GovernorInputs &in, float input_w, bool may_step, GovernorStep *out);

    uint32_t base_freq_mhz_ = 0U;  ///< Restore target, frozen while a back-off holds
    bool throttled_ = false;       ///< The governor is why the clock is below the base
    bool power_limited_ = false;   ///< The back-off was for the USB-PD budget
    bool current_limited_ = false; ///< ...for a regulator's over-current warning
    bool input_limited_ = false;   ///< ...for a supply under-voltage warning
    uint32_t clear_cycles_ = 0U;   ///< Consecutive cycles in which nothing wanted a back-off
    uint32_t cycles_since_step_ = 0U;
    uint32_t last_set_mhz_ = 0U;   ///< What the governor last set, to see outside changes
    uint8_t current_warn_samples_ = 0U;
    uint8_t input_warn_samples_ = 0U;
    bool current_warn_sustained_ = false;
    bool input_warn_sustained_ = false;
    /// READ_PIN, one per cycle. Every power decision uses its median: one reading is not the draw,
    /// and a single high one must not size a large step.
    PowerSampleMedian input_power_median_ = {};
};

} // namespace PMCore
