// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_celebration_latches.cpp
 * @brief Host tests for CelebrationLatches
 *
 * The display and LEDs read these: a dismissed block-found celebration keeps its time,
 * and a personal best carries the record it beat.
 */

#include "mining/celebration_latches.h"

#include <cstdint>
#include "host_test.h"

using PMMining::CelebrationLatches;

TEST(nothing_is_latched_at_boot)
{
    const CelebrationLatches latches = {};
    ASSERT_TRUE(!latches.blockFoundActiveLocked());
    ASSERT_EQ(latches.blockFoundLatchedMsLocked(), 0U);
    ASSERT_EQ(latches.personalBestLatchedMsLocked(), 0U);
    ASSERT_EQ(latches.personalBestPreviousLocked(), 0U);
}

TEST(block_found_latches_with_its_time_and_clear_keeps_the_time)
{
    CelebrationLatches latches = {};
    latches.latchBlockFoundLocked(12345U);
    ASSERT_TRUE(latches.blockFoundActiveLocked());
    ASSERT_EQ(latches.blockFoundLatchedMsLocked(), 12345U);

    latches.clearBlockFoundLocked();
    ASSERT_TRUE(!latches.blockFoundActiveLocked());
    ASSERT_EQ(latches.blockFoundLatchedMsLocked(), 12345U);

    // A second find re-latches with the new time.
    latches.latchBlockFoundLocked(20000U);
    ASSERT_TRUE(latches.blockFoundActiveLocked());
    ASSERT_EQ(latches.blockFoundLatchedMsLocked(), 20000U);
}

TEST(personal_best_keeps_the_record_it_beat)
{
    CelebrationLatches latches = {};
    latches.latchPersonalBestLocked(4000U, 777U);
    ASSERT_EQ(latches.personalBestPreviousLocked(), 4000U);
    ASSERT_EQ(latches.personalBestLatchedMsLocked(), 777U);

    latches.latchPersonalBestLocked(9000U, 888U);
    ASSERT_EQ(latches.personalBestPreviousLocked(), 9000U);
    ASSERT_EQ(latches.personalBestLatchedMsLocked(), 888U);
    // Independent of the block-found latch.
    ASSERT_TRUE(!latches.blockFoundActiveLocked());
}

PM_HOST_TEST_MAIN()
