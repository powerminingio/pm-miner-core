// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_poll_liveness.cpp
 * @brief Host tests for PollLivenessMonitor
 *
 * Pins the mine_results stall rules: nothing is policed while stopped, the first check
 * only arms, 60 s without a pass is reported once, 300 s restarts, and a pass after a
 * reported stall clears it.
 */

#include "mining/poll_liveness.h"

#include <cstdint>
#include "host_test.h"

using PMMining::PollLivenessMonitor;
using PMMining::PollLivenessVerdict;

TEST(thresholds_are_the_coordinators)
{
    ASSERT_EQ(PollLivenessMonitor::kPollStallWarnMs, 60000U);
    ASSERT_EQ(PollLivenessMonitor::kPollStallRestartMs, 300000U);
}

TEST(a_stopped_coordinator_is_never_stalled)
{
    PollLivenessMonitor monitor;
    (void)monitor.check(true, 1000U);
    const PollLivenessVerdict v = monitor.check(false, 1000000U);
    ASSERT_TRUE(!v.stalled);
    // And a later start begins from the stop's time, not the old progress.
    ASSERT_TRUE(!monitor.check(true, 1000000U + 59999U).stalled);
}

TEST(the_first_check_only_arms)
{
    PollLivenessMonitor monitor;
    const PollLivenessVerdict v = monitor.check(true, 5000000U);
    ASSERT_TRUE(!v.stalled);
    ASSERT_TRUE(!v.recovered);
}

TEST(sixty_seconds_without_a_pass_is_reported_once)
{
    PollLivenessMonitor monitor;
    (void)monitor.check(true, 1000U);
    ASSERT_TRUE(!monitor.check(true, 60999U).stalled);

    PollLivenessVerdict v = monitor.check(true, 61000U);
    ASSERT_TRUE(v.stalled);
    ASSERT_EQ(v.stalled_ms, 60000U);
    ASSERT_TRUE(v.first_report);
    ASSERT_TRUE(!v.restart);

    v = monitor.check(true, 120000U);
    ASSERT_TRUE(v.stalled);
    ASSERT_TRUE(!v.first_report);
}

TEST(five_minutes_without_a_pass_restarts)
{
    PollLivenessMonitor monitor;
    (void)monitor.check(true, 1000U);
    ASSERT_TRUE(!monitor.check(true, 300999U).restart);
    const PollLivenessVerdict v = monitor.check(true, 301000U);
    ASSERT_TRUE(v.stalled);
    ASSERT_TRUE(v.restart);
}

TEST(a_pass_after_a_reported_stall_recovers)
{
    PollLivenessMonitor monitor;
    (void)monitor.check(true, 1000U);
    (void)monitor.check(true, 70000U);
    monitor.beat();
    PollLivenessVerdict v = monitor.check(true, 80000U);
    ASSERT_TRUE(v.recovered);
    ASSERT_EQ(v.recovered_after_ms, 79000U);
    ASSERT_TRUE(!v.stalled);

    // Progress without a reported stall is not a recovery.
    monitor.beat();
    v = monitor.check(true, 90000U);
    ASSERT_TRUE(!v.recovered);
    // And the stall clock restarted at the last progress.
    ASSERT_TRUE(!monitor.check(true, 149999U).stalled);
    ASSERT_TRUE(monitor.check(true, 150000U).first_report);
}

PM_HOST_TEST_MAIN()
