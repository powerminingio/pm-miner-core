// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hash_gate_policy.h
 * @brief When the hash-power gate closes the rail, when it re-arms, and the arm retry ladder
 *
 * Pure decisions with no FreeRTOS or driver dependency; HashGateState (hash_gate_state.h)
 * holds the state, and MiningCoordinator owns the lock and the side effects (rail callbacks,
 * faults, logs).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

enum class HashGateReason : uint8_t
{
    NETWORK = 0U,   ///< No network (also the boot-time gate); arms when it returns
    NO_WORK = 1U,   ///< Network up, no pool work; arms when work arrives
    FAULT_HOLD = 2U ///< requestFaultHold(); never arms until released
};

/// How long the network must stay down before the rail drops. Deliberately
/// generous: a WiFi reconnect must not cost a full chip re-init.
static constexpr uint32_t HASH_GATE_NETWORK_DOWN_DELAY_MS = 15000U;

/// How long the network may be up with no pool work before the rail drops.
/// Longer than the pool supervisor's first retries, so an ordinary reconnect
/// never costs a chip re-init.
static constexpr uint32_t HASH_GATE_NO_WORK_DELAY_MS = 120000U;

/// Waits after consecutive arms that left the rail off: 5 s, 30 s, then 120 s. Without a wait a
/// rail that refuses to start is retried in a tight loop; with a fixed one it is retried every 5 s
/// forever.
static constexpr uint32_t HASH_GATE_ARM_BACKOFF_MS[3] = {5000U, 30000U, 120000U};
/// The arm failure that latches hash_rearm_failed and stops retrying.
static constexpr uint8_t HASH_GATE_ARM_MAX_FAILURES = 4U;

/// What the gate sees this pass.
struct HashGateInputs
{
    bool rail_gateable;        ///< The board has disable/enable callbacks for the hash rail
    bool fault_hold;           ///< A fault hold or the ASIC recovery latch is in force
    bool hash_power_gated;     ///< The rail is off right now
    bool network_connected;    ///< Wi-Fi up with an address
    bool has_work;             ///< This coordinator holds usable pool work
    bool no_work_gate_allowed; ///< The ASIC family re-arms cleanly after a no-work gate
    uint64_t next_arm_ms;      ///< No arm attempt before this (the retry ladder)
};

/// Gate bookkeeping carried from pass to pass.
struct HashGateTimers
{
    HashGateReason reason;          ///< Why the gate is (or would be) closed
    uint64_t network_down_since_ms; ///< 0 while the network is up
    uint64_t no_work_since_ms;      ///< 0 while there is work
};

struct HashGateDecision
{
    bool quiesce; ///< Close the gate now
    bool arm;     ///< Re-arm the rail now
};

/**
 * @brief One gate pass
 *
 * The rail is gated on the network and on this coordinator's own work, never on the pool
 * flag: pool_connected_ flaps on every stratum reconnect, and each flap would otherwise
 * cost a rail cycle plus a full chip re-init.
 */
HashGateDecision evaluateHashGate(const HashGateInputs &in, HashGateTimers *timers,
                                  uint64_t now_ms);

/// After a failed arm: give up (latched) or wait before the next try.
struct ArmRetry
{
    bool latched;     ///< Stop retrying until "Restart mining"
    uint32_t wait_ms; ///< Delay before the next arm when not latched
};

/// @param consecutive_failures failed arms in a row, this one included (>= 1)
ArmRetry armRetryAfterFailures(uint8_t consecutive_failures);

} // namespace PMMining
