// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_adaptive_work_rotation.cpp
 * @brief Host tests for AdaptiveWorkRotation
 *
 * Pins the duplicate identity (dispatch sequence, nonce, version bits), the 256-entry
 * history, tightening after two duplicates down to a 100 ms floor, and relaxing after
 * 40 clean hits, never above the default or back into a rate that produced duplicates.
 */

#include "mining/adaptive_work_rotation.h"

#include <cstdint>
#include "host_test.h"

using PMMining::AdaptiveWorkRotation;

namespace
{

/// A fresh governor at a 500 ms default.
AdaptiveWorkRotation fresh()
{
    AdaptiveWorkRotation rotation(2000U);
    rotation.setDefaultInterval(500U);
    return rotation;
}

/// @p count distinct clean hits on dispatch @p seq.
void cleanHits(AdaptiveWorkRotation *rotation, uint32_t seq, uint32_t count)
{
    for (uint32_t i = 0U; i < count; i++)
    {
        if (rotation->recordHitLocked(seq, 0x10000000U + i, 0U, 1000U))
        {
            throw 1;
        }
    }
}

} // namespace

TEST(constants_are_the_coordinators)
{
    ASSERT_EQ(AdaptiveWorkRotation::kNonceHistorySize, 256U);
    ASSERT_EQ(AdaptiveWorkRotation::kDuplicatesBeforeTighten, 2U);
    ASSERT_EQ(AdaptiveWorkRotation::kCleanHitsBeforeRelax, 40U);
    ASSERT_EQ(AdaptiveWorkRotation::kMinAdaptiveRotationMs, 100U);
    ASSERT_EQ(AdaptiveWorkRotation::kStarvedWarnIntervalMs, 300000U);
}

TEST(reports_the_initial_interval_until_start_sets_the_default)
{
    AdaptiveWorkRotation rotation(2000U);
    ASSERT_EQ(rotation.intervalMs(), 2000U);
    rotation.setDefaultInterval(500U);
    ASSERT_EQ(rotation.intervalMs(), 500U);
    ASSERT_EQ(rotation.duplicateNonces(), 0U);
}

TEST(identity_is_dispatch_nonce_and_version_bits)
{
    AdaptiveWorkRotation rotation = fresh();
    ASSERT_TRUE(!rotation.recordHitLocked(7U, 0xABCDU, 3U, 1000U));
    ASSERT_TRUE(rotation.recordHitLocked(7U, 0xABCDU, 3U, 1000U));
    ASSERT_EQ(rotation.duplicateNonces(), 1U);
    // Another dispatch (another extranonce2) is a different share.
    ASSERT_TRUE(!rotation.recordHitLocked(8U, 0xABCDU, 3U, 1000U));
    // Other version bits too.
    ASSERT_TRUE(!rotation.recordHitLocked(7U, 0xABCDU, 4U, 1000U));
    ASSERT_EQ(rotation.duplicateNonces(), 1U);
}

TEST(history_forgets_after_256_newer_hits)
{
    AdaptiveWorkRotation rotation = fresh();
    ASSERT_TRUE(!rotation.recordHitLocked(1U, 42U, 0U, 1000U));
    cleanHits(&rotation, 2U, 255U);
    // 256 entries: the first is still there.
    ASSERT_TRUE(rotation.recordHitLocked(1U, 42U, 0U, 1000U));
    cleanHits(&rotation, 3U, 1U);
    // The 257th distinct hit overwrote it.
    ASSERT_TRUE(!rotation.recordHitLocked(1U, 42U, 0U, 1000U));
}

TEST(two_duplicates_halve_the_cadence_down_to_100_ms)
{
    AdaptiveWorkRotation rotation = fresh();
    (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
    ASSERT_TRUE(rotation.recordHitLocked(1U, 1U, 0U, 1000U));
    ASSERT_EQ(rotation.intervalMs(), 500U);
    // A clean hit in between does not clear the duplicate count.
    cleanHits(&rotation, 9U, 1U);
    ASSERT_TRUE(rotation.recordHitLocked(1U, 1U, 0U, 1000U));
    ASSERT_EQ(rotation.intervalMs(), 250U);

    for (uint32_t i = 0U; i < 4U; i++)
    {
        (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
        (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
    }
    // 250 -> 125 -> 100 (floor), then it stays there.
    ASSERT_EQ(rotation.intervalMs(), 100U);
}

TEST(relaxing_needs_40_clean_hits_and_stops_short_of_a_bad_rate)
{
    AdaptiveWorkRotation rotation = fresh();
    (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
    (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
    (void)rotation.recordHitLocked(1U, 1U, 0U, 1000U);
    ASSERT_EQ(rotation.intervalMs(), 250U);

    cleanHits(&rotation, 2U, 39U);
    rotation.relaxWorkRotationLocked();
    ASSERT_EQ(rotation.intervalMs(), 250U);

    cleanHits(&rotation, 3U, 1U);
    rotation.relaxWorkRotationLocked();
    // 250 * 1.5 = 375, which is also the ceiling: 500 produced duplicates, so
    // relaxing stops at 500 - 500 / 4.
    ASSERT_EQ(rotation.intervalMs(), 375U);

    cleanHits(&rotation, 4U, 40U);
    rotation.relaxWorkRotationLocked();
    ASSERT_EQ(rotation.intervalMs(), 375U);
}

TEST(never_slower_than_the_default)
{
    AdaptiveWorkRotation rotation = fresh();
    cleanHits(&rotation, 2U, 100U);
    rotation.relaxWorkRotationLocked();
    ASSERT_EQ(rotation.intervalMs(), 500U);
}

PM_HOST_TEST_MAIN()
