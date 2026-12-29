// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_version_bits_window.cpp
 * @brief Host tests for VersionBitsWindow
 *
 * Pins the window the 30 s telemetry line reports: min, max, distinct values capped at
 * 128, the "rolling not expanding" rule (all equal and more than five) and the reset.
 */

#include "mining/version_bits_window.h"

#include <cstdint>
#include "host_test.h"

using PMMining::VersionBitsWindow;

TEST(empty_window)
{
    const VersionBitsWindow window = {};
    ASSERT_EQ(window.total(), 0U);
    ASSERT_EQ(window.uniqueCount(), 0U);
    ASSERT_EQ(window.minBits(), UINT16_MAX);
    ASSERT_EQ(window.maxBits(), 0U);
    ASSERT_TRUE(!window.rollingStuck());
}

TEST(min_max_and_distinct_values)
{
    VersionBitsWindow window = {};
    window.record(5U);
    window.record(2U);
    window.record(5U);
    window.record(9U);
    ASSERT_EQ(window.total(), 4U);
    ASSERT_EQ(window.minBits(), 2U);
    ASSERT_EQ(window.maxBits(), 9U);
    ASSERT_EQ(window.uniqueCount(), 3U);
    ASSERT_TRUE(!window.rollingStuck());
}

TEST(distinct_values_cap_at_128)
{
    VersionBitsWindow window = {};
    for (uint32_t vb = 0U; vb < 200U; vb++)
    {
        window.record(static_cast<uint16_t>(vb));
    }
    ASSERT_EQ(VersionBitsWindow::kMaxUniqueVbits, 128U);
    ASSERT_EQ(window.uniqueCount(), 128U);
    ASSERT_EQ(window.total(), 200U);
    // Min and max still follow every result past the cap.
    ASSERT_EQ(window.maxBits(), 199U);
}

TEST(stuck_needs_more_than_five_equal_results)
{
    VersionBitsWindow window = {};
    for (uint32_t i = 0U; i < 5U; i++)
    {
        window.record(7U);
    }
    ASSERT_TRUE(!window.rollingStuck());
    window.record(7U);
    ASSERT_TRUE(window.rollingStuck());
    window.record(8U);
    ASSERT_TRUE(!window.rollingStuck());
}

TEST(reset_starts_a_new_window)
{
    VersionBitsWindow window = {};
    window.record(3U);
    window.record(4U);
    window.reset();
    ASSERT_EQ(window.total(), 0U);
    ASSERT_EQ(window.uniqueCount(), 0U);
    ASSERT_EQ(window.minBits(), UINT16_MAX);
    ASSERT_EQ(window.maxBits(), 0U);
    // Values from the old window are not remembered as seen.
    window.record(3U);
    ASSERT_EQ(window.uniqueCount(), 1U);
}

PM_HOST_TEST_MAIN()
