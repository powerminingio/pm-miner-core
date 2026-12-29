// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_vr_supervision_policy.cpp
 * @brief Host tests for the per-regulator hold decisions of the 1 Hz power-hold pass
 *
 * Rules pinned:
 *  - a gated rail's own 0 V output is not a power-good or under-voltage fault
 *  - over-voltage and over-temperature count only when they dropped power-good
 *  - over-current trips without power-good (a retrying regulator comes back between polls)
 *  - silence trips vr_comm_lost after 10 samples, never inside the PD contract-change grace
 *  - a supply problem is not counted on the pass that saw or re-requested a contract change
 *  - a regulator that recovers its own PGOOD (TPS53679) keeps that path
 */

#include "host_test.h"
#include "vr_interface.h"
#include "vr_supervision_policy.h"

using namespace PMVoltageRegulator;

namespace
{

constexpr uint16_t bit(VRFault fault)
{
    return static_cast<uint16_t>(fault);
}

VrSample sample(uint16_t faults, float vin_v = 12.0f)
{
    VrSample s = {};
    s.faults = faults;
    s.vin_v = vin_v;
    s.answering = vin_v >= 0.0f;
    return s;
}

VrSupervisionContext running()
{
    return VrSupervisionContext{false, false, false, 13.2f};
}

} // namespace

TEST(silence_trips_after_ten_samples)
{
    VrDebounce debounce = {};
    for (int i = 0; i < 9; i++)
    {
        ASSERT_FALSE(evaluateVrSample(sample(bit(VRFault::COMMUNICATION), -1.0f), running(), &debounce)
                         .comm_trip);
    }
    ASSERT_TRUE(
        evaluateVrSample(sample(bit(VRFault::COMMUNICATION), -1.0f), running(), &debounce).comm_trip);
}

TEST(one_answer_resets_the_silence_count)
{
    VrDebounce debounce = {};
    for (int i = 0; i < 9; i++)
    {
        (void)evaluateVrSample(sample(bit(VRFault::COMMUNICATION), -1.0f), running(), &debounce);
    }
    (void)evaluateVrSample(sample(0U), running(), &debounce);
    ASSERT_FALSE(
        evaluateVrSample(sample(bit(VRFault::COMMUNICATION), -1.0f), running(), &debounce).comm_trip);
}

TEST(silence_inside_the_pd_grace_never_trips)
{
    VrSupervisionContext context = running();
    context.pd_vr_grace = true;
    VrDebounce debounce = {};
    for (int i = 0; i < 30; i++)
    {
        const VrVerdict v = evaluateVrSample(sample(bit(VRFault::COMMUNICATION), -1.0f), context, &debounce);
        ASSERT_TRUE(v.silent);
        ASSERT_FALSE(v.comm_trip);
    }
}

TEST(gated_rail_ignores_power_good_and_under_voltage)
{
    VrSupervisionContext context = running();
    context.gated = true;
    VrDebounce debounce = {};
    for (int i = 0; i < 5; i++)
    {
        const VrVerdict v = evaluateVrSample(
            sample(bit(VRFault::POWER_GOOD_LOST) | bit(VRFault::UNDER_VOLTAGE)), context, &debounce);
        ASSERT_FALSE(v.power_good_trip);
    }
    ASSERT_EQ(debounce.power_good_bad, 0U);
}

TEST(pd_hold_ignores_the_rail_drop)
{
    VrSupervisionContext context = running();
    context.pd_hold = true;
    VrDebounce debounce = {};
    for (int i = 0; i < 3; i++)
    {
        ASSERT_FALSE(evaluateVrSample(sample(bit(VRFault::POWER_GOOD_LOST)), context, &debounce)
                         .power_good_trip);
    }
}

TEST(power_good_lost_on_a_running_rail_trips_on_the_second_sample)
{
    VrDebounce debounce = {};
    ASSERT_FALSE(evaluateVrSample(sample(bit(VRFault::POWER_GOOD_LOST)), running(), &debounce)
                     .power_good_trip);
    const VrVerdict v = evaluateVrSample(sample(bit(VRFault::POWER_GOOD_LOST)), running(), &debounce);
    ASSERT_TRUE(v.power_good_trip);
    ASSERT_TRUE(v.power_good_lost);
}

TEST(under_voltage_alone_is_reported_as_under_voltage)
{
    VrDebounce debounce = {};
    (void)evaluateVrSample(sample(bit(VRFault::UNDER_VOLTAGE)), running(), &debounce);
    const VrVerdict v = evaluateVrSample(sample(bit(VRFault::UNDER_VOLTAGE)), running(), &debounce);
    ASSERT_TRUE(v.power_good_trip);
    ASSERT_FALSE(v.power_good_lost);
}

TEST(named_cause_is_reported_as_itself_not_as_power_good)
{
    VrDebounce debounce = {};
    const uint16_t faults = bit(VRFault::POWER_GOOD_LOST) | bit(VRFault::OVER_TEMP);
    (void)evaluateVrSample(sample(faults), running(), &debounce);
    const VrVerdict v = evaluateVrSample(sample(faults), running(), &debounce);
    ASSERT_FALSE(v.power_good_trip);
    ASSERT_TRUE(v.over_temp_trip);
}

TEST(over_voltage_and_over_temp_count_only_with_power_good_lost)
{
    VrDebounce debounce = {};
    // The SiC450 OV warning latches on every voltage move; with power-good up it holds nothing.
    VrVerdict v = evaluateVrSample(sample(bit(VRFault::OVER_VOLTAGE) | bit(VRFault::OVER_TEMP)), running(),
                                   &debounce);
    ASSERT_FALSE(v.over_voltage_trip);
    ASSERT_FALSE(v.over_temp_trip);
    v = evaluateVrSample(sample(bit(VRFault::OVER_VOLTAGE) | bit(VRFault::POWER_GOOD_LOST)), running(),
                         &debounce);
    ASSERT_TRUE(v.over_voltage_trip);
    ASSERT_FALSE(v.clear_latched_over_voltage); // it shut the rail off: reported, not cleared
}

// Every A3197 reset latches a real SiC450 OV *fault* while the rail restarts within ~13 ms. Left
// latched, a power-good loss minutes later would be held as vr_over_voltage. Seen with power-good
// held, it is cleared.
TEST(an_over_voltage_bit_with_power_good_held_is_cleared_as_history)
{
    VrDebounce debounce = {};
    const VrVerdict v = evaluateVrSample(sample(bit(VRFault::OVER_VOLTAGE)), running(), &debounce);
    ASSERT_TRUE(v.clear_latched_over_voltage);
    ASSERT_FALSE(v.over_voltage_trip);
}

TEST(over_current_trips_without_power_good)
{
    VrDebounce debounce = {};
    const VrVerdict v = evaluateVrSample(sample(bit(VRFault::OVER_CURRENT)), running(), &debounce);
    ASSERT_TRUE(v.over_current_trip);
}

TEST(over_current_warning_backs_off_and_clears)
{
    VrDebounce debounce = {};
    const VrVerdict v = evaluateVrSample(sample(bit(VRFault::OVER_CURRENT_WARN)), running(), &debounce);
    ASSERT_TRUE(v.over_current_warn);
    ASSERT_FALSE(v.over_current_trip);
}

TEST(regulator_that_recovers_its_own_power_good_keeps_that_path)
{
    VrDebounce debounce = {};
    VrSample s = sample(bit(VRFault::POWER_GOOD_LOST));
    s.monitors_own_power_good = true;
    for (int i = 0; i < 5; i++)
    {
        ASSERT_FALSE(evaluateVrSample(s, running(), &debounce).power_good_trip);
    }
    // Back in time for the monitor: the count starts again.
    s.faults = 0U;
    ASSERT_FALSE(evaluateVrSample(s, running(), &debounce).power_good_trip);
    ASSERT_EQ(debounce.power_good_bad, 0U);
}

// A self-monitored rail that never came back raised nothing at all.
TEST(a_self_monitored_rail_that_stays_down_holds_after_ten_samples)
{
    VrDebounce debounce = {};
    VrSample s = sample(bit(VRFault::POWER_GOOD_LOST));
    s.monitors_own_power_good = true;
    for (uint8_t i = 1U; i < kVrPowerGoodSelfMonitoredTripSamples; i++)
    {
        ASSERT_FALSE(evaluateVrSample(s, running(), &debounce).power_good_trip);
    }
    const VrVerdict v = evaluateVrSample(s, running(), &debounce);
    ASSERT_TRUE(v.power_good_trip);
    ASSERT_TRUE(v.power_good_lost);
}

// An under-voltage on the self-monitored SiC450 must hold after 2 s, not 10. The monitor watches
// the pin; a sag with power-good up is not its case.
TEST(a_self_monitored_rail_still_trips_under_voltage_after_two_samples)
{
    VrDebounce debounce = {};
    VrSample s = sample(bit(VRFault::UNDER_VOLTAGE));
    s.monitors_own_power_good = true;
    ASSERT_FALSE(evaluateVrSample(s, running(), &debounce).power_good_trip);
    const VrVerdict v = evaluateVrSample(s, running(), &debounce);
    ASSERT_TRUE(v.power_good_trip);
    ASSERT_FALSE(v.power_good_lost);
}

TEST(supply_bits_are_judged_gated_or_not_and_cleared)
{
    VrSupervisionContext context = running();
    context.gated = true;
    const VrVerdict v = evaluateVrSample(
        sample(bit(VRFault::INPUT_UV_FAULT) | bit(VRFault::INPUT_UV_WARN)), context, nullptr);
    ASSERT_TRUE(v.input_low);
    ASSERT_TRUE(v.input_warn);
    ASSERT_TRUE(v.clear_input_faults);
}

TEST(supply_above_the_contract_reads_high)
{
    const VrVerdict high = evaluateVrSample(sample(0U, 15.1f), running(), nullptr);
    ASSERT_TRUE(high.input_high);
    ASSERT_FALSE(high.clear_input_faults);
    const VrVerdict ok = evaluateVrSample(sample(0U, 12.1f), running(), nullptr);
    ASSERT_FALSE(ok.input_high);
}

TEST(silent_regulator_is_not_judged_on_supply)
{
    const VrVerdict v =
        evaluateVrSample(sample(bit(VRFault::COMMUNICATION) | bit(VRFault::INPUT_OV), -1.0f), running(), nullptr);
    ASSERT_FALSE(v.input_high);
    ASSERT_FALSE(v.clear_input_faults);
}

TEST(untracked_regulator_never_trips_debounced_holds)
{
    for (int i = 0; i < 20; i++)
    {
        const VrVerdict v = evaluateVrSample(
            sample(bit(VRFault::COMMUNICATION) | bit(VRFault::POWER_GOOD_LOST), -1.0f), running(), nullptr);
        ASSERT_FALSE(v.comm_trip);
        ASSERT_FALSE(v.power_good_trip);
    }
}

TEST(input_supply_trips_on_the_second_bad_pass)
{
    uint8_t bad = 0U;
    ASSERT_FALSE(inputSupplyTrips(true, false, false, false, &bad));
    ASSERT_TRUE(inputSupplyTrips(true, false, false, false, &bad));
    ASSERT_FALSE(inputSupplyTrips(false, false, false, false, &bad));
    ASSERT_EQ(bad, 0U);
}

TEST(input_supply_ignores_the_contract_change_passes)
{
    uint8_t bad = 0U;
    ASSERT_FALSE(inputSupplyTrips(false, true, true, false, &bad)); // contract changed
    ASSERT_FALSE(inputSupplyTrips(false, true, false, true, &bad)); // just re-requested
    ASSERT_EQ(bad, 0U);
    ASSERT_FALSE(inputSupplyTrips(false, true, false, false, &bad));
    ASSERT_TRUE(inputSupplyTrips(false, true, false, false, &bad));
}

TEST(count_saturates)
{
    ASSERT_EQ(countConsecutiveBad(true, 255U), 255U);
    ASSERT_EQ(countConsecutiveBad(true, 3U), 4U);
    ASSERT_EQ(countConsecutiveBad(false, 9U), 0U);
}

PM_HOST_TEST_MAIN()
