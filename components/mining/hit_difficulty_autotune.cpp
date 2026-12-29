// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hit_difficulty_autotune.cpp
 * @brief ASIC hit-difficulty auto-tune
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/hit_difficulty_autotune.h"
#include <cmath>

namespace PMMining
{

uint32_t floorPowerOfTwo(uint32_t value)
{
    if (value == 0U)
    {
        return 0U;
    }

    value |= (value >> 1U);
    value |= (value >> 2U);
    value |= (value >> 4U);
    value |= (value >> 8U);
    value |= (value >> 16U);
    return value - (value >> 1U);
}

uint32_t poolSafeHitCap(double pool_diff)
{
    uint64_t diff_int = static_cast<uint64_t>(pool_diff);
    if (diff_int > static_cast<uint64_t>(kMaxAsicHitDifficulty))
    {
        diff_int = static_cast<uint64_t>(kMaxAsicHitDifficulty);
    }
    uint32_t cap = floorPowerOfTwo(static_cast<uint32_t>(diff_int));
    if (cap == 0U)
    {
        cap = kMinAsicHitDifficulty;
    }
    return cap;
}

bool HitDifficultyAutoTune::takeSampleDueLocked(uint64_t now_ms)
{
    if (difficulty_autotune_poll_count_ < 0xFFFFFFFFU)
    {
        difficulty_autotune_poll_count_++;
    }
    if (difficulty_autotune_poll_count_ < kDifficultyAutoTuneSettlePolls)
    {
        return false;
    }
    if (last_difficulty_autotune_ms_ != 0U &&
        (now_ms - last_difficulty_autotune_ms_) <
            static_cast<uint64_t>(kDifficultyAutoTuneIntervalMs))
    {
        return false;
    }
    // Update interval marker on every sampled check, even when target diff
    // ends up unchanged, to avoid re-evaluating every loop iteration.
    last_difficulty_autotune_ms_ = now_ms;
    return true;
}

AutoTuneStreaks HitDifficultyAutoTune::observeLocked(uint8_t max_occupancy_percent,
                                                     uint64_t now_ms)
{
    if (max_occupancy_percent > kResultQueueHighWatermarkPercent)
    {
        if (difficulty_autotune_high_streak_ < 0xFFU)
        {
            difficulty_autotune_high_streak_++;
        }
        difficulty_autotune_low_streak_ = 0U;
    }
    else if (max_occupancy_percent < kResultQueueLowWatermarkPercent)
    {
        if (difficulty_autotune_low_streak_ < 0xFFU)
        {
            difficulty_autotune_low_streak_++;
        }
        difficulty_autotune_high_streak_ = 0U;
    }
    else
    {
        difficulty_autotune_high_streak_ = 0U;
        difficulty_autotune_low_streak_ = 0U;
    }

    AutoTuneStreaks streaks = {};
    streaks.high = difficulty_autotune_high_streak_;
    streaks.low = difficulty_autotune_low_streak_;
    const uint64_t last_adjust_ms = last_difficulty_adjust_ms_;
    streaks.within_holdoff =
        (last_adjust_ms != 0U) &&
        ((now_ms - last_adjust_ms) < static_cast<uint64_t>(kDifficultyAutoTuneAdjustmentHoldoffMs));
    return streaks;
}

void HitDifficultyAutoTune::noteAdjustedLocked(uint64_t now_ms)
{
    last_difficulty_adjust_ms_ = now_ms;
    difficulty_autotune_high_streak_ = 0U;
    difficulty_autotune_low_streak_ = 0U;
}

void HitDifficultyAutoTune::reset()
{
    difficulty_autotune_poll_count_ = 0;
    last_difficulty_autotune_ms_ = 0;
    difficulty_autotune_high_streak_ = 0;
    difficulty_autotune_low_streak_ = 0;
    last_difficulty_adjust_ms_ = 0;
}

AutoTuneDecision HitDifficultyAutoTune::decide(uint32_t current_diff, uint32_t configured_floor,
                                               double pool_diff, const AutoTuneStreaks &streaks)
{
    if (configured_floor < kMinAsicHitDifficulty)
    {
        configured_floor = kMinAsicHitDifficulty;
    }
    if (configured_floor > kMaxAsicHitDifficulty)
    {
        configured_floor = kMaxAsicHitDifficulty;
    }

    AutoTuneDecision decision = {};
    uint32_t target_diff = current_diff;
    bool should_adjust = false;
    const bool high_ready = (streaks.high >= kDifficultyAutoTuneStreakSamples);
    const bool low_ready = (streaks.low >= kDifficultyAutoTuneStreakSamples);
    if (!streaks.within_holdoff && high_ready)
    {
        if (target_diff <= (kMaxAsicHitDifficulty / 2U))
        {
            target_diff *= 2U;
        }
        else
        {
            target_diff = kMaxAsicHitDifficulty;
        }
        should_adjust = true;
    }
    else if (!streaks.within_holdoff && low_ready && target_diff > configured_floor)
    {
        target_diff /= 2U;
        if (target_diff < configured_floor)
        {
            target_diff = configured_floor;
        }
        if (target_diff < kMinAsicHitDifficulty)
        {
            target_diff = kMinAsicHitDifficulty;
        }
        should_adjust = true;
    }

    if (should_adjust && std::isfinite(pool_diff) && pool_diff > 0.0)
    {
        const uint32_t safe_cap = poolSafeHitCap(pool_diff);
        if (target_diff > safe_cap)
        {
            decision.capped = true;
            decision.requested = target_diff;
            target_diff = safe_cap;
        }
    }

    decision.adjust = should_adjust;
    decision.target = target_diff;
    return decision;
}

} // namespace PMMining
