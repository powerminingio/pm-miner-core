// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hash_gate_state.h
 * @brief The hash-power gate's state: rail off or on, why, the gate timers, the holds and
 *        the arm retry ladder
 *
 * Owned by value by MiningCoordinator. It has no mutex: a ...Locked method runs under the
 * coordinator's mutex_, and the plain reads (gated(), gatedSinceMs(), reason(),
 * faultHoldRequested()) are also used without it. The decisions are hash_gate_policy's; the coordinator drives the rail, raises
 * and clears the faults and logs.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "mining/hash_gate_policy.h"

#include <cstdint>

namespace PMMining
{

/// What the gate reads from the rest of the coordinator for one pass.
struct HashGateEnvironment
{
    bool rail_gateable;        ///< The board has disable/enable callbacks for the hash rail
    bool network_connected;    ///< Wi-Fi up with an address
    bool has_work;             ///< The coordinator holds usable pool work
    bool no_work_gate_allowed; ///< Every ASIC re-arms cleanly after a no-work gate
};

/// What one finished arm means; the coordinator logs it and raises or clears the faults.
struct GateArmNote
{
    /// Rail up: the failed arms before this one (logged when non-zero); clear
    /// vr_enable_failed (and asic_no_chips when the arm was clean). Rail still down: the
    /// failed arms in a row, this one included; raise vr_enable_failed.
    uint8_t failures;
    /// This failure latched (HASH_GATE_ARM_MAX_FAILURES in a row): no more arms until
    /// resetArmRetriesLocked(); raise hash_rearm_failed.
    bool latched;
    /// The wait before the next arm when not latched, ms.
    uint32_t wait_ms;
};

class HashGateState
{
  public:
    /**
     * @brief One gate pass: the gate's own state plus @p env through evaluateHashGate()
     *
     * The fault hold is a requested hold or the ASIC recovery latch. Updates the reason
     * and both timers. Caller holds mutex_.
     */
    HashGateDecision evaluateLocked(const HashGateEnvironment &env, uint64_t now_ms);

    /// The rail is off since @p now_ms; the reason is kept. Also used without mutex_
    /// when the boot's take times out.
    void markGated(uint64_t now_ms);
    /// The boot gate: off since @p now_ms, waiting for the network. Caller holds mutex_.
    void markGatedAtBootLocked(uint64_t now_ms);
    /// A quiesce finished: gated when it took the rail down (since @p now_ms), else not.
    void noteQuiescedLocked(bool rail_down, uint64_t now_ms);
    /// An arm finished; the time since closing is cleared once the rail is up.
    void noteArmedLocked(bool rail_still_down);
    /// An arm attempt finished: count it, schedule the next one or latch. Caller holds mutex_.
    GateArmNote noteArmResultLocked(bool rail_up, uint64_t end_ms);

    /// True when the hold was not requested before (the coordinator logs it).
    bool requestFaultHoldLocked();
    /// True when a hold was in force; the next pass may then arm at once.
    bool releaseFaultHoldLocked();
    /// The ASIC recovery ladder's L4 hold, in force until releaseRecoveryHoldLocked().
    void latchRecoveryHoldLocked();
    /// True when the recovery hold was in force; the next pass may then arm at once.
    bool releaseRecoveryHoldLocked();
    /// "Restart mining": forget failed arms and a latch. True when there was something to
    /// forget (the next pass may then arm at once).
    bool resetArmRetriesLocked();

    bool gated() const
    {
        return hash_power_gated_;
    }
    uint64_t gatedSinceMs() const
    {
        return hash_power_gated_since_ms_;
    }
    HashGateReason reason() const
    {
        return reason_;
    }
    bool faultHoldRequested() const
    {
        return fault_hold_requested_;
    }
    bool gatedForNoWork() const
    {
        return hash_power_gated_ && (reason_ == HashGateReason::NO_WORK);
    }
    uint64_t nextArmMs() const
    {
        return next_arm_ms_;
    }
    uint8_t armFailures() const
    {
        return arm_failures_;
    }
    bool armLatched() const
    {
        return arm_latched_;
    }

  private:
    uint64_t hash_power_gated_since_ms_ = 0U;
    uint64_t network_down_since_ms_ = 0U; ///< 0 when the network is up
    uint64_t no_work_since_ms_ = 0U;      ///< 0 while there is work
    uint64_t next_arm_ms_ = 0U;           ///< No arm attempt before this
    HashGateReason reason_ = HashGateReason::NETWORK;
    uint8_t arm_failures_ = 0U; ///< Consecutive failed arms
    bool hash_power_gated_ = false;
    bool fault_hold_requested_ = false;
    bool recovery_latch_hold_ = false; ///< ASIC recovery L4
    bool arm_latched_ = false;         ///< Retries stopped until "Restart mining"
};

} // namespace PMMining
