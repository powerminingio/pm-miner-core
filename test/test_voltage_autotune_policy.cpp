// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_voltage_autotune_policy.cpp
 * @brief Host tests for the voltage autotune policy
 *
 * Pinned: a step only on a window mean below green, one step at a time, never above the
 * ceiling; settle_s after a step; settled after hold_s of green windows; a dip after settling
 * steps again; no-reading seconds delay a window; an ineligible second or a mode switch
 * starts over.
 */

#include "voltage_autotune_policy.h"
#include "host_test.h"

using namespace PMCore;

namespace
{

// Small numbers so a test reads in seconds: settle 3 s, 4-sample windows, hold 8 s.
AutotuneLimits limits()
{
    return {360U, 0.995f, 3U, 4U, 8U, 2U};
}

AutotuneInputs hashing(float quality, uint32_t voltage_mv, uint32_t mode = 1U)
{
    return {true, mode, quality, voltage_mv};
}

/// Ticks until a raise comes out or `max` ticks pass; returns ticks used (0 = none).
int ticksUntilRaise(VoltageAutotunePolicy &policy, const AutotuneInputs &in, int max,
                    AutotuneStep *out)
{
    for (int i = 1; i <= max; i++)
    {
        *out = policy.tick(in);
        if (out->raise)
        {
            return i;
        }
    }
    return 0;
}

} // namespace

TEST(green_unit_never_steps_and_settles_after_the_hold)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    AutotuneStep step = {};
    // settle 3 + two 4-sample windows = 11 s to 8 s of green.
    for (int i = 0; i < 7; i++)
    {
        step = policy.tick(hashing(0.997f, 336U));
        ASSERT_FALSE(step.raise);
    }
    ASSERT_TRUE(policy.state() == AutotuneState::HOLDING);
    for (int i = 0; i < 4; i++)
    {
        step = policy.tick(hashing(0.997f, 336U));
        ASSERT_FALSE(step.raise);
    }
    ASSERT_TRUE(policy.state() == AutotuneState::SETTLED);
    ASSERT_EQ(policy.heldS(), 8U);
}

TEST(window_below_green_raises_one_step_after_settle_plus_window)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 336U), 20, &step), 7); // 3 + 4
    ASSERT_EQ(step.target_mv, 338U);
    ASSERT_TRUE(step.window_mean < 0.995f);
    ASSERT_TRUE(policy.state() == AutotuneState::TUNING);
}

TEST(after_a_raise_it_waits_settle_then_a_whole_window)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 336U), 20, &step), 7);
    policy.applied(true);
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 338U), 20, &step), 7);
    ASSERT_EQ(step.target_mv, 340U);
}

TEST(mean_decides_not_a_single_dip)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    for (int i = 0; i < 3; i++)
    {
        (void)policy.tick(hashing(0.997f, 336U)); // settle
    }
    // One reading at 0.993 among 0.997s: mean 0.996, green.
    ASSERT_FALSE(policy.tick(hashing(0.993f, 336U)).raise);
    ASSERT_FALSE(policy.tick(hashing(0.997f, 336U)).raise);
    ASSERT_FALSE(policy.tick(hashing(0.997f, 336U)).raise);
    ASSERT_FALSE(policy.tick(hashing(0.997f, 336U)).raise);
    ASSERT_TRUE(policy.state() == AutotuneState::HOLDING);
}

TEST(never_above_the_ceiling)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 359U), 20, &step), 7);
    ASSERT_EQ(step.target_mv, 360U); // one step would be 361
    policy.applied(true);
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 360U), 30, &step), 0);
    ASSERT_TRUE(policy.state() == AutotuneState::AT_CEILING);
    // A voltage set above the ceiling some other way is never raised either.
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 380U), 30, &step), 0);
}

TEST(green_at_the_ceiling_still_settles)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    AutotuneStep step = {};
    // 27 ticks = settle + six whole windows, so the green ones below start a fresh window.
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 360U), 27, &step), 0);
    ASSERT_TRUE(policy.state() == AutotuneState::AT_CEILING);
    for (int i = 0; i < 8; i++)
    {
        (void)policy.tick(hashing(0.997f, 360U));
    }
    ASSERT_TRUE(policy.state() == AutotuneState::SETTLED);
}

TEST(dip_after_settling_steps_again_and_restarts_the_hold)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    for (int i = 0; i < 11; i++)
    {
        (void)policy.tick(hashing(0.997f, 336U));
    }
    ASSERT_TRUE(policy.state() == AutotuneState::SETTLED);
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 336U), 10, &step), 4); // one window
    ASSERT_EQ(step.target_mv, 338U);
    ASSERT_EQ(policy.heldS(), 0U);
}

TEST(seconds_without_a_reading_delay_the_window)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    for (int i = 0; i < 3; i++)
    {
        (void)policy.tick(hashing(0.990f, 336U)); // settle
    }
    for (int i = 0; i < 3; i++)
    {
        ASSERT_FALSE(policy.tick(hashing(0.990f, 336U)).raise);
    }
    for (int i = 0; i < 10; i++)
    {
        ASSERT_FALSE(policy.tick(hashing(-1.0f, 336U)).raise); // a chip without a reading
    }
    ASSERT_TRUE(policy.tick(hashing(0.990f, 336U)).raise); // the fourth sample
}

TEST(an_ineligible_second_starts_over)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    for (int i = 0; i < 6; i++)
    {
        (void)policy.tick(hashing(0.990f, 336U)); // settle, then 3 samples
    }
    AutotuneInputs held = hashing(0.990f, 336U);
    held.eligible = false;
    ASSERT_FALSE(policy.tick(held).raise);
    ASSERT_TRUE(policy.state() == AutotuneState::IDLE);
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.990f, 336U), 20, &step), 7); // settle again
}

TEST(a_mode_switch_starts_over)
{
    VoltageAutotunePolicy policy;
    policy.configure(limits());
    for (int i = 0; i < 11; i++)
    {
        (void)policy.tick(hashing(0.997f, 336U, 1U));
    }
    ASSERT_TRUE(policy.state() == AutotuneState::SETTLED);
    (void)policy.tick(hashing(0.997f, 330U, 0U));
    ASSERT_TRUE(policy.state() == AutotuneState::TUNING);
    ASSERT_EQ(policy.heldS(), 0U);
}

TEST(no_step_size_means_no_autotune)
{
    VoltageAutotunePolicy policy;
    AutotuneLimits l = limits();
    l.step_mv = 0U;
    policy.configure(l);
    AutotuneStep step = {};
    ASSERT_EQ(ticksUntilRaise(policy, hashing(0.5f, 336U), 30, &step), 0);
    ASSERT_TRUE(policy.state() == AutotuneState::IDLE);
}

TEST(published_status_round_trips)
{
    const AutotuneStatus out = {AutotuneState::AT_CEILING, 360U, 360U, 0.9912f, 0U};
    publishAutotuneStatus(out);
    const AutotuneStatus in = autotuneStatus();
    ASSERT_TRUE(in.state == AutotuneState::AT_CEILING);
    ASSERT_EQ(in.voltage_mv, 360U);
    ASSERT_EQ(in.max_voltage_mv, 360U);
    ASSERT_TRUE(in.quality_mean > 0.9911f && in.quality_mean < 0.9913f);
    ASSERT_STREQ(autotuneStateName(in.state), "at_ceiling");
}

PM_HOST_TEST_MAIN()
