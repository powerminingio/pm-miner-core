// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_maintenance_state.cpp
 * @brief Host tests for MaintenanceState and HashrateHold
 *
 * Pins the single heavy-path claim, the periodic schedule (due at exactly the interval since the
 * last re-init, never before the clock starts, never while claimed), the PGOOD recovery queue (a
 * re-init serves it), and the 45 s hashrate hold that reports the pre-maintenance figure only while
 * it is higher.
 */

#include "mining/maintenance_state.h"

#include <cstdint>
#include "host_test.h"

using PMMining::HashrateHold;
using PMMining::MaintenanceState;

TEST(starts_unscheduled_and_unclaimed)
{
    const MaintenanceState state;
    ASSERT_TRUE(!state.enabled());
    ASSERT_EQ(state.intervalMs(), 0U);
    ASSERT_TRUE(!state.inProgress());
    ASSERT_TRUE(!state.pgoodRecoveryPending());
}

TEST(periodic_maintenance_is_due_at_the_interval_since_the_clock_started)
{
    MaintenanceState state;
    state.start(true, 10800000U, 5000U);
    ASSERT_TRUE(state.enabled());
    ASSERT_EQ(state.intervalMs(), 10800000U);

    uint64_t last_ms = 0U;
    uint32_t interval_ms = 0U;
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(5000U + 10799999U, &last_ms, &interval_ms));
    ASSERT_EQ(last_ms, 5000U);
    ASSERT_EQ(interval_ms, 10800000U);
    ASSERT_TRUE(!state.inProgress());

    ASSERT_TRUE(state.claimPeriodicIfDueLocked(5000U + 10800000U, &last_ms, &interval_ms));
    ASSERT_TRUE(state.inProgress());
    // Claimed: not due again until released.
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(5000U + 20000000U, &last_ms, &interval_ms));
}

TEST(disabled_or_unstarted_maintenance_is_never_due)
{
    MaintenanceState state;
    uint64_t last_ms = 1U;
    uint32_t interval_ms = 1U;
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(UINT64_MAX / 2U, &last_ms, &interval_ms));
    ASSERT_EQ(last_ms, 0U);
    ASSERT_EQ(interval_ms, 0U);

    state.start(false, 60000U, 1000U); // disabled: the clock does not start
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(10000000U, &last_ms, &interval_ms));
    ASSERT_EQ(last_ms, 0U);

    state.start(true, 0U, 1000U); // enabled with no interval
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(10000000U, &last_ms, &interval_ms));
}

TEST(one_claim_covers_every_heavy_path)
{
    MaintenanceState state;
    state.start(true, 1000U, 1U);
    ASSERT_TRUE(state.tryClaimLocked());
    ASSERT_TRUE(!state.tryClaimLocked());
    uint64_t last_ms = 0U;
    uint32_t interval_ms = 0U;
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(100000U, &last_ms, &interval_ms));
    state.releaseLocked();
    ASSERT_TRUE(!state.inProgress());
    state.claimLocked();
    ASSERT_TRUE(state.inProgress());
    ASSERT_TRUE(!state.tryClaimLocked());
}

TEST(a_pgood_claim_dequeues_the_recovery)
{
    MaintenanceState state;
    state.requestPgoodRecoveryLocked();
    ASSERT_TRUE(state.pgoodRecoveryPending());
    state.claimPgoodRecoveryLocked();
    ASSERT_TRUE(!state.pgoodRecoveryPending());
    ASSERT_TRUE(state.inProgress());

    state.requestPgoodRecoveryLocked();
    state.dropPgoodRecoveryLocked();
    ASSERT_TRUE(!state.pgoodRecoveryPending());
}

TEST(a_reinit_restarts_the_clock_and_serves_a_queued_pgood_recovery)
{
    MaintenanceState state;
    state.start(true, 1000U, 100U);
    ASSERT_TRUE(state.tryClaimLocked());
    state.requestPgoodRecoveryLocked(); // the re-init's own rail-off
    state.noteReinitDoneLocked(50000U);
    state.releaseLocked();
    ASSERT_TRUE(!state.pgoodRecoveryPending());

    uint64_t last_ms = 0U;
    uint32_t interval_ms = 0U;
    ASSERT_TRUE(!state.claimPeriodicIfDueLocked(50999U, &last_ms, &interval_ms));
    ASSERT_EQ(last_ms, 50000U);
    ASSERT_TRUE(state.claimPeriodicIfDueLocked(51000U, &last_ms, &interval_ms));
}

TEST(stop_clears_the_schedule_and_the_claim_but_not_a_queued_recovery)
{
    MaintenanceState state;
    state.start(true, 1000U, 100U);
    state.claimLocked();
    state.requestPgoodRecoveryLocked();
    state.stop();
    ASSERT_TRUE(!state.enabled());
    ASSERT_EQ(state.intervalMs(), 0U);
    ASSERT_TRUE(!state.inProgress());
    ASSERT_TRUE(state.pgoodRecoveryPending());

    // A start releases a claim left from the previous run.
    state.claimLocked();
    state.start(false, 0U, 0U);
    ASSERT_TRUE(!state.inProgress());
}

TEST(the_hold_reports_the_held_figure_only_while_active_and_higher)
{
    ASSERT_EQ(HashrateHold::kHoldAfterReinitMs, 45000U);
    ASSERT_EQ(HashrateHold::select(100U, 500U, true), 500U);
    ASSERT_EQ(HashrateHold::select(600U, 500U, true), 600U);
    ASSERT_EQ(HashrateHold::select(100U, 500U, false), 100U);
}

// With both pools down the A3197's estimate would stay at its last value until the gate closes; it
// refreshes only while results are polled.
TEST(no_work_outside_maintenance_reports_zero_not_the_last_estimate)
{
    // Mining normally.
    ASSERT_EQ(HashrateHold::report(583U, 0U, false, false, true), 583U);
    // Gated: zero.
    ASSERT_EQ(HashrateHold::report(583U, 583U, false, true, true), 0U);
    // No work out, no maintenance: zero, not the frozen estimate.
    ASSERT_EQ(HashrateHold::report(583U, 583U, false, false, false), 0U);
    // A re-init has no work out either; it keeps the held figure.
    ASSERT_EQ(HashrateHold::report(0U, 583U, true, false, true), 583U);
    // After the re-init, waiting for the pool's next job: the hold does not cover that.
    ASSERT_EQ(HashrateHold::report(0U, 583U, true, false, false), 0U);
}

TEST(the_hold_keeps_the_last_good_figure_and_lasts_45_s_after_a_reinit)
{
    HashrateHold hold;
    ASSERT_EQ(hold.valueHps(), 0U);
    ASSERT_EQ(hold.untilMs(), 0U);

    hold.noteLiveLocked(900U);
    hold.captureLocked(0U); // a zero reading keeps the last good one
    ASSERT_EQ(hold.valueHps(), 900U);
    hold.captureLocked(700U);
    ASSERT_EQ(hold.valueHps(), 700U);

    hold.holdAfterReinitLocked(10000U);
    ASSERT_EQ(hold.untilMs(), 55000U);

    hold.clear();
    ASSERT_EQ(hold.valueHps(), 0U);
    ASSERT_EQ(hold.untilMs(), 0U);
}

PM_HOST_TEST_MAIN()
