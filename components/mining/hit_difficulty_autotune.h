// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hit_difficulty_autotune.h
 * @brief ASIC hit-difficulty auto-tune from result-queue occupancy
 *
 * Owned by value by MiningCoordinator. No lock of its own: a method whose name ends in Locked runs
 * with the coordinator's mutex held, at the point where the coordinator ran the same code before;
 * decide() is pure. Time is passed in, never read here. The coordinator reads the chips' occupancy,
 * applies the decided difficulty and logs.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

/// Default ASIC chip-level difficulty for hit filtering.
static constexpr uint32_t kDefaultAsicHitDifficulty = 128;
static constexpr uint32_t kMinAsicHitDifficulty = 1;
static constexpr uint32_t kMaxAsicHitDifficulty = 0x01000000U;

/// Largest power of two <= @p value (0 if value is 0).
uint32_t floorPowerOfTwo(uint32_t value);

/**
 * @brief The hit difficulty that follows a pool difficulty without exceeding it
 *
 * The pool value clamped to kMaxAsicHitDifficulty and floored to a power of two,
 * kMinAsicHitDifficulty when that is 0. Never stricter than the pool, so the chip
 * drops no valid share.
 *
 * @param pool_diff Pool difficulty; the caller checks it is finite and > 0
 */
uint32_t poolSafeHitCap(double pool_diff);

/// The streaks after one occupancy sample.
struct AutoTuneStreaks
{
    uint8_t high; ///< Consecutive high-occupancy samples
    uint8_t low;  ///< Consecutive low-occupancy samples
    bool within_holdoff; ///< The last change is younger than the hold-off
};

/// What one sample decided.
struct AutoTuneDecision
{
    bool adjust;        ///< A change was asked for (target may still equal current)
    uint32_t target;    ///< Hit difficulty to apply
    bool capped;        ///< The pool cap lowered the request
    uint32_t requested; ///< The request before the cap (valid when capped)
};

class HitDifficultyAutoTune
{
  public:
    static constexpr uint8_t kResultQueueLowWatermarkPercent = 20U;
    static constexpr uint8_t kResultQueueHighWatermarkPercent = 80U;
    /// Number of poll cycles to wait after startup before enabling auto-tune.
    static constexpr uint32_t kDifficultyAutoTuneSettlePolls = 3000U;
    static constexpr uint32_t kDifficultyAutoTuneIntervalMs = 5000U;
    /// Consecutive samples required before changing ASIC hit difficulty.
    static constexpr uint8_t kDifficultyAutoTuneStreakSamples = 3U;
    /// Minimum delay between consecutive auto-tune difficulty changes.
    static constexpr uint32_t kDifficultyAutoTuneAdjustmentHoldoffMs = 30000U;

    /// Count one poll pass. True when a sample is due (settled, and the interval
    /// has elapsed since the last sample); the sample time is then stamped, even if
    /// the difficulty ends up unchanged. Caller holds the lock.
    bool takeSampleDueLocked(uint64_t now_ms);

    /// Record the highest result-queue occupancy of the chain. Caller holds the lock.
    AutoTuneStreaks observeLocked(uint8_t max_occupancy_percent, uint64_t now_ms);

    /// A change is being applied: start the hold-off, reset the streaks. Caller holds the lock.
    void noteAdjustedLocked(uint64_t now_ms);

    /// Start, stop and work reset: settle again from zero. The work reset holds the
    /// lock; start() and stop() call it without the lock.
    void reset();

    /// Double on a high streak, halve towards @p configured_floor on a low one, never
    /// above the pool difficulty floored to a power of two. Pure.
    static AutoTuneDecision decide(uint32_t current_diff, uint32_t configured_floor,
                                   double pool_diff, const AutoTuneStreaks &streaks);

  private:
    // Widest first, so the object carries no padding hole.
    uint64_t last_difficulty_autotune_ms_ = 0;      ///< Last auto-tune sample timestamp
    uint64_t last_difficulty_adjust_ms_ = 0;        ///< Timestamp of last auto-tune diff change
    uint32_t difficulty_autotune_poll_count_ = 0;   ///< Number of auto-tune polling cycles observed
    uint8_t difficulty_autotune_high_streak_ = 0;   ///< Consecutive high-occupancy samples
    uint8_t difficulty_autotune_low_streak_ = 0;    ///< Consecutive low-occupancy samples
};

} // namespace PMMining
