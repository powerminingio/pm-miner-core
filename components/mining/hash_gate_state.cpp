// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hash_gate_state.cpp
 * @brief The hash-power gate's state
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/hash_gate_state.h"

namespace PMMining
{

HashGateDecision HashGateState::evaluateLocked(const HashGateEnvironment &env, uint64_t now_ms)
{
    HashGateInputs inputs = {};
    inputs.rail_gateable = env.rail_gateable;
    inputs.fault_hold = fault_hold_requested_ || recovery_latch_hold_;
    inputs.hash_power_gated = hash_power_gated_;
    inputs.network_connected = env.network_connected;
    inputs.has_work = env.has_work;
    inputs.no_work_gate_allowed = env.no_work_gate_allowed;
    inputs.next_arm_ms = next_arm_ms_;

    HashGateTimers timers = {reason_, network_down_since_ms_, no_work_since_ms_};
    const HashGateDecision decision = evaluateHashGate(inputs, &timers, now_ms);
    reason_ = timers.reason;
    network_down_since_ms_ = timers.network_down_since_ms;
    no_work_since_ms_ = timers.no_work_since_ms;
    return decision;
}

void HashGateState::markGated(uint64_t now_ms)
{
    hash_power_gated_ = true;
    hash_power_gated_since_ms_ = now_ms;
}

void HashGateState::markGatedAtBootLocked(uint64_t now_ms)
{
    markGated(now_ms);
    reason_ = HashGateReason::NETWORK;
}

void HashGateState::noteQuiescedLocked(bool rail_down, uint64_t now_ms)
{
    hash_power_gated_ = rail_down;
    hash_power_gated_since_ms_ = rail_down ? now_ms : 0U;
}

void HashGateState::noteArmedLocked(bool rail_still_down)
{
    hash_power_gated_ = rail_still_down;
    if (!hash_power_gated_)
    {
        hash_power_gated_since_ms_ = 0U;
    }
}

GateArmNote HashGateState::noteArmResultLocked(bool rail_up, uint64_t end_ms)
{
    GateArmNote note = {};
    if (rail_up)
    {
        note.failures = arm_failures_;
        arm_failures_ = 0U;
        return note;
    }

    if (arm_failures_ < UINT8_MAX)
    {
        arm_failures_++;
    }
    note.failures = arm_failures_;

    const ArmRetry retry = armRetryAfterFailures(arm_failures_);
    if (retry.latched)
    {
        arm_latched_ = true;
        next_arm_ms_ = UINT64_MAX;
        note.latched = true;
        return note;
    }

    note.wait_ms = retry.wait_ms;
    next_arm_ms_ = end_ms + static_cast<uint64_t>(retry.wait_ms);
    return note;
}

bool HashGateState::requestFaultHoldLocked()
{
    const bool newly_requested = !fault_hold_requested_;
    fault_hold_requested_ = true;
    return newly_requested;
}

bool HashGateState::releaseFaultHoldLocked()
{
    const bool was_held = fault_hold_requested_;
    if (was_held)
    {
        // Arm on the next pass rather than after a stale retry delay.
        next_arm_ms_ = 0U;
    }
    fault_hold_requested_ = false;
    return was_held;
}

void HashGateState::latchRecoveryHoldLocked()
{
    recovery_latch_hold_ = true;
}

bool HashGateState::releaseRecoveryHoldLocked()
{
    const bool was_held = recovery_latch_hold_;
    if (was_held)
    {
        next_arm_ms_ = 0U;
    }
    recovery_latch_hold_ = false;
    return was_held;
}

bool HashGateState::resetArmRetriesLocked()
{
    const bool had_retries = arm_latched_ || (arm_failures_ > 0U);
    if (had_retries)
    {
        next_arm_ms_ = 0U;
    }
    arm_latched_ = false;
    arm_failures_ = 0U;
    return had_retries;
}

} // namespace PMMining
