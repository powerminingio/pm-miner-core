// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_power_hold_policy.cpp
 * @brief Host tests for the thermal / regulator / fan hold policy
 *
 * The policy is pure with time passed in, so these tests play the governor:
 * they feed trips, tick a fake clock and check hold, resume and latch against
 * docs/ERROR_HANDLING.md (Thermal, Fans, Voltage regulator).
 */

#include "core/power_hold_policy.h"

#include <cstdio>
#include "host_test.h"

using namespace PMCore;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

constexpr uint32_t kT0 = 1000U;

HoldInputs inputs(bool cool, bool fans_all_stalled = false, bool vr_comm_ok = true,
                  bool input_ok = true)
{
    HoldInputs in = {};
    in.cool = cool;
    in.fans_all_stalled = fans_all_stalled;
    in.vr_comm_ok = vr_comm_ok;
    in.input_ok = input_ok;
    return in;
}

/// Ticks once a second over [from, to], cool or not, fans fine.
void run(PowerHoldPolicy &policy, uint32_t from, uint32_t to, bool cool)
{
    for (uint32_t t = from; t <= to; t++)
    {
        policy.tick(t, inputs(cool));
    }
}

/// Ticks once a second over [from, to] with explicit inputs.
void run(PowerHoldPolicy &policy, uint32_t from, uint32_t to, const HoldInputs &in)
{
    for (uint32_t t = from; t <= to; t++)
    {
        policy.tick(t, in);
    }
}

} // namespace

TEST(thermal_waits_for_min_hold_and_cool)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::THERMAL, kT0);
    ASSERT_TRUE(policy.holding(HoldCause::THERMAL));
    // Cool at once: still held until 180 s have passed.
    run(policy, kT0, kT0 + kHoldThermalMinS - 1U, true);
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + kHoldThermalMinS, kT0 + kHoldThermalMinS, true);
    ASSERT_TRUE(!policy.holding());
}

TEST(thermal_needs_60s_continuous_cool)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::THERMAL, kT0);
    run(policy, kT0, kT0 + 200U, false);
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + 201U, kT0 + 250U, true);
    run(policy, kT0 + 251U, kT0 + 251U, false); // one hot reading restarts the 60 s
    run(policy, kT0 + 252U, kT0 + 311U, true);
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + 312U, kT0 + 312U, true);
    ASSERT_TRUE(!policy.holding());
}

TEST(fourth_thermal_trip_in_an_hour_latches)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 3; trip++)
    {
        policy.onTrip(HoldCause::THERMAL, t);
        run(policy, t, t + kHoldThermalMinS, true);
        ASSERT_TRUE(!policy.holding());
        ASSERT_TRUE(!policy.latched(HoldCause::THERMAL));
        t += 300U;
    }
    policy.onTrip(HoldCause::THERMAL, t);
    run(policy, t, t + 3600U, true);
    ASSERT_TRUE(policy.holding());
    ASSERT_TRUE(policy.latched(HoldCause::THERMAL));
    policy.restartMining();
    ASSERT_TRUE(!policy.holding());
    ASSERT_TRUE(!policy.anyLatched());
}

// Losing every temperature reading is not an overheat. It holds on its own cause, resumes once
// readings are back and cool for 60 s (no 180 s minimum), and never latches however often it
// happens, so a flaky sensor cannot stop mining for good.
TEST(sensor_loss_resumes_once_cool_readings_return)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::THERMAL_SENSORS, kT0);
    ASSERT_TRUE(policy.holding(HoldCause::THERMAL_SENSORS));
    ASSERT_TRUE(!policy.holding(HoldCause::THERMAL));
    run(policy, kT0, kT0 + 300U, false); // no reading: "cool" is false
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + 301U, kT0 + 300U + kHoldCoolS, true); // cool from +301
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + 301U + kHoldCoolS, kT0 + 301U + kHoldCoolS, true);
    ASSERT_TRUE(!policy.holding());
}

TEST(sensor_loss_has_no_minimum_hold)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::THERMAL_SENSORS, kT0);
    run(policy, kT0, kT0 + kHoldCoolS, true);
    ASSERT_TRUE(!policy.holding());
}

TEST(sensor_loss_never_latches)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 10; trip++) // ten within the hour
    {
        policy.onTrip(HoldCause::THERMAL_SENSORS, t);
        run(policy, t, t + kHoldCoolS, true);
        ASSERT_TRUE(!policy.holding());
        t += 120U;
    }
    ASSERT_TRUE(!policy.anyLatched());
}

TEST(sensor_loss_does_not_spend_the_overheat_budget)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 5; trip++)
    {
        policy.onTrip(HoldCause::THERMAL_SENSORS, t);
        run(policy, t, t + kHoldCoolS, true);
        t += 120U;
    }
    for (int trip = 0; trip < 3; trip++) // three real overheats still auto-resume
    {
        policy.onTrip(HoldCause::THERMAL, t);
        run(policy, t, t + kHoldThermalMinS, true);
        ASSERT_TRUE(!policy.latched(HoldCause::THERMAL));
        t += 300U;
    }
}

TEST(trips_outside_the_hour_do_not_count)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 6; trip++)
    {
        policy.onTrip(HoldCause::THERMAL, t);
        run(policy, t, t + kHoldThermalMinS, true);
        ASSERT_TRUE(!policy.latched(HoldCause::THERMAL));
        t += 1300U; // at most three inside any hour
    }
}

TEST(retrip_while_holding_is_ignored)
{
    PowerHoldPolicy policy;
    for (uint32_t t = kT0; t < kT0 + 10U; t++)
    {
        policy.onTrip(HoldCause::THERMAL, t); // the fail-safe re-fires every cycle
    }
    ASSERT_TRUE(!policy.latched(HoldCause::THERMAL));
}

TEST(vr_over_temp_allows_two_restarts_per_hour)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 2; trip++)
    {
        policy.onTrip(HoldCause::VR_OVER_TEMP, t);
        run(policy, t, t + kHoldThermalMinS, true);
        ASSERT_TRUE(!policy.holding());
        t += 300U;
    }
    policy.onTrip(HoldCause::VR_OVER_TEMP, t);
    ASSERT_TRUE(policy.latched(HoldCause::VR_OVER_TEMP));
}

TEST(vr_over_current_restarts_once_per_day)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::VR_OVER_CURRENT, kT0);
    run(policy, kT0, kT0 + kHoldVrElectricalMinS - 1U, false);
    ASSERT_TRUE(policy.holding());
    run(policy, kT0 + kHoldVrElectricalMinS, kT0 + kHoldVrElectricalMinS, false);
    ASSERT_TRUE(!policy.holding()); // no cool-down needed
    policy.onTrip(HoldCause::VR_OVER_CURRENT, kT0 + 20U * 3600U);
    ASSERT_TRUE(policy.latched(HoldCause::VR_OVER_CURRENT));

    PowerHoldPolicy next_day;
    next_day.onTrip(HoldCause::VR_OVER_VOLTAGE, kT0);
    run(next_day, kT0, kT0 + kHoldVrElectricalMinS, false);
    next_day.onTrip(HoldCause::VR_OVER_VOLTAGE, kT0 + kHoldDayS);
    ASSERT_TRUE(!next_day.latched(HoldCause::VR_OVER_VOLTAGE));
}

TEST(fans_hold_while_stalled_and_never_latch)
{
    PowerHoldPolicy policy;
    policy.tick(kT0, inputs(true, true));
    ASSERT_TRUE(policy.holding(HoldCause::FANS));
    policy.tick(kT0 + 1U, inputs(true, false));
    ASSERT_TRUE(!policy.holding());
    ASSERT_TRUE(!policy.anyLatched());
}

TEST(vr_power_good_resumes_after_30s_and_latches_on_the_fourth_in_an_hour)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 3; trip++)
    {
        policy.onTrip(HoldCause::VR_POWER_GOOD, t);
        run(policy, t, t + kHoldVrElectricalMinS - 1U, false);
        ASSERT_TRUE(policy.holding(HoldCause::VR_POWER_GOOD));
        run(policy, t + kHoldVrElectricalMinS, t + kHoldVrElectricalMinS, false);
        ASSERT_TRUE(!policy.holding()); // no cool-down: the rail is the problem, not heat
        t += 300U;
    }
    policy.onTrip(HoldCause::VR_POWER_GOOD, t);
    ASSERT_TRUE(policy.latched(HoldCause::VR_POWER_GOOD));
}

TEST(vr_comm_needs_10s_of_answers_before_resuming)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::VR_COMM, kT0);
    // Still silent: held however long it lasts.
    run(policy, kT0, kT0 + 300U, inputs(true, false, false));
    ASSERT_TRUE(policy.holding(HoldCause::VR_COMM));
    // Answers again, but one failed sample restarts the 10 s.
    run(policy, kT0 + 301U, kT0 + 305U, inputs(true));
    run(policy, kT0 + 306U, kT0 + 306U, inputs(true, false, false));
    run(policy, kT0 + 307U, kT0 + 315U, inputs(true));
    ASSERT_TRUE(policy.holding(HoldCause::VR_COMM));
    run(policy, kT0 + 316U, kT0 + 317U, inputs(true));
    ASSERT_TRUE(!policy.holding());
    ASSERT_TRUE(!policy.anyLatched());
}

TEST(vr_comm_short_outage_still_holds_30s)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::VR_COMM, kT0);
    run(policy, kT0, kT0 + kHoldVrElectricalMinS - 1U, inputs(true));
    ASSERT_TRUE(policy.holding(HoldCause::VR_COMM));
    run(policy, kT0 + kHoldVrElectricalMinS, kT0 + kHoldVrElectricalMinS, inputs(true));
    ASSERT_TRUE(!policy.holding());
}

TEST(input_power_waits_30s_good_and_never_latches)
{
    PowerHoldPolicy policy;
    uint32_t t = kT0;
    for (int trip = 0; trip < 8; trip++)
    {
        policy.onTrip(HoldCause::INPUT_POWER, t);
        run(policy, t, t + 120U, inputs(true, false, true, false)); // supply still bad
        ASSERT_TRUE(policy.holding(HoldCause::INPUT_POWER));
        run(policy, t + 121U, t + 121U + kHoldInputGoodS - 1U, inputs(true));
        ASSERT_TRUE(policy.holding(HoldCause::INPUT_POWER));
        run(policy, t + 121U + kHoldInputGoodS, t + 121U + kHoldInputGoodS, inputs(true));
        ASSERT_TRUE(!policy.holding());
        // A charger problem is outside the miner: never a lockout.
        ASSERT_TRUE(!policy.latched(HoldCause::INPUT_POWER));
        t += 200U;
    }
}

TEST(pd_contract_resumes_after_3s_good_without_min_hold_and_never_latches)
{
    PowerHoldPolicy policy;
    HoldInputs bad = inputs(true);
    bad.pd_contract_ok = false;
    HoldInputs good = inputs(true);
    good.pd_contract_ok = true;

    uint32_t t = kT0;
    for (int trip = 0; trip < 8; trip++)
    {
        policy.onTrip(HoldCause::PD_CONTRACT, t);
        run(policy, t, t + 4U, bad); // contract still changed, or regulator silent
        ASSERT_TRUE(policy.holding(HoldCause::PD_CONTRACT));
        run(policy, t + 5U, t + 5U + kHoldPdContractGoodS - 1U, good);
        ASSERT_TRUE(policy.holding(HoldCause::PD_CONTRACT));
        run(policy, t + 5U + kHoldPdContractGoodS, t + 5U + kHoldPdContractGoodS, good);
        ASSERT_TRUE(!policy.holding());
        // The charger renegotiating is outside the miner: never a lockout.
        ASSERT_TRUE(!policy.latched(HoldCause::PD_CONTRACT));
        t += 20U;
    }
}

TEST(pd_contract_good_clock_restarts_on_a_bad_sample)
{
    PowerHoldPolicy policy;
    HoldInputs bad = inputs(true);
    HoldInputs good = inputs(true);
    good.pd_contract_ok = true;
    policy.onTrip(HoldCause::PD_CONTRACT, kT0);
    run(policy, kT0, kT0 + 1U, good);
    run(policy, kT0 + 2U, kT0 + 2U, bad);
    run(policy, kT0 + 3U, kT0 + 3U + kHoldPdContractGoodS - 1U, good);
    ASSERT_TRUE(policy.holding(HoldCause::PD_CONTRACT));
    run(policy, kT0 + 3U + kHoldPdContractGoodS, kT0 + 3U + kHoldPdContractGoodS, good);
    ASSERT_TRUE(!policy.holding());
}

TEST(causes_are_independent)
{
    PowerHoldPolicy policy;
    policy.onTrip(HoldCause::THERMAL, kT0);
    policy.onTrip(HoldCause::VR_OVER_VOLTAGE, kT0);
    run(policy, kT0, kT0 + kHoldVrElectricalMinS, false);
    ASSERT_TRUE(!policy.holding(HoldCause::VR_OVER_VOLTAGE));
    ASSERT_TRUE(policy.holding(HoldCause::THERMAL));
    ASSERT_TRUE(policy.holding());
}

PM_HOST_TEST_MAIN()
