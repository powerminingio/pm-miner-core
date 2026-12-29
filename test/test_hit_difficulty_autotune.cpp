// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hit_difficulty_autotune.cpp
 * @brief Host tests for HitDifficultyAutoTune
 *
 * Pins the numbers the tuner ran with inside the coordinator: 3000 settle passes, a
 * sample every 5 s, watermarks 20 % / 80 %, three samples in a row, a 30 s hold-off,
 * doubling and halving, the configured floor and the pool cap.
 */

#include "mining/hit_difficulty_autotune.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include "host_test.h"

using PMMining::AutoTuneDecision;
using PMMining::AutoTuneStreaks;
using PMMining::HitDifficultyAutoTune;
using PMMining::kMaxAsicHitDifficulty;
using PMMining::kMinAsicHitDifficulty;

namespace
{

AutoTuneStreaks streaks(uint8_t high, uint8_t low, bool holdoff = false)
{
    AutoTuneStreaks s = {};
    s.high = high;
    s.low = low;
    s.within_holdoff = holdoff;
    return s;
}

/// Past the settle passes, with the first sample taken at @p now_ms.
void settle(HitDifficultyAutoTune *tune, uint64_t now_ms)
{
    for (uint32_t i = 1U; i < HitDifficultyAutoTune::kDifficultyAutoTuneSettlePolls; i++)
    {
        if (tune->takeSampleDueLocked(now_ms))
        {
            throw 1;
        }
    }
    if (!tune->takeSampleDueLocked(now_ms))
    {
        throw 2;
    }
}

} // namespace

TEST(constants_are_the_coordinators)
{
    ASSERT_EQ(PMMining::kDefaultAsicHitDifficulty, 128U);
    ASSERT_EQ(kMinAsicHitDifficulty, 1U);
    ASSERT_EQ(kMaxAsicHitDifficulty, 0x01000000U);
    ASSERT_EQ(HitDifficultyAutoTune::kResultQueueLowWatermarkPercent, 20U);
    ASSERT_EQ(HitDifficultyAutoTune::kResultQueueHighWatermarkPercent, 80U);
    ASSERT_EQ(HitDifficultyAutoTune::kDifficultyAutoTuneSettlePolls, 3000U);
    ASSERT_EQ(HitDifficultyAutoTune::kDifficultyAutoTuneIntervalMs, 5000U);
    ASSERT_EQ(HitDifficultyAutoTune::kDifficultyAutoTuneStreakSamples, 3U);
    ASSERT_EQ(HitDifficultyAutoTune::kDifficultyAutoTuneAdjustmentHoldoffMs, 30000U);
}

TEST(floor_power_of_two)
{
    ASSERT_EQ(PMMining::floorPowerOfTwo(0U), 0U);
    ASSERT_EQ(PMMining::floorPowerOfTwo(1U), 1U);
    ASSERT_EQ(PMMining::floorPowerOfTwo(3U), 2U);
    ASSERT_EQ(PMMining::floorPowerOfTwo(1024U), 1024U);
    ASSERT_EQ(PMMining::floorPowerOfTwo(16383U), 8192U);
    ASSERT_EQ(PMMining::floorPowerOfTwo(0xFFFFFFFFU), 0x80000000U);
}

TEST(samples_wait_for_3000_passes_then_every_5_s)
{
    HitDifficultyAutoTune tune = {};
    settle(&tune, 10000U);
    ASSERT_TRUE(!tune.takeSampleDueLocked(10001U));
    ASSERT_TRUE(!tune.takeSampleDueLocked(14999U));
    ASSERT_TRUE(tune.takeSampleDueLocked(15000U));
    ASSERT_TRUE(!tune.takeSampleDueLocked(15000U));

    // Start, stop and a work reset settle again from zero.
    tune.reset();
    settle(&tune, 91000U);
}

TEST(occupancy_streaks_use_strict_watermarks)
{
    HitDifficultyAutoTune tune = {};
    AutoTuneStreaks s = tune.observeLocked(81U, 1000U);
    ASSERT_EQ(s.high, 1U);
    ASSERT_EQ(s.low, 0U);
    s = tune.observeLocked(100U, 1000U);
    ASSERT_EQ(s.high, 2U);
    // Exactly on a watermark is the middle band: both streaks end.
    s = tune.observeLocked(80U, 1000U);
    ASSERT_EQ(s.high, 0U);
    ASSERT_EQ(s.low, 0U);
    s = tune.observeLocked(19U, 1000U);
    ASSERT_EQ(s.low, 1U);
    s = tune.observeLocked(20U, 1000U);
    ASSERT_EQ(s.low, 0U);
    // A high sample ends a low streak and the other way round.
    (void)tune.observeLocked(0U, 1000U);
    s = tune.observeLocked(90U, 1000U);
    ASSERT_EQ(s.high, 1U);
    ASSERT_EQ(s.low, 0U);
    ASSERT_TRUE(!s.within_holdoff);
}

TEST(streaks_saturate)
{
    HitDifficultyAutoTune tune = {};
    AutoTuneStreaks s = {};
    for (uint32_t i = 0U; i < 300U; i++)
    {
        s = tune.observeLocked(99U, 1000U);
    }
    ASSERT_EQ(s.high, 255U);
}

TEST(an_adjustment_holds_off_30_s_and_resets_the_streaks)
{
    HitDifficultyAutoTune tune = {};
    (void)tune.observeLocked(99U, 1000U);
    (void)tune.observeLocked(99U, 1000U);
    tune.noteAdjustedLocked(1000U);
    AutoTuneStreaks s = tune.observeLocked(99U, 30999U);
    ASSERT_EQ(s.high, 1U);
    ASSERT_TRUE(s.within_holdoff);
    s = tune.observeLocked(99U, 31000U);
    ASSERT_TRUE(!s.within_holdoff);
}

TEST(three_high_samples_double)
{
    AutoTuneDecision d = HitDifficultyAutoTune::decide(256U, 128U, 0.0, streaks(2U, 0U));
    ASSERT_TRUE(!d.adjust);
    ASSERT_EQ(d.target, 256U);
    d = HitDifficultyAutoTune::decide(256U, 128U, 0.0, streaks(3U, 0U));
    ASSERT_TRUE(d.adjust);
    ASSERT_EQ(d.target, 512U);
    // The hold-off blocks it.
    d = HitDifficultyAutoTune::decide(256U, 128U, 0.0, streaks(3U, 0U, true));
    ASSERT_TRUE(!d.adjust);
    // Doubling stops at the maximum.
    d = HitDifficultyAutoTune::decide((kMaxAsicHitDifficulty / 2U) + 1U, 128U, 0.0,
                                      streaks(3U, 0U));
    ASSERT_EQ(d.target, kMaxAsicHitDifficulty);
}

TEST(three_low_samples_halve_down_to_the_configured_floor)
{
    AutoTuneDecision d = HitDifficultyAutoTune::decide(1024U, 128U, 0.0, streaks(0U, 3U));
    ASSERT_TRUE(d.adjust);
    ASSERT_EQ(d.target, 512U);
    d = HitDifficultyAutoTune::decide(192U, 128U, 0.0, streaks(0U, 3U));
    ASSERT_EQ(d.target, 128U);
    // At the floor there is nothing to do.
    d = HitDifficultyAutoTune::decide(128U, 128U, 0.0, streaks(0U, 3U));
    ASSERT_TRUE(!d.adjust);
    // A configured floor of 0 is clamped to the minimum.
    d = HitDifficultyAutoTune::decide(2U, 0U, 0.0, streaks(0U, 3U));
    ASSERT_EQ(d.target, kMinAsicHitDifficulty);
    d = HitDifficultyAutoTune::decide(1U, 0U, 0.0, streaks(0U, 3U));
    ASSERT_TRUE(!d.adjust);
}

TEST(the_pool_difficulty_caps_a_change)
{
    // Pool 100: the chip may not filter above 64, or it would drop valid shares.
    AutoTuneDecision d = HitDifficultyAutoTune::decide(64U, 16U, 100.0, streaks(3U, 0U));
    ASSERT_TRUE(d.adjust);
    ASSERT_TRUE(d.capped);
    ASSERT_EQ(d.requested, 128U);
    ASSERT_EQ(d.target, 64U);
    // Under the cap: not capped.
    d = HitDifficultyAutoTune::decide(16U, 16U, 100.0, streaks(3U, 0U));
    ASSERT_TRUE(!d.capped);
    ASSERT_EQ(d.target, 32U);
    // A pool below 1 caps at the minimum.
    d = HitDifficultyAutoTune::decide(4U, 1U, 0.5, streaks(3U, 0U));
    ASSERT_EQ(d.target, kMinAsicHitDifficulty);
    // No usable pool value: no cap.
    d = HitDifficultyAutoTune::decide(64U, 16U, std::numeric_limits<double>::quiet_NaN(),
                                      streaks(3U, 0U));
    ASSERT_TRUE(!d.capped);
    ASSERT_EQ(d.target, 128U);
    d = HitDifficultyAutoTune::decide(64U, 16U, -5.0, streaks(3U, 0U));
    ASSERT_EQ(d.target, 128U);
    // No adjustment: the cap is not applied either.
    d = HitDifficultyAutoTune::decide(256U, 16U, 100.0, streaks(0U, 0U));
    ASSERT_TRUE(!d.capped);
    ASSERT_EQ(d.target, 256U);
}

TEST(pool_safe_cap_floors_the_pool_difficulty)
{
    // Never above the pool: a power of two at or below it.
    ASSERT_EQ(PMMining::poolSafeHitCap(1000.0), 512U);
    ASSERT_EQ(PMMining::poolSafeHitCap(1024.0), 1024U);
    ASSERT_EQ(PMMining::poolSafeHitCap(1024.9), 1024U);
    // Below 1 the floor is 0, so the minimum.
    ASSERT_EQ(PMMining::poolSafeHitCap(0.5), PMMining::kMinAsicHitDifficulty);
    // Clamped to the chip maximum first.
    ASSERT_EQ(PMMining::poolSafeHitCap(1.0e12), PMMining::kMaxAsicHitDifficulty);
}

PM_HOST_TEST_MAIN()
