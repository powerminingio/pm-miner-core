// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pool_latency.cpp
 * @brief Host tests for PoolLatencyTracker
 *
 * Pins the FIFO pairing of pool responses to submits, the 16-entry queue that drops
 * the oldest when full, the saturation and the clock-did-not-advance rule, and what a
 * work reset clears.
 */

#include "mining/pool_latency.h"

#include <cstdint>
#include "host_test.h"

using PMMining::PoolLatencyTracker;

namespace
{

/// The coordinator's response path: pop the oldest submit, measure against now.
void respond(PoolLatencyTracker *tracker, uint64_t now_ms)
{
    uint64_t submit_ms = 0U;
    if (tracker->popOldestSubmitLocked(&submit_ms))
    {
        tracker->noteResponseLocked(submit_ms, now_ms);
    }
}

} // namespace

TEST(unknown_until_a_response_arrives)
{
    PoolLatencyTracker tracker = {};
    ASSERT_EQ(tracker.latencyMsLocked(), UINT32_MAX);
    ASSERT_EQ(tracker.lastSubmitMsLocked(), 0U);
    uint64_t submit_ms = 0U;
    ASSERT_TRUE(!tracker.popOldestSubmitLocked(&submit_ms));

    tracker.recordSubmitLocked(1000U);
    ASSERT_EQ(tracker.lastSubmitMsLocked(), 1000U);
    ASSERT_EQ(tracker.latencyMsLocked(), UINT32_MAX);
}

TEST(responses_pair_with_submits_oldest_first)
{
    PoolLatencyTracker tracker = {};
    tracker.recordSubmitLocked(1000U);
    tracker.recordSubmitLocked(1100U);
    ASSERT_EQ(tracker.lastSubmitMsLocked(), 1100U);

    respond(&tracker, 1250U);
    ASSERT_EQ(tracker.latencyMsLocked(), 250U);
    respond(&tracker, 1250U);
    ASSERT_EQ(tracker.latencyMsLocked(), 150U);

    // A response with nothing queued leaves the last latency alone.
    respond(&tracker, 9999U);
    ASSERT_EQ(tracker.latencyMsLocked(), 150U);
}

TEST(full_queue_drops_the_oldest_submit)
{
    PoolLatencyTracker tracker = {};
    for (uint64_t i = 0U; i < 17U; i++)
    {
        tracker.recordSubmitLocked(1000U + (i * 10U));
    }
    // 16 kept: submits 1..16 (1010..1160); the first (1000) was dropped.
    respond(&tracker, 2000U);
    ASSERT_EQ(tracker.latencyMsLocked(), 990U);
    for (uint32_t i = 0U; i < 15U; i++)
    {
        respond(&tracker, 2000U);
    }
    ASSERT_EQ(tracker.latencyMsLocked(), 840U);
    uint64_t submit_ms = 0U;
    ASSERT_TRUE(!tracker.popOldestSubmitLocked(&submit_ms));
    ASSERT_EQ(PoolLatencyTracker::kPendingShareTimestampsSize, 16U);
}

TEST(latency_saturates_and_a_stalled_clock_reads_zero)
{
    PoolLatencyTracker tracker = {};
    tracker.noteResponseLocked(0U, 0x1FFFFFFFFULL);
    ASSERT_EQ(tracker.latencyMsLocked(), UINT32_MAX);
    tracker.noteResponseLocked(500U, 500U);
    ASSERT_EQ(tracker.latencyMsLocked(), 0U);
    tracker.noteResponseLocked(500U, 400U);
    ASSERT_EQ(tracker.latencyMsLocked(), 0U);
}

TEST(work_reset_clears_queue_and_latency_but_not_the_last_submit)
{
    PoolLatencyTracker tracker = {};
    tracker.recordSubmitLocked(1000U);
    tracker.recordSubmitLocked(1200U);
    respond(&tracker, 1300U);
    ASSERT_EQ(tracker.latencyMsLocked(), 300U);

    tracker.resetLocked();
    ASSERT_EQ(tracker.latencyMsLocked(), UINT32_MAX);
    ASSERT_EQ(tracker.lastSubmitMsLocked(), 1200U);
    uint64_t submit_ms = 0U;
    ASSERT_TRUE(!tracker.popOldestSubmitLocked(&submit_ms));
}

PM_HOST_TEST_MAIN()
