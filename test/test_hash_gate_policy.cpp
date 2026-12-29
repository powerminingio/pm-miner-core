// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hash_gate_policy.cpp
 * @brief Host tests for the hash-power gate decisions and the arm retry ladder
 *
 * The gate is keyed on network and this coordinator's work, never the pool flag (or each stratum
 * reconnect would cost a rail cycle); failed arms back off 5 / 30 / 120 s and latch on the fourth
 * instead of retrying every 5 s forever.
 */

#include "hash_gate_policy.h"
#include "host_test.h"

using namespace PMMining;

namespace
{

HashGateInputs up(bool gated, bool has_work)
{
    HashGateInputs in = {};
    in.rail_gateable = true;
    in.network_connected = true;
    in.hash_power_gated = gated;
    in.has_work = has_work;
    in.no_work_gate_allowed = true;
    in.next_arm_ms = 0U;
    return in;
}

HashGateTimers fresh(HashGateReason reason = HashGateReason::NETWORK)
{
    return HashGateTimers{reason, 0U, 0U};
}

} // namespace

TEST(board_without_a_gateable_rail_never_gates)
{
    HashGateInputs in = up(false, false);
    in.rail_gateable = false;
    in.network_connected = false;
    in.fault_hold = true;
    HashGateTimers t = fresh();
    const HashGateDecision d = evaluateHashGate(in, &t, 1000000U);
    ASSERT_FALSE(d.quiesce);
    ASSERT_FALSE(d.arm);
}

TEST(network_must_stay_down_fifteen_seconds_before_the_rail_drops)
{
    HashGateInputs in = up(false, true);
    in.network_connected = false;
    HashGateTimers t = fresh();
    ASSERT_FALSE(evaluateHashGate(in, &t, 1000U).quiesce);
    ASSERT_FALSE(evaluateHashGate(in, &t, 1000U + HASH_GATE_NETWORK_DOWN_DELAY_MS - 1U).quiesce);
    ASSERT_TRUE(evaluateHashGate(in, &t, 1000U + HASH_GATE_NETWORK_DOWN_DELAY_MS).quiesce);
    ASSERT_TRUE(t.reason == HashGateReason::NETWORK);
}

TEST(a_short_network_blip_resets_the_timer)
{
    HashGateInputs down = up(false, true);
    down.network_connected = false;
    HashGateTimers t = fresh();
    (void)evaluateHashGate(down, &t, 1000U);
    (void)evaluateHashGate(up(false, true), &t, 10000U); // back before the delay
    ASSERT_EQ(t.network_down_since_ms, 0U);
    ASSERT_FALSE(evaluateHashGate(down, &t, 20000U).quiesce);
}

TEST(pool_reconnects_with_work_still_queued_never_gate)
{
    // The pool flag is not an input at all: as long as there is work, nothing gates.
    HashGateTimers t = fresh();
    for (uint64_t now = 0U; now < 600000U; now += 1000U)
    {
        const HashGateDecision d = evaluateHashGate(up(false, true), &t, now);
        ASSERT_FALSE(d.quiesce);
    }
}

TEST(no_work_gate_closes_after_two_minutes_for_families_that_allow_it)
{
    HashGateTimers t = fresh();
    ASSERT_FALSE(evaluateHashGate(up(false, false), &t, 5000U).quiesce);
    ASSERT_FALSE(
        evaluateHashGate(up(false, false), &t, 5000U + HASH_GATE_NO_WORK_DELAY_MS - 1U).quiesce);
    ASSERT_TRUE(evaluateHashGate(up(false, false), &t, 5000U + HASH_GATE_NO_WORK_DELAY_MS).quiesce);
    ASSERT_TRUE(t.reason == HashGateReason::NO_WORK);
}

TEST(no_work_gate_never_closes_for_families_that_do_not_rearm_cleanly)
{
    HashGateInputs in = up(false, false);
    in.no_work_gate_allowed = false;
    HashGateTimers t = fresh();
    ASSERT_FALSE(evaluateHashGate(in, &t, 0U).quiesce);
    ASSERT_FALSE(evaluateHashGate(in, &t, 10U * HASH_GATE_NO_WORK_DELAY_MS).quiesce);
}

TEST(network_gate_arms_on_the_network_alone)
{
    // Boot gate, or a network gate: the chips are readied before the pool sends work.
    HashGateTimers t = fresh(HashGateReason::NETWORK);
    ASSERT_TRUE(evaluateHashGate(up(true, false), &t, 0U).arm);
}

TEST(no_work_gate_waits_for_work_before_arming)
{
    HashGateTimers t = fresh(HashGateReason::NO_WORK);
    ASSERT_FALSE(evaluateHashGate(up(true, false), &t, 0U).arm);
    ASSERT_TRUE(evaluateHashGate(up(true, true), &t, 0U).arm);
}

TEST(no_work_gate_becomes_a_network_gate_when_the_network_drops)
{
    HashGateInputs down = up(true, false);
    down.network_connected = false;
    HashGateTimers t = fresh(HashGateReason::NO_WORK);
    ASSERT_FALSE(evaluateHashGate(down, &t, 0U).arm);
    ASSERT_TRUE(t.reason == HashGateReason::NETWORK);
    ASSERT_TRUE(evaluateHashGate(up(true, false), &t, 1000U).arm); // back: arms without work
}

TEST(arm_waits_for_the_retry_time)
{
    HashGateInputs in = up(true, true);
    in.next_arm_ms = 30000U;
    HashGateTimers t = fresh();
    ASSERT_FALSE(evaluateHashGate(in, &t, 29999U).arm);
    ASSERT_TRUE(evaluateHashGate(in, &t, 30000U).arm);
}

TEST(fault_hold_outranks_network_and_work)
{
    HashGateInputs in = up(false, true);
    in.fault_hold = true;
    HashGateTimers t = fresh();
    HashGateDecision d = evaluateHashGate(in, &t, 0U);
    ASSERT_TRUE(d.quiesce);
    ASSERT_TRUE(t.reason == HashGateReason::FAULT_HOLD);

    in.hash_power_gated = true; // closed now: keep it closed, no repeat quiesce
    d = evaluateHashGate(in, &t, 1000U);
    ASSERT_FALSE(d.quiesce);
    ASSERT_FALSE(d.arm);
}

TEST(released_fault_hold_hands_over_to_the_network_rule)
{
    HashGateTimers t = fresh(HashGateReason::FAULT_HOLD);
    const HashGateDecision d = evaluateHashGate(up(true, false), &t, 0U);
    ASSERT_TRUE(t.reason == HashGateReason::NETWORK);
    ASSERT_TRUE(d.arm); // arms on the network alone, no work needed
}

TEST(arm_retry_ladder_is_5_30_120_then_latches)
{
    ASSERT_EQ(armRetryAfterFailures(1U).wait_ms, 5000U);
    ASSERT_EQ(armRetryAfterFailures(2U).wait_ms, 30000U);
    ASSERT_EQ(armRetryAfterFailures(3U).wait_ms, 120000U);
    ASSERT_FALSE(armRetryAfterFailures(3U).latched);
    ASSERT_TRUE(armRetryAfterFailures(4U).latched);
    ASSERT_TRUE(armRetryAfterFailures(255U).latched);
}

PM_HOST_TEST_MAIN()
