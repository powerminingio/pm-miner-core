// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hash_gate_policy.cpp
 * @brief Hash-power gate decisions (see hash_gate_policy.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "hash_gate_policy.h"

#include <cstddef>

namespace PMMining
{

HashGateDecision evaluateHashGate(const HashGateInputs &in, HashGateTimers *timers,
                                  uint64_t now_ms)
{
    HashGateDecision decision = {false, false};

    if (!in.rail_gateable)
    {
        return decision; // No gateable hash rail on this board.
    }

    // A fault hold outranks the network and work rules: close the gate, and
    // keep it closed while the hold lasts.
    if (in.fault_hold)
    {
        timers->reason = HashGateReason::FAULT_HOLD;
        decision.quiesce = !in.hash_power_gated;
        return decision;
    }
    if (in.hash_power_gated && (timers->reason == HashGateReason::FAULT_HOLD))
    {
        // Released: hand the closed gate to the network rule, which arms as
        // soon as the network is up.
        timers->reason = HashGateReason::NETWORK;
    }

    // Gated on the network and on this coordinator's own work, never the pool
    // flag. Work distribution stays gated on network && pool.
    if (!in.network_connected)
    {
        timers->no_work_since_ms = 0U;
        if (timers->network_down_since_ms == 0U)
        {
            timers->network_down_since_ms = now_ms;
        }
        if (in.hash_power_gated)
        {
            // A no-work gate becomes a network gate: arm as soon as the network is back.
            timers->reason = HashGateReason::NETWORK;
            return decision;
        }
        decision.quiesce =
            (now_ms - timers->network_down_since_ms) >= HASH_GATE_NETWORK_DOWN_DELAY_MS;
        if (decision.quiesce)
        {
            timers->reason = HashGateReason::NETWORK;
        }
        return decision;
    }

    timers->network_down_since_ms = 0U;

    if (in.has_work)
    {
        timers->no_work_since_ms = 0U;
        decision.arm = in.hash_power_gated && (now_ms >= in.next_arm_ms);
        return decision;
    }

    if (timers->no_work_since_ms == 0U)
    {
        timers->no_work_since_ms = now_ms;
    }

    if (!in.no_work_gate_allowed)
    {
        // This ASIC family does not re-arm cleanly: keep the chips hot and only
        // arm a gate the network path closed.
        decision.arm = in.hash_power_gated && (timers->reason == HashGateReason::NETWORK) &&
                       (now_ms >= in.next_arm_ms);
        return decision;
    }

    if (in.hash_power_gated)
    {
        // A network gate (boot included) arms on the network alone, so the chips
        // are ready by the time the pool sends work. A no-work gate waits for it.
        decision.arm = (timers->reason == HashGateReason::NETWORK) && (now_ms >= in.next_arm_ms);
        return decision;
    }

    // Network up but the pool has sent nothing usable: do not keep idle chips hot.
    decision.quiesce = (now_ms - timers->no_work_since_ms) >= HASH_GATE_NO_WORK_DELAY_MS;
    if (decision.quiesce)
    {
        timers->reason = HashGateReason::NO_WORK;
    }
    return decision;
}

ArmRetry armRetryAfterFailures(uint8_t consecutive_failures)
{
    ArmRetry retry = {false, 0U};
    if (consecutive_failures >= HASH_GATE_ARM_MAX_FAILURES)
    {
        retry.latched = true;
        return retry;
    }
    const size_t step = (consecutive_failures > 0U) ? (static_cast<size_t>(consecutive_failures) - 1U)
                                                    : 0U;
    const size_t last =
        (sizeof(HASH_GATE_ARM_BACKOFF_MS) / sizeof(HASH_GATE_ARM_BACKOFF_MS[0])) - 1U;
    retry.wait_ms = HASH_GATE_ARM_BACKOFF_MS[(step < last) ? step : last];
    return retry;
}

} // namespace PMMining
