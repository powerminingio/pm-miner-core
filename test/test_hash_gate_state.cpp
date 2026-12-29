// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hash_gate_state.cpp
 * @brief Host tests for HashGateState
 *
 * Pins the gate's bookkeeping around the hash_gate_policy decisions: both holds close the
 * gate, the arm ladder schedules 5 / 30 / 120 s from the arm's end and latches on the fourth
 * failure, a released hold or "Restart mining" lets the next pass arm at once, and the
 * quiesce/arm/boot notes set the gated flag and its timestamp.
 */

#include "mining/hash_gate_state.h"

#include <cstdint>
#include "host_test.h"

using PMMining::GateArmNote;
using PMMining::HashGateDecision;
using PMMining::HashGateEnvironment;
using PMMining::HashGateReason;
using PMMining::HashGateState;

namespace
{

HashGateEnvironment online(bool has_work)
{
    HashGateEnvironment env = {};
    env.rail_gateable = true;
    env.network_connected = true;
    env.has_work = has_work;
    env.no_work_gate_allowed = true;
    return env;
}

} // namespace

TEST(starts_ungated_for_the_network_with_no_hold)
{
    const HashGateState gate;
    ASSERT_TRUE(!gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 0U);
    ASSERT_TRUE(gate.reason() == HashGateReason::NETWORK);
    ASSERT_TRUE(!gate.faultHoldRequested());
    ASSERT_EQ(gate.nextArmMs(), 0U);
    ASSERT_EQ(gate.armFailures(), 0U);
    ASSERT_TRUE(!gate.armLatched());
}

TEST(network_loss_closes_after_fifteen_seconds_and_keeps_the_timer)
{
    HashGateState gate;
    HashGateEnvironment env = online(true);
    env.network_connected = false;
    ASSERT_TRUE(!gate.evaluateLocked(env, 1000U).quiesce);
    ASSERT_TRUE(!gate.evaluateLocked(env, 15999U).quiesce);
    const HashGateDecision decision = gate.evaluateLocked(env, 16000U);
    ASSERT_TRUE(decision.quiesce);
    ASSERT_TRUE(gate.reason() == HashGateReason::NETWORK);
}

TEST(a_requested_fault_hold_closes_the_gate_and_keeps_it_closed)
{
    HashGateState gate;
    ASSERT_TRUE(gate.requestFaultHoldLocked());
    ASSERT_TRUE(!gate.requestFaultHoldLocked()); // logged once
    ASSERT_TRUE(gate.faultHoldRequested());
    ASSERT_TRUE(gate.evaluateLocked(online(true), 1000U).quiesce);
    ASSERT_TRUE(gate.reason() == HashGateReason::FAULT_HOLD);
    gate.noteQuiescedLocked(true, 1200U);
    const HashGateDecision held = gate.evaluateLocked(online(true), 2000U);
    ASSERT_TRUE(!held.quiesce);
    ASSERT_TRUE(!held.arm);
}

TEST(the_recovery_latch_is_a_fault_hold_too)
{
    HashGateState gate;
    gate.latchRecoveryHoldLocked();
    ASSERT_TRUE(!gate.faultHoldRequested()); // not the thermal/VR/fan hold
    ASSERT_TRUE(gate.evaluateLocked(online(true), 1000U).quiesce);
    ASSERT_TRUE(gate.reason() == HashGateReason::FAULT_HOLD);
}

TEST(releasing_a_hold_arms_on_the_next_pass_despite_a_retry_wait)
{
    HashGateState gate;
    gate.noteQuiescedLocked(true, 100U);
    (void)gate.noteArmResultLocked(false, 1000U); // next arm at 6000
    ASSERT_EQ(gate.nextArmMs(), 6000U);
    (void)gate.requestFaultHoldLocked();
    ASSERT_TRUE(gate.releaseFaultHoldLocked());
    ASSERT_EQ(gate.nextArmMs(), 0U);
    ASSERT_TRUE(gate.evaluateLocked(online(true), 1001U).arm);

    // Releasing with no hold in force leaves a retry wait alone.
    (void)gate.noteArmResultLocked(false, 2000U); // second failure: 30 s
    ASSERT_TRUE(!gate.releaseFaultHoldLocked());
    ASSERT_EQ(gate.nextArmMs(), 32000U);

    gate.latchRecoveryHoldLocked();
    ASSERT_TRUE(gate.releaseRecoveryHoldLocked());
    ASSERT_EQ(gate.nextArmMs(), 0U);
    (void)gate.noteArmResultLocked(false, 3000U);
    ASSERT_TRUE(!gate.releaseRecoveryHoldLocked());
    ASSERT_EQ(gate.nextArmMs(), 123000U);
}

TEST(failed_arms_back_off_from_the_arm_end_then_latch_on_the_fourth)
{
    HashGateState gate;
    gate.noteQuiescedLocked(true, 100U);

    GateArmNote note = gate.noteArmResultLocked(false, 10000U);
    ASSERT_EQ(note.failures, 1U);
    ASSERT_TRUE(!note.latched);
    ASSERT_EQ(note.wait_ms, 5000U);
    ASSERT_EQ(gate.nextArmMs(), 15000U);
    ASSERT_TRUE(!gate.evaluateLocked(online(true), 14999U).arm);
    ASSERT_TRUE(gate.evaluateLocked(online(true), 15000U).arm);

    note = gate.noteArmResultLocked(false, 20000U);
    ASSERT_EQ(note.failures, 2U);
    ASSERT_EQ(note.wait_ms, 30000U);
    ASSERT_EQ(gate.nextArmMs(), 50000U);

    note = gate.noteArmResultLocked(false, 60000U);
    ASSERT_EQ(note.failures, 3U);
    ASSERT_EQ(note.wait_ms, 120000U);
    ASSERT_EQ(gate.nextArmMs(), 180000U);

    note = gate.noteArmResultLocked(false, 200000U);
    ASSERT_EQ(note.failures, 4U);
    ASSERT_TRUE(note.latched);
    ASSERT_TRUE(gate.armLatched());
    ASSERT_EQ(gate.nextArmMs(), UINT64_MAX);
    ASSERT_TRUE(!gate.evaluateLocked(online(true), 1000000000U).arm);
}

TEST(a_rail_up_reports_the_failures_before_it_and_resets_them)
{
    HashGateState gate;
    gate.noteQuiescedLocked(true, 100U);
    (void)gate.noteArmResultLocked(false, 1000U);
    (void)gate.noteArmResultLocked(false, 7000U);
    const GateArmNote note = gate.noteArmResultLocked(true, 40000U);
    ASSERT_EQ(note.failures, 2U);
    ASSERT_TRUE(!note.latched);
    ASSERT_EQ(gate.armFailures(), 0U);
    ASSERT_EQ(gate.noteArmResultLocked(true, 41000U).failures, 0U);
    // The next failure starts the ladder again at 5 s.
    ASSERT_EQ(gate.noteArmResultLocked(false, 50000U).wait_ms, 5000U);
}

TEST(restart_mining_forgets_a_latch_and_failures)
{
    HashGateState gate;
    ASSERT_TRUE(!gate.resetArmRetriesLocked()); // nothing to forget

    for (uint32_t i = 0U; i < 4U; i++)
    {
        (void)gate.noteArmResultLocked(false, 1000U);
    }
    ASSERT_TRUE(gate.armLatched());
    ASSERT_TRUE(gate.resetArmRetriesLocked());
    ASSERT_TRUE(!gate.armLatched());
    ASSERT_EQ(gate.armFailures(), 0U);
    ASSERT_EQ(gate.nextArmMs(), 0U);

    (void)gate.noteArmResultLocked(false, 1000U);
    ASSERT_TRUE(gate.resetArmRetriesLocked());
    ASSERT_EQ(gate.nextArmMs(), 0U);
}

TEST(quiesce_and_arm_notes_set_the_gated_flag_and_time)
{
    HashGateState gate;
    gate.noteQuiescedLocked(true, 5000U);
    ASSERT_TRUE(gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 5000U);

    gate.noteArmedLocked(true); // rail still down: the time stays
    ASSERT_TRUE(gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 5000U);

    gate.noteArmedLocked(false);
    ASSERT_TRUE(!gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 0U);

    // A quiesce that left the rail up does not gate.
    gate.noteQuiescedLocked(false, 9000U);
    ASSERT_TRUE(!gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 0U);
}

TEST(the_boot_gate_waits_for_the_network_and_arms_on_it_alone)
{
    HashGateState gate;
    gate.requestFaultHoldLocked();
    (void)gate.evaluateLocked(online(true), 10U); // reason FAULT_HOLD
    (void)gate.releaseFaultHoldLocked();
    gate.markGatedAtBootLocked(500U);
    ASSERT_TRUE(gate.gated());
    ASSERT_EQ(gate.gatedSinceMs(), 500U);
    ASSERT_TRUE(gate.reason() == HashGateReason::NETWORK);
    // A network gate arms with the network up, before any pool work.
    ASSERT_TRUE(gate.evaluateLocked(online(false), 600U).arm);

    // The unlocked fallback records the gate but keeps the reason.
    HashGateState fallback;
    fallback.latchRecoveryHoldLocked();
    (void)fallback.evaluateLocked(online(true), 10U);
    fallback.markGated(700U);
    ASSERT_TRUE(fallback.gated());
    ASSERT_EQ(fallback.gatedSinceMs(), 700U);
    ASSERT_TRUE(fallback.reason() == HashGateReason::FAULT_HOLD);
}

TEST(gated_for_no_work_needs_the_no_work_reason)
{
    HashGateState gate;
    ASSERT_TRUE(!gate.gatedForNoWork());
    ASSERT_TRUE(!gate.evaluateLocked(online(false), 1000U).quiesce);
    ASSERT_TRUE(gate.evaluateLocked(online(false), 121000U).quiesce);
    ASSERT_TRUE(gate.reason() == HashGateReason::NO_WORK);
    ASSERT_TRUE(!gate.gatedForNoWork()); // not yet gated
    gate.noteQuiescedLocked(true, 122000U);
    ASSERT_TRUE(gate.gatedForNoWork());
}

PM_HOST_TEST_MAIN()
