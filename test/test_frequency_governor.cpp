// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_frequency_governor.cpp
 * @brief Host tests for the thermal / PD-budget / regulator-warning frequency governor
 *
 * Rules pinned:
 *  - one warning sample is a glitch; two in a row back off
 *  - over the PD budget steps proportionally toward 95 % and does not wait out the interval
 *  - a non-PD back-off restores against the back-off line, so turbo is not ratcheted down
 *  - a clock moved by someone else (mode change) becomes the new base
 *  - every fan stalled drops straight to the floor
 */

#include "frequency_governor.h"
#include "host_test.h"

using namespace PMCore;

namespace
{

GovernorInputs at(uint32_t freq)
{
    GovernorInputs in = {};
    in.live_freq_mhz = freq;
    return in;
}

GovernorInputs withPower(uint32_t freq, float budget_w, float draw_w)
{
    GovernorInputs in = at(freq);
    in.budget_w = budget_w;
    in.has_power_sample = true;
    in.power_sample_w = draw_w;
    return in;
}

/// Run passes until a step comes out (or `max` passes), applying it as the firmware would.
GovernorStep runUntilStep(FrequencyGovernor &gov, const GovernorInputs &in, int max, int *passes)
{
    for (int i = 1; i <= max; i++)
    {
        const GovernorStep step = gov.step(in);
        if (step.action != GovernorAction::NONE)
        {
            gov.applied(step, true);
            *passes = i;
            return step;
        }
    }
    *passes = max + 1;
    return GovernorStep{GovernorAction::NONE, 0U, GovernorCause::THERMAL, 0.0f, false, false};
}

} // namespace

TEST(single_current_warning_is_a_glitch)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(600U);
    for (int i = 0; i < 10; i++)
    {
        in.vr_current_warn = (i % 2) == 0; // never two in a row
        ASSERT_TRUE(gov.step(in).action == GovernorAction::NONE);
    }
    ASSERT_FALSE(gov.throttled());
}

TEST(sustained_current_warning_backs_off_one_step)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(600U);
    in.vr_current_warn = true;
    int passes = 0;
    const GovernorStep step = runUntilStep(gov, in, 20, &passes);
    ASSERT_TRUE(step.action == GovernorAction::BACK_OFF);
    ASSERT_EQ(step.target_mhz, 590U);
    ASSERT_TRUE(step.cause == GovernorCause::VR_CURRENT);
    ASSERT_EQ(passes, static_cast<int>(kGovernorStepIntervalCycles)); // waits out the settle interval
    ASSERT_TRUE(gov.currentLimited());
    ASSERT_TRUE(gov.currentWarnSustained());
}

TEST(sustained_input_warning_is_its_own_cause)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(600U);
    in.vr_input_warn = true;
    int passes = 0;
    const GovernorStep step = runUntilStep(gov, in, 20, &passes);
    ASSERT_TRUE(step.cause == GovernorCause::VR_INPUT);
    ASSERT_TRUE(gov.inputLimited());
    ASSERT_FALSE(gov.currentLimited());
}

TEST(over_budget_steps_proportionally_and_urgently)
{
    FrequencyGovernor gov;
    // 36 W against a 30 W contract: aim at 0.95 * 30 / 36 of 600 MHz = 475 MHz.
    const GovernorInputs in = withPower(600U, 30.0f, 36.0f);
    GovernorStep step = gov.step(in);
    if (step.action == GovernorAction::NONE)
    {
        step = gov.step(in); // the median needs a few samples
    }
    if (step.action == GovernorAction::NONE)
    {
        step = gov.step(in);
    }
    ASSERT_TRUE(step.action == GovernorAction::BACK_OFF);
    ASSERT_TRUE(step.cause == GovernorCause::PD_BUDGET);
    ASSERT_EQ(step.target_mhz, 475U);
    gov.applied(step, true);
    ASSERT_TRUE(gov.powerLimited());
}

TEST(back_off_never_goes_below_sixty_percent_of_base)
{
    FrequencyGovernor gov;
    // 100 W against 10 W would aim at 57 MHz; the floor is 360 MHz.
    const GovernorInputs in = withPower(600U, 10.0f, 100.0f);
    GovernorStep step = {};
    for (int i = 0; i < 5 && step.action == GovernorAction::NONE; i++)
    {
        step = gov.step(in);
    }
    ASSERT_EQ(step.target_mhz, 360U);
}

TEST(all_fans_stalled_go_straight_to_the_floor)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(500U);
    in.thermal_backoff = true;
    in.fans_all_stalled = true;
    const GovernorStep step = gov.step(in); // urgent: no settle interval
    ASSERT_TRUE(step.action == GovernorAction::BACK_OFF);
    ASSERT_EQ(step.target_mhz, 300U);
    ASSERT_TRUE(step.cause == GovernorCause::THERMAL);
}

TEST(failed_clock_change_leaves_the_governor_unthrottled)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(500U);
    in.thermal_backoff = true;
    in.fans_all_stalled = true;
    const GovernorStep step = gov.step(in);
    gov.applied(step, false);
    ASSERT_FALSE(gov.throttled());
}

TEST(restore_waits_for_thirty_clear_cycles_then_steps_up)
{
    FrequencyGovernor gov;
    GovernorInputs hot = at(600U);
    hot.thermal_backoff = true;
    int passes = 0;
    GovernorStep step = runUntilStep(gov, hot, 20, &passes);
    ASSERT_EQ(step.target_mhz, 590U);

    GovernorInputs cool = at(590U);
    step = runUntilStep(gov, cool, 100, &passes);
    ASSERT_TRUE(step.action == GovernorAction::RESTORE);
    ASSERT_TRUE(step.sustained_clear);
    ASSERT_EQ(step.target_mhz, 600U);
    ASSERT_EQ(passes, static_cast<int>(kGovernorClearCycles));
    ASSERT_FALSE(gov.throttled()); // back at the base: fully unwound
}

TEST(thermal_back_off_restores_under_load_below_the_contract)
{
    // Turbo at ~80 % of its contract: a thermal back-off must still unwind, not be ratcheted down
    // with every warning.
    FrequencyGovernor gov;
    GovernorInputs hot = withPower(620U, 30.0f, 24.0f);
    hot.thermal_backoff = true;
    int passes = 0;
    GovernorStep step = runUntilStep(gov, hot, 20, &passes);
    ASSERT_EQ(step.target_mhz, 610U);

    const GovernorInputs cool = withPower(610U, 30.0f, 23.6f);
    step = runUntilStep(gov, cool, 100, &passes);
    ASSERT_TRUE(step.action == GovernorAction::RESTORE);
    ASSERT_EQ(step.target_mhz, 620U);
}

TEST(pd_back_off_unwinds_only_below_the_clear_line)
{
    FrequencyGovernor gov;
    GovernorInputs over = withPower(600U, 30.0f, 31.0f);
    GovernorStep step = {};
    for (int i = 0; i < 5 && step.action == GovernorAction::NONE; i++)
    {
        step = gov.step(over);
    }
    gov.applied(step, true);
    ASSERT_TRUE(gov.powerLimited());

    // One step up would land at 0.97 of the contract: above the 0.95 clear line, hold.
    const uint32_t backed = step.target_mhz;
    const float near_w = 0.97f * 30.0f * static_cast<float>(backed) / static_cast<float>(backed + 10U);
    int passes = 0;
    step = runUntilStep(gov, withPower(backed, 30.0f, near_w), 100, &passes);
    ASSERT_TRUE(step.action == GovernorAction::NONE);
    ASSERT_TRUE(gov.throttled());
}

TEST(clock_moved_externally_becomes_the_new_base)
{
    FrequencyGovernor gov;
    GovernorInputs hot = at(620U);
    hot.thermal_backoff = true;
    int passes = 0;
    (void)runUntilStep(gov, hot, 20, &passes); // 610, throttled
    ASSERT_TRUE(gov.throttled());

    const GovernorStep step = gov.step(at(430U)); // the user switched to quiet
    ASSERT_TRUE(step.clock_moved_externally);
    ASSERT_FALSE(gov.throttled());
    ASSERT_EQ(gov.baseFrequencyMhz(), 430U);
}

TEST(gated_rail_resets_the_warning_filters)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(600U);
    in.vr_current_warn = true;
    (void)gov.step(in);
    (void)gov.step(in);
    ASSERT_TRUE(gov.currentWarnSustained());
    GovernorInputs gated = in;
    gated.rail_gated = true;
    ASSERT_TRUE(gov.step(gated).action == GovernorAction::NONE);
    ASSERT_FALSE(gov.currentWarnSustained());
}

TEST(unknown_clock_skips_the_pass)
{
    FrequencyGovernor gov;
    GovernorInputs in = at(0U);
    in.thermal_backoff = true;
    in.fans_all_stalled = true;
    ASSERT_TRUE(gov.step(in).action == GovernorAction::NONE);
}

TEST(cause_names_for_logs)
{
    ASSERT_STREQ(governorCauseName(GovernorCause::THERMAL), "thermal");
    ASSERT_STREQ(governorCauseName(GovernorCause::PD_BUDGET), "pd budget");
    ASSERT_STREQ(governorCauseName(GovernorCause::VR_CURRENT), "vr current");
    ASSERT_STREQ(governorCauseName(GovernorCause::VR_INPUT), "input voltage");
}

PM_HOST_TEST_MAIN()
