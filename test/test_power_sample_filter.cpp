// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_power_sample_filter.cpp
 * @brief Host tests for the input-power median the PD-budget governor uses
 *
 * The governor reads SiC450 READ_PIN once a second; these tests check that
 * one or two outliers cannot move what it acts on, and a sustained change can.
 */

#include "core/power_sample_filter.h"

#include <cmath>
#include <cstdio>
#include "host_test.h"

using namespace PMCore;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

void add(PowerSampleMedian &filter, const float *watts, int n)
{
    for (int i = 0; i < n; i++)
    {
        powerMedianAdd(&filter, watts[i]);
    }
}

float median(const PowerSampleMedian &filter)
{
    float out = -1.0F;
    ASSERT_TRUE(powerMedianGet(filter, &out));
    return out;
}

} // namespace

TEST(not_valid_below_three_samples)
{
    PowerSampleMedian filter = {};
    float out = 123.0F;
    ASSERT_TRUE(!powerMedianGet(filter, &out));
    powerMedianAdd(&filter, 26.0F);
    powerMedianAdd(&filter, 26.0F);
    ASSERT_TRUE(!powerMedianGet(filter, &out));
    ASSERT_NEAR(out, 123.0F, 1e-4);
    powerMedianAdd(&filter, 26.0F);
    ASSERT_NEAR(median(filter), 26.0F, 1e-4);
}

TEST(single_spike_is_ignored)
{
    PowerSampleMedian filter = {};
    const float watts[] = {26.0F, 26.1F, 40.0F, 25.9F, 26.0F};
    add(filter, watts, 5);
    ASSERT_NEAR(median(filter), 26.0F, 1e-4);
}

TEST(single_spike_is_ignored_at_three_samples)
{
    PowerSampleMedian filter = {};
    const float watts[] = {26.0F, 40.0F, 26.2F};
    add(filter, watts, 3);
    ASSERT_NEAR(median(filter), 26.2F, 1e-4);
}

TEST(two_spikes_in_five_are_ignored)
{
    PowerSampleMedian filter = {};
    const float watts[] = {40.0F, 26.0F, 35.0F, 26.0F, 26.0F};
    add(filter, watts, 5);
    ASSERT_NEAR(median(filter), 26.0F, 1e-4);
}

TEST(low_glitch_is_ignored)
{
    PowerSampleMedian filter = {};
    const float watts[] = {31.0F, 31.0F, 2.0F, 31.0F, 31.0F};
    add(filter, watts, 5);
    ASSERT_NEAR(median(filter), 31.0F, 1e-4);
}

TEST(sustained_rise_moves_median_in_three_samples)
{
    PowerSampleMedian filter = {};
    const float before[] = {26.0F, 26.0F, 26.0F, 26.0F, 26.0F};
    add(filter, before, 5);
    powerMedianAdd(&filter, 32.0F);
    powerMedianAdd(&filter, 32.0F);
    ASSERT_NEAR(median(filter), 26.0F, 1e-4);
    powerMedianAdd(&filter, 32.0F);
    ASSERT_NEAR(median(filter), 32.0F, 1e-4);
}

TEST(invalid_readings_are_ignored)
{
    PowerSampleMedian filter = {};
    powerMedianAdd(&filter, -1.0F);
    powerMedianAdd(&filter, 0.0F);
    powerMedianAdd(&filter, std::nanf(""));
    ASSERT_TRUE(filter.count == 0U);
    const float watts[] = {27.0F, -1.0F, 28.0F, std::nanf(""), 29.0F};
    add(filter, watts, 5);
    ASSERT_TRUE(filter.count == 3U);
    ASSERT_NEAR(median(filter), 28.0F, 1e-4);
}

TEST(reset_empties_it)
{
    PowerSampleMedian filter = {};
    const float watts[] = {30.0F, 30.0F, 30.0F, 30.0F};
    add(filter, watts, 4);
    powerMedianReset(&filter);
    float out = 0.0F;
    ASSERT_TRUE(!powerMedianGet(filter, &out));
    const float after[] = {20.0F, 20.0F, 20.0F};
    add(filter, after, 3);
    ASSERT_NEAR(median(filter), 20.0F, 1e-4);
}

TEST(even_count_uses_lower_middle)
{
    PowerSampleMedian filter = {};
    const float watts[] = {30.0F, 10.0F, 40.0F, 20.0F};
    add(filter, watts, 4);
    ASSERT_NEAR(median(filter), 20.0F, 1e-4);
}

TEST(ring_keeps_only_the_newest_five)
{
    PowerSampleMedian filter = {};
    const float old_values[] = {50.0F, 50.0F, 50.0F, 50.0F, 50.0F};
    add(filter, old_values, 5);
    const float new_values[] = {10.0F, 11.0F, 12.0F, 13.0F, 14.0F};
    add(filter, new_values, 5);
    ASSERT_TRUE(filter.count == kPowerMedianWindow);
    ASSERT_NEAR(median(filter), 12.0F, 1e-4);
}

TEST(null_arguments_are_safe)
{
    PowerSampleMedian filter = {};
    powerMedianAdd(nullptr, 26.0F);
    powerMedianReset(nullptr);
    const float watts[] = {26.0F, 26.0F, 26.0F};
    add(filter, watts, 3);
    ASSERT_TRUE(!powerMedianGet(filter, nullptr));
}

PM_HOST_TEST_MAIN()
