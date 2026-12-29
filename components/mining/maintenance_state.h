// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file maintenance_state.h
 * @brief The heavy-path claim, the periodic maintenance clock, a queued PGOOD recovery and
 *        the post-maintenance hashrate hold
 *
 * Owned by value by MiningCoordinator. One claim covers every heavy path (hash-gate transition,
 * PGOOD recovery, periodic maintenance, ASIC recovery): whoever takes it owns the rail until it is
 * released. No mutex of its own: a ...Locked method runs under the coordinator's mutex_; start(),
 * stop(), clear() and the plain reads are also used without it. The three re-init epilogues stay separate in the coordinator (they
 * differ on purpose); each calls noteReinitDoneLocked() when its re-init counts.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

class MaintenanceState
{
  public:
    /// The periodic schedule for this run. @p now_ms starts the clock (0 when disabled).
    /// Releases a claim left from a previous run.
    void start(bool enabled, uint32_t interval_ms, uint64_t now_ms);
    /// No schedule and no claim. A queued PGOOD recovery stays queued.
    void stop();

    bool enabled() const
    {
        return enabled_;
    }
    uint32_t intervalMs() const
    {
        return interval_ms_;
    }
    /// A heavy path holds the rail (the chips may be stopped).
    bool inProgress() const
    {
        return in_progress_;
    }

    /// Take the claim; the caller checked inProgress() in the same critical section.
    void claimLocked();
    /// Take the claim unless a heavy path already holds it.
    bool tryClaimLocked();
    void releaseLocked();
    /**
     * @brief Claim periodic maintenance when it is enabled, unclaimed and its interval has
     *        run out since the last re-init
     *
     * @p out_last_ms and @p out_interval_ms receive the schedule either way (for the log).
     */
    bool claimPeriodicIfDueLocked(uint64_t now_ms, uint64_t *out_last_ms,
                                  uint32_t *out_interval_ms);

    /// A power-good loss asks for an ASIC reset on the poll task.
    void requestPgoodRecoveryLocked();
    bool pgoodRecoveryPending() const
    {
        return pgood_recovery_pending_;
    }
    /// Take the claim for the queued PGOOD recovery and dequeue it.
    void claimPgoodRecoveryLocked();
    /// A power-good loss the gate caused itself is not a fault to recover from.
    void dropPgoodRecoveryLocked();

    /// Every chip was just re-initialised at @p end_ms: restart the periodic clock and drop
    /// a PGOOD recovery the re-init itself queued (it has been served).
    void noteReinitDoneLocked(uint64_t end_ms);

  private:
    uint64_t last_ms_ = 0U; ///< Last completed re-init; 0 = no periodic schedule
    uint32_t interval_ms_ = 0U;
    bool enabled_ = false;
    bool in_progress_ = false;
    bool pgood_recovery_pending_ = false;
};

/// The last good hashrate, reported instead of a lower live one while the chips re-init
/// and for kHoldAfterReinitMs after. Declared mutable by the coordinator, whose const
/// getTotalHashrate() records the live sample.
class HashrateHold
{
  public:
    static constexpr uint32_t kHoldAfterReinitMs = 45000U;

    /// The live total when no hold is active, else the held value if it is higher.
    static uint64_t select(uint64_t raw_hps, uint64_t hold_hps, bool hold_active);

    /**
     * @brief The hashrate to report
     *
     * Zero while the rail is gated, and zero while no work is out outside a maintenance
     * re-init (@p work_or_maintenance false): the drivers' estimates refresh only while
     * results are polled, so with no work they repeat the last figure until the gate
     * closes. That also ends a post-reinit hold early. Otherwise select().
     */
    static uint64_t report(uint64_t raw_hps, uint64_t hold_hps, bool hold_active, bool gated,
                           bool work_or_maintenance);

    void clear();
    /// The hashrate just before a quiesce; a zero reading keeps the last good one.
    void captureLocked(uint64_t pre_hps);
    /// A live sample taken while no hold was active.
    void noteLiveLocked(uint64_t raw_hps);
    void holdAfterReinitLocked(uint64_t end_ms);

    uint64_t valueHps() const
    {
        return value_hps_;
    }
    uint64_t untilMs() const
    {
        return until_ms_;
    }

  private:
    uint64_t value_hps_ = 0U;
    uint64_t until_ms_ = 0U;
};

} // namespace PMMining
