// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file adaptive_work_rotation.h
 * @brief Work rotation cadence that adapts to duplicate nonces, and the nonce history
 *
 * Owned by value by MiningCoordinator. No lock of its own: a method whose name ends in Locked runs
 * with the coordinator's mutex held, where the coordinator ran the same code before. intervalMs()
 * and duplicateNonces() are read without the lock, as the coordinator read the members before. Time
 * is passed in.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMMining
{

class AdaptiveWorkRotation
{
  public:
    // --- Duplicate-nonce detection ----------------------------------------
    //
    // A chip that has exhausted its job template re-walks ground it already searched and re-reports
    // nonces it already found. The 0x90 hash counter tallies that re-walked work, so the reported
    // hashrate stays at 100 % of nominal while the pool throws the duplicates out. Duplicates are
    // therefore the only local signal that the host is not feeding the chip fast enough, and they
    // arrive every few hundred milliseconds instead of a pool round trip away.
    //
    // Identity is (dispatch sequence, nonce, version bits). The dispatch
    // sequence, not the ring index: the ring wraps every kRecentWorksSize
    // dispatches and would alias. The same nonce under a different
    // extranonce2 is a legitimately different share, so the template must be
    // part of the key.
    static constexpr size_t kNonceHistorySize = 256U;
    static constexpr uint64_t kNonceHashMultiplier = 0x9E3779B97F4A7C15ULL;

    // Adaptive cadence.
    //
    // Counted in HITS, never over a fixed time window. The hit rate is set by the pool's
    // difficulty, not by us: at a high share difficulty a chip finds only a few hits a minute, so
    // any "N hits per 30 s" gate would never be reached and the loop would sit inert.
    //
    // The two directions are deliberately asymmetric. A healthy cadence
    // produces exactly zero duplicates, so a couple of them is unambiguous and
    // worth acting on straight away; tightening only costs UART and CPU.
    // Relaxing risks starving the chip again, so it needs a long clean run.

    /// Duplicates before tightening. Two, not one, so a single oddity does not
    /// move the cadence.
    static constexpr uint32_t kDuplicatesBeforeTighten = 2U;
    /// Consecutive duplicate-free hits before easing back one step. At diff
    /// 16384 that is ~20 minutes, which is the right pace for the risky
    /// direction.
    static constexpr uint32_t kCleanHitsBeforeRelax = 40U;
    /// Rotating faster than this costs UART and CPU for nothing; if duplicates
    /// persist here the pool's version-rolling grant cannot sustain this ASIC
    /// and no host-side rate will fix it.
    static constexpr uint32_t kMinAdaptiveRotationMs = 100U;
    static constexpr uint32_t kStarvedWarnIntervalMs = 300000U;

    /// @p initial_interval_ms is the cadence reported before start() computes the
    /// per-ASIC default (the coordinator passes the shared kNonceExhaustionMs).
    explicit AdaptiveWorkRotation(uint32_t initial_interval_ms)
        : work_rotation_interval_ms_(initial_interval_ms),
          default_work_rotation_ms_(initial_interval_ms)
    {
    }

    /// The per-ASIC default computed in start(); the cadence starts there and the
    /// adaptive loop never goes slower. Called by start() before the poll task runs.
    void setDefaultInterval(uint32_t interval_ms);

    /// One matched hit: record it in the history, count a duplicate, and tighten
    /// the cadence if duplicates have piled up. True when it is a duplicate.
    /// Caller holds the lock.
    bool recordHitLocked(uint32_t dispatch_seq, uint32_t nonce, uint16_t version_bits,
                         uint64_t now_ms);

    /// Ease the cadence back after a long clean run. Caller holds the lock.
    void relaxWorkRotationLocked();

    /// Work rotation cadence in force, ms. Written under the lock; read without it
    /// by the mine task and the gateway: an aligned 32-bit scalar cannot tear.
    uint32_t intervalMs() const
    {
        return work_rotation_interval_ms_;
    }

    /// Nonces the chip re-reported since boot. Read without the lock.
    uint64_t duplicateNonces() const
    {
        return duplicate_nonces_;
    }

  private:
    /// True when this (template, nonce, version) has already been seen.
    /// Records it either way.
    bool isDuplicateNonceLocked(uint32_t dispatch_seq, uint32_t nonce, uint16_t version_bits);
    /// Account one hit and tighten the cadence if duplicates have piled up.
    void noteHitForRotationLocked(bool was_duplicate, uint64_t now_ms);

    /// PSRAM, like MiningCoordinator::recent_works_: internal DRAM is tight and this
    /// is touched only from the mining task, never an ISR or DMA target. A static
    /// member because EXT_RAM_BSS_ATTR attaches only to the out-of-line definition;
    /// it holds because there is exactly one MiningCoordinator, and so one of these.
    static uint64_t nonce_history_[kNonceHistorySize];
    size_t nonce_history_idx_ = 0U;
    size_t nonce_history_count_ = 0U;
    uint64_t duplicate_nonces_ = 0U;

    /// Work rotation cadence actually in force: the shared
    /// GeneratedConfig::Mining::kNonceExhaustionMs default, lowered to the
    /// smallest interval any registered ASIC declares via
    /// IAsicDriver::getWorkRotationIntervalMs(), then tightened by the
    /// duplicate-nonce loop when the chip is re-walking a stale template.
    uint32_t work_rotation_interval_ms_;
    /// The per-ASIC default computed in start(). The adaptive loop never goes slower than this: it
    /// is the known-safe value, and adaptation only ever tightens.
    uint32_t default_work_rotation_ms_;

    uint32_t duplicates_since_change_ = 0U;
    uint32_t clean_hits_since_change_ = 0U;
    uint64_t last_starved_warn_ms_ = 0U;
    /// Slowest cadence known to produce duplicates on this pool, 0 if none.
    /// Relaxing stops short of it, so the loop converges instead of
    /// oscillating back into a rate it has already been burned by.
    uint32_t last_bad_rotation_ms_ = 0U;
};

} // namespace PMMining
