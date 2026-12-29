// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_share_stats.cpp
 * @brief Host tests for ShareStats: share counters, best difficulty, Top-N and their NVS
 *
 * Pins strictly-greater best tracking, the personal-best "previous" value, the session reset, the
 * NVS key names and the legacy u32 migration.
 */

#include "mining/share_stats.h"
#include "core/config_manager.h"
#include "nvs.h"

#include <cstdint>
#include "host_test.h"

using PMMining::PersistedShareRecords;
using PMMining::SHARE_SCOREBOARD_BLOB_BYTES;
using PMMining::ShareScoreboard;
using PMMining::ShareScoreboardEntry;
using PMMining::ShareStats;
using PMMining::ValidShareOutcome;

namespace
{

PMCore::ConfigManager &cfg()
{
    return PMCore::ConfigManager::instance();
}

void freshNvs()
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
}

} // namespace

TEST(counters_count_hits_accepts_rejects_and_stale)
{
    ShareStats stats = {};
    stats.noteHitLocked();
    stats.noteHitLocked();
    stats.noteHitLocked();
    stats.noteAcceptedLocked();
    stats.noteRejectedLocked(false);
    stats.noteRejectedLocked(true);

    ASSERT_EQ(stats.sharesFoundLocked(), 3U);
    ASSERT_EQ(stats.sharesAcceptedLocked(), 1U);
    ASSERT_EQ(stats.sharesRejectedLocked(), 2U);
    // Stale is a subset of rejected.
    ASSERT_EQ(stats.sharesStaleLocked(), 1U);
}

TEST(first_share_sets_both_bests_and_beats_nothing)
{
    ShareStats stats = {};
    const ValidShareOutcome outcome = stats.recordValidShareLocked(1000U, 11U);

    ASSERT_TRUE(outcome.new_lifetime_best);
    // 0: the coordinator does not latch a personal best for the very first share.
    ASSERT_EQ(outcome.previous_lifetime_best, 0U);
    ASSERT_EQ(outcome.lifetime_best, 1000U);
    ASSERT_TRUE(outcome.top_shares_changed);
    ASSERT_EQ(outcome.top_shares.entries[0].difficulty, 1000U);
    ASSERT_EQ(outcome.top_shares.entries[0].ntime, 11U);
    ASSERT_EQ(stats.bestDifficultySessionLocked(), 1000U);
    ASSERT_EQ(stats.bestDifficultyLifetimeLocked(), 1000U);
}

TEST(lifetime_best_needs_a_strictly_higher_share)
{
    ShareStats stats = {};
    (void)stats.recordValidShareLocked(1000U, 1U);

    const ValidShareOutcome equal = stats.recordValidShareLocked(1000U, 2U);
    ASSERT_TRUE(!equal.new_lifetime_best);

    const ValidShareOutcome lower = stats.recordValidShareLocked(400U, 3U);
    ASSERT_TRUE(!lower.new_lifetime_best);
    ASSERT_EQ(stats.bestDifficultyLifetimeLocked(), 1000U);

    const ValidShareOutcome higher = stats.recordValidShareLocked(5000U, 4U);
    ASSERT_TRUE(higher.new_lifetime_best);
    ASSERT_EQ(higher.previous_lifetime_best, 1000U);
    ASSERT_EQ(higher.lifetime_best, 5000U);
}

TEST(top_n_change_is_reported_with_a_snapshot)
{
    ShareStats stats = {};
    (void)stats.recordValidShareLocked(300U, 3U);
    (void)stats.recordValidShareLocked(200U, 2U);
    (void)stats.recordValidShareLocked(100U, 1U);

    // Below the board: no change, nothing to persist.
    const ValidShareOutcome below = stats.recordValidShareLocked(50U, 9U);
    ASSERT_TRUE(!below.top_shares_changed);

    const ValidShareOutcome middle = stats.recordValidShareLocked(250U, 25U);
    ASSERT_TRUE(middle.top_shares_changed);
    ASSERT_TRUE(!middle.new_lifetime_best);
    ASSERT_EQ(middle.top_shares.entries[1].difficulty, 250U);
    ASSERT_EQ(middle.top_shares.entries[1].ntime, 25U);

    ShareScoreboardEntry out[5] = {};
    ASSERT_EQ(stats.copyTopSharesLocked(out, 5U), 3U);
    ASSERT_EQ(out[0].difficulty, 300U);
    ASSERT_EQ(out[2].difficulty, 200U);
    ASSERT_EQ(stats.copyTopSharesLocked(out, 2U), 2U);
}

TEST(pool_session_reset_clears_only_the_session_best)
{
    ShareStats stats = {};
    (void)stats.recordValidShareLocked(800U, 1U);
    stats.resetSessionBestLocked();
    ASSERT_EQ(stats.bestDifficultySessionLocked(), 0U);
    ASSERT_EQ(stats.bestDifficultyLifetimeLocked(), 800U);

    // A lower share in the new session is the session best, not a lifetime best.
    const ValidShareOutcome next = stats.recordValidShareLocked(300U, 2U);
    ASSERT_EQ(stats.bestDifficultySessionLocked(), 300U);
    ASSERT_TRUE(!next.new_lifetime_best);
}

TEST(restore_sets_lifetime_and_top_n_and_zeroes_the_session)
{
    ShareStats stats = {};
    (void)stats.recordValidShareLocked(900U, 1U);

    PersistedShareRecords records = {};
    records.best_difficulty_lifetime = 7000U;
    (void)PMMining::shareScoreboardInsert(&records.top_shares, 7000U, 70U);
    stats.restoreLocked(records);

    ASSERT_EQ(stats.bestDifficultySessionLocked(), 0U);
    ASSERT_EQ(stats.bestDifficultyLifetimeLocked(), 7000U);
    ShareScoreboardEntry out[3] = {};
    ASSERT_EQ(stats.copyTopSharesLocked(out, 3U), 1U);
    ASSERT_EQ(out[0].ntime, 70U);
}

TEST(lifetime_best_round_trips_through_the_u64_key)
{
    freshNvs();
    ShareStats::persistLifetimeBest(0x1234567890ULL);
    uint64_t stored = 0U;
    ASSERT_EQ(cfg().getUint64("m_best_diff64", &stored, 0U, false), ESP_OK);
    ASSERT_EQ(stored, 0x1234567890ULL);
    // The legacy u32 key is never written.
    ASSERT_TRUE(!test_stubs::nvs::contains("m_best_diff"));

    const PersistedShareRecords loaded = ShareStats::loadPersisted();
    ASSERT_EQ(loaded.best_difficulty_lifetime, 0x1234567890ULL);
}

TEST(legacy_u32_best_migrates_only_when_higher)
{
    freshNvs();
    ASSERT_EQ(cfg().setUint32("m_best_diff", 5000U), ESP_OK);
    ASSERT_EQ(cfg().setUint64("m_best_diff64", 4000U), ESP_OK);
    ASSERT_EQ(ShareStats::loadPersisted().best_difficulty_lifetime, 5000U);

    ASSERT_EQ(cfg().setUint64("m_best_diff64", 6000U), ESP_OK);
    ASSERT_EQ(ShareStats::loadPersisted().best_difficulty_lifetime, 6000U);
}

TEST(empty_nvs_loads_nothing_and_writes_nothing)
{
    freshNvs();
    const PersistedShareRecords loaded = ShareStats::loadPersisted();
    ASSERT_EQ(loaded.best_difficulty_lifetime, 0U);
    ASSERT_EQ(PMMining::shareScoreboardCount(&loaded.top_shares), 0U);
    // persist_if_missing is false: a read must not store a default.
    ASSERT_TRUE(!test_stubs::nvs::contains("m_best_diff"));
    ASSERT_TRUE(!test_stubs::nvs::contains("m_best_diff64"));
}

TEST(top_shares_round_trip_through_the_blob_key)
{
    freshNvs();
    ShareScoreboard board = {};
    (void)PMMining::shareScoreboardInsert(&board, 500U, 5U);
    (void)PMMining::shareScoreboardInsert(&board, 900U, 9U);
    ShareStats::persistTopShares(board, 900U, 9U);
    ASSERT_TRUE(test_stubs::nvs::contains("m_top_shares"));

    const PersistedShareRecords loaded = ShareStats::loadPersisted();
    ASSERT_EQ(PMMining::shareScoreboardCount(&loaded.top_shares), 2U);
    ASSERT_EQ(loaded.top_shares.entries[0].difficulty, 900U);
    ASSERT_EQ(loaded.top_shares.entries[1].ntime, 5U);
}

TEST(unrecognised_top_shares_blob_loads_empty)
{
    freshNvs();
    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    blob[0] = 0x7FU; // unknown version
    blob[1] = 10U;
    ASSERT_EQ(cfg().setBlob("m_top_shares", blob, sizeof(blob)), ESP_OK);
    const PersistedShareRecords loaded = ShareStats::loadPersisted();
    ASSERT_EQ(PMMining::shareScoreboardCount(&loaded.top_shares), 0U);
}

PM_HOST_TEST_MAIN()
