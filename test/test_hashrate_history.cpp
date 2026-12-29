// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hashrate_history.cpp
 * @brief Host-based tests for the 24 h per-minute hashrate history
 *
 * The firmware samples hashrate every 2 s from a background task and folds the samples
 * into one-minute buckets kept in PSRAM. These tests pin the bucketing rules the
 * dashboard relies on: one mean per minute, the open minute withheld, gaps left as
 * gaps rather than filled with invented buckets, and a bounded ring.
 */

#include "gateway/hashrate_history.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using PMGateway::HashrateHistory;
using PMGateway::HashrateHistoryPoint;
using PMGateway::hashrateHistoryAddSample;
using PMGateway::hashrateHistorySnapshot;
using PMGateway::HASHRATE_HISTORY_CAPACITY;

// The firmware instance is zero-initialised PSRAM BSS; mirror that here.
static HashrateHistory g_history;
static HashrateHistoryPoint g_out[HASHRATE_HISTORY_CAPACITY + 8U];

static void resetHistory()
{
    std::memset(&g_history, 0, sizeof(g_history));
    std::memset(g_out, 0, sizeof(g_out));
}

TEST(zeroed_history_is_empty)
{
    resetHistory();
    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 0U);
}

TEST(open_minute_is_withheld)
{
    resetHistory();
    hashrateHistoryAddSample(&g_history, 120U, 500000000000ULL);
    hashrateHistoryAddSample(&g_history, 122U, 600000000000ULL);
    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 0U);
}

TEST(minute_rollover_appends_mean)
{
    resetHistory();
    hashrateHistoryAddSample(&g_history, 120U, 500000000000ULL);
    hashrateHistoryAddSample(&g_history, 150U, 600000000000ULL);
    hashrateHistoryAddSample(&g_history, 179U, 700000000000ULL);
    hashrateHistoryAddSample(&g_history, 180U, 100000000000ULL);

    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 1U);
    ASSERT_EQ(g_out[0].bucket_start_s, 120U);
    ASSERT_NEAR(g_out[0].hashrate_hs, 6.0e11, 1.0e6);
}

TEST(zero_hashrate_is_a_real_bucket)
{
    resetHistory();
    hashrateHistoryAddSample(&g_history, 0U, 0ULL);
    hashrateHistoryAddSample(&g_history, 60U, 0ULL);
    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 1U);
    ASSERT_NEAR(g_out[0].hashrate_hs, 0.0, 0.5);
}

TEST(gap_in_sampling_invents_no_buckets)
{
    resetHistory();
    hashrateHistoryAddSample(&g_history, 60U, 500000000000ULL);
    // Five minutes with no samples, then sampling resumes.
    hashrateHistoryAddSample(&g_history, 420U, 550000000000ULL);
    hashrateHistoryAddSample(&g_history, 480U, 560000000000ULL);

    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 2U);
    ASSERT_EQ(g_out[0].bucket_start_s, 60U);
    ASSERT_EQ(g_out[1].bucket_start_s, 420U);
}

TEST(sample_older_than_open_bucket_is_ignored)
{
    resetHistory();
    hashrateHistoryAddSample(&g_history, 300U, 500000000000ULL);
    hashrateHistoryAddSample(&g_history, 100U, 900000000000ULL);
    hashrateHistoryAddSample(&g_history, 360U, 500000000000ULL);

    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY), 1U);
    ASSERT_NEAR(g_out[0].hashrate_hs, 5.0e11, 1.0e6);
}

TEST(ring_wraps_and_keeps_newest_oldest_first)
{
    resetHistory();
    const uint32_t minutes = static_cast<uint32_t>(HASHRATE_HISTORY_CAPACITY) + 10U;
    for (uint32_t m = 0U; m <= minutes; m++)
    {
        hashrateHistoryAddSample(&g_history, m * 60U, static_cast<uint64_t>(m) * 1000000000ULL);
    }

    const size_t n = hashrateHistorySnapshot(g_history, g_out, HASHRATE_HISTORY_CAPACITY + 8U);
    ASSERT_EQ(n, HASHRATE_HISTORY_CAPACITY);
    // Minutes 0..minutes-1 closed; the oldest 10 fell off the ring.
    ASSERT_EQ(g_out[0].bucket_start_s, 10U * 60U);
    ASSERT_EQ(g_out[n - 1U].bucket_start_s, (minutes - 1U) * 60U);
    for (size_t i = 1U; i < n; i++)
    {
        ASSERT_EQ(g_out[i].bucket_start_s, g_out[i - 1U].bucket_start_s + 60U);
    }
}

TEST(snapshot_honours_smaller_buffer_with_newest_points)
{
    resetHistory();
    for (uint32_t m = 0U; m <= 5U; m++)
    {
        hashrateHistoryAddSample(&g_history, m * 60U, 1000000000ULL);
    }

    ASSERT_EQ(hashrateHistorySnapshot(g_history, g_out, 2U), 2U);
    ASSERT_EQ(g_out[0].bucket_start_s, 3U * 60U);
    ASSERT_EQ(g_out[1].bucket_start_s, 4U * 60U);
    ASSERT_EQ(hashrateHistorySnapshot(g_history, nullptr, 2U), 0U);
}

// ---------------------------------------------------------------------------
// Short trailing mean ("current hashrate")
// ---------------------------------------------------------------------------

using PMGateway::TrailingAverager;
using PMGateway::trailingAveragerAdd;
using PMGateway::trailingAveragerMean;
using PMGateway::TRAILING_AVERAGER_CAPACITY;

static TrailingAverager g_avg;

static void resetAverager()
{
    std::memset(&g_avg, 0, sizeof(g_avg));
}

TEST(averager_empty_has_no_mean)
{
    resetAverager();
    uint64_t out = 123U;
    ASSERT_TRUE(!trailingAveragerMean(g_avg, 100U, 30U, &out));
    ASSERT_EQ(out, 123U);
    ASSERT_TRUE(!trailingAveragerMean(g_avg, 100U, 30U, nullptr));
}

TEST(averager_means_samples_inside_window_only)
{
    resetAverager();
    trailingAveragerAdd(&g_avg, 60U, 900U); // older than the window
    trailingAveragerAdd(&g_avg, 72U, 100U);
    trailingAveragerAdd(&g_avg, 80U, 200U);
    trailingAveragerAdd(&g_avg, 90U, 300U);

    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, 90U, 30U, &out));
    ASSERT_EQ(out, 200U);
}

TEST(averager_window_edge_is_exclusive)
{
    resetAverager();
    trailingAveragerAdd(&g_avg, 60U, 1000U); // exactly now - window: outside
    trailingAveragerAdd(&g_avg, 62U, 500U);
    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, 90U, 30U, &out));
    ASSERT_EQ(out, 500U);
}

TEST(averager_early_uptime_uses_everything)
{
    resetAverager();
    trailingAveragerAdd(&g_avg, 0U, 100U);
    trailingAveragerAdd(&g_avg, 2U, 300U);
    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, 4U, 30U, &out));
    ASSERT_EQ(out, 200U);
}

TEST(averager_gap_leaves_only_recent_samples)
{
    resetAverager();
    trailingAveragerAdd(&g_avg, 100U, 100U);
    trailingAveragerAdd(&g_avg, 102U, 100U);
    uint64_t out = 0U;
    // Nothing sampled in the last 30 s.
    ASSERT_TRUE(!trailingAveragerMean(g_avg, 200U, 30U, &out));
    trailingAveragerAdd(&g_avg, 200U, 700U);
    ASSERT_TRUE(trailingAveragerMean(g_avg, 200U, 30U, &out));
    ASSERT_EQ(out, 700U);
}

TEST(averager_wraps_and_keeps_newest)
{
    resetAverager();
    for (uint32_t i = 0U; i < static_cast<uint32_t>(TRAILING_AVERAGER_CAPACITY) + 20U; i++)
    {
        trailingAveragerAdd(&g_avg, i * 2U, (i < 30U) ? 0U : 1000U);
    }
    const uint32_t now = (static_cast<uint32_t>(TRAILING_AVERAGER_CAPACITY) + 19U) * 2U;
    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, now, 30U, &out));
    ASSERT_EQ(out, 1000U);
}

TEST(averager_reduces_window_noise)
{
    // Alternating +-10 % windows (5 s each, sampled every 2 s) average out over 30 s.
    resetAverager();
    for (uint32_t t = 0U; t <= 60U; t += 2U)
    {
        const uint64_t window_value = ((t / 5U) % 2U == 0U) ? 550000000000ULL : 450000000000ULL;
        trailingAveragerAdd(&g_avg, t, window_value);
    }
    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, 60U, 30U, &out));
    ASSERT_NEAR(static_cast<double>(out), 5.0e11, 2.5e10);
}

TEST(averager_means_chip_power_in_milliwatts)
{
    // The display feeds chip power in mW; a jumpy VR reading settles to its mean.
    resetAverager();
    const uint64_t readings_mw[] = {17200U, 19800U, 18100U, 18900U, 17600U, 18400U};
    uint32_t t = 100U;
    for (const uint64_t mw : readings_mw)
    {
        trailingAveragerAdd(&g_avg, t, mw);
        t += 2U;
    }
    uint64_t out = 0U;
    ASSERT_TRUE(trailingAveragerMean(g_avg, t - 2U, 30U, &out));
    ASSERT_EQ(out, 18333U);
}

PM_HOST_TEST_MAIN()
