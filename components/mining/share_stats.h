// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file share_stats.h
 * @brief Share counters, best difficulty and the Top-N scoreboard, with their NVS records
 *
 * Owned by value by MiningCoordinator. It has no lock of its own: a method whose name ends in
 * Locked runs with the coordinator's mutex held, exactly where the coordinator ran the same code
 * before. The static NVS helpers run with no lock held (the coordinator calls them after it
 * releases the mutex).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "mining/share_scoreboard.h"
#include <cstddef>
#include <cstdint>

namespace PMMining
{

/// What initialize() restores from NVS.
struct PersistedShareRecords
{
    uint64_t best_difficulty_lifetime;
    ShareScoreboard top_shares;
};

/// What one pool-valid share changed. The NVS writes it asks for happen after
/// the coordinator has released its mutex.
struct ValidShareOutcome
{
    /// The share beat the lifetime best: persist lifetime_best.
    bool new_lifetime_best;
    /// The lifetime best it replaced; 0 for the very first share.
    uint64_t previous_lifetime_best;
    uint64_t lifetime_best;
    /// The share entered the Top-N: persist top_shares.
    bool top_shares_changed;
    ShareScoreboard top_shares;
};

class ShareStats
{
  public:
    /// Read the lifetime best (the legacy u32 key migrates) and the Top-N blob.
    /// No lock: NVS only.
    static PersistedShareRecords loadPersisted();
    /// The two "Loaded" lines initialize() prints after it restored the records.
    static void logLoaded(const PersistedShareRecords &records);
    /// Write the lifetime best. No lock held.
    static void persistLifetimeBest(uint64_t best_difficulty_lifetime_to_persist);
    /// Write the Top-N blob. No lock held.
    static void persistTopShares(const ShareScoreboard &top_shares_to_persist,
                                 uint64_t share_difficulty_exact, uint32_t ntime);

    /// Session best back to 0, lifetime best and Top-N from NVS. Caller holds the lock.
    void restoreLocked(const PersistedShareRecords &records);

    /// One ASIC hit, before any matching. Caller holds the lock.
    void noteHitLocked()
    {
        shares_found_++;
    }
    /// The pool accepted a share. Caller holds the lock.
    void noteAcceptedLocked()
    {
        shares_accepted_++;
    }
    /// The pool rejected a share; @p stale when its job had been replaced. Caller holds the lock.
    void noteRejectedLocked(bool stale);

    /// A new pool session starts with no session best. Caller holds the lock.
    void resetSessionBestLocked()
    {
        best_difficulty_session_ = 0U;
    }

    /// Session best, lifetime best and Top-N for one pool-valid share. Caller holds the lock.
    ValidShareOutcome recordValidShareLocked(uint64_t share_difficulty_exact, uint32_t ntime);

    /// Up to @p max_count Top-N entries, highest first. Caller holds the lock.
    size_t copyTopSharesLocked(ShareScoreboardEntry *out, size_t max_count) const;

    // Getters: caller holds the lock.
    uint32_t sharesFoundLocked() const
    {
        return shares_found_;
    }
    uint32_t sharesAcceptedLocked() const
    {
        return shares_accepted_;
    }
    uint32_t sharesRejectedLocked() const
    {
        return shares_rejected_;
    }
    uint32_t sharesStaleLocked() const
    {
        return shares_stale_;
    }
    uint64_t bestDifficultySessionLocked() const
    {
        return best_difficulty_session_;
    }
    uint64_t bestDifficultyLifetimeLocked() const
    {
        return best_difficulty_lifetime_;
    }

  private:
    uint32_t shares_found_ = 0;    ///< Every ASIC hit
    uint32_t shares_accepted_ = 0; ///< Pool accepts
    uint32_t shares_rejected_ = 0; ///< Pool rejects
    uint32_t shares_stale_ = 0;    ///< Rejects the pool called stale (a subset)
    uint64_t best_difficulty_session_ = 0;  ///< Best pool-valid share diff in active pool session
    uint64_t best_difficulty_lifetime_ = 0; ///< Best pool-valid share diff (NVS-backed)
    ShareScoreboard top_shares_ = {};       ///< Top-N pool-valid shares (NVS-backed)
};

} // namespace PMMining
