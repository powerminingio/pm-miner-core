// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file share_stats.cpp
 * @brief Share counters, best difficulty and the Top-N scoreboard
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/share_stats.h"
#include "core/config_manager.h"
#include "esp_err.h"
#include "esp_log.h"

// The coordinator's tag: these lines were the coordinator's before the move.
static const char *TAG = "MiningCoordinator";
// Legacy u32 key (saturates at ~4.29 G); read once for migration, never written.
static constexpr const char *NVS_KEY_BEST_DIFFICULTY_LIFETIME_LEGACY = "m_best_diff";
static constexpr const char *NVS_KEY_BEST_DIFFICULTY_LIFETIME = "m_best_diff64";
static constexpr const char *NVS_KEY_TOP_SHARES = "m_top_shares";

namespace PMMining
{

PersistedShareRecords ShareStats::loadPersisted()
{
    auto &cfg = PMCore::ConfigManager::instance();
    uint32_t legacy_best_difficulty = 0U;
    uint64_t persisted_best_difficulty = 0U;
    (void)cfg.getUint32(NVS_KEY_BEST_DIFFICULTY_LIFETIME_LEGACY, &legacy_best_difficulty, 0U,
                        false);
    (void)cfg.getUint64(NVS_KEY_BEST_DIFFICULTY_LIFETIME, &persisted_best_difficulty, 0U, false);
    if (static_cast<uint64_t>(legacy_best_difficulty) > persisted_best_difficulty)
    {
        persisted_best_difficulty = static_cast<uint64_t>(legacy_best_difficulty);
    }

    PersistedShareRecords records = {};
    records.best_difficulty_lifetime = persisted_best_difficulty;
    uint8_t top_shares_blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    size_t top_shares_blob_len = sizeof(top_shares_blob);
    if (cfg.getBlob(NVS_KEY_TOP_SHARES, top_shares_blob, &top_shares_blob_len) == ESP_OK)
    {
        if (!shareScoreboardDecode(top_shares_blob, top_shares_blob_len, &records.top_shares))
        {
            ESP_LOGW(TAG, "Ignoring unrecognised top shares blob (%u bytes)",
                     static_cast<unsigned int>(top_shares_blob_len));
        }
    }
    return records;
}

void ShareStats::logLoaded(const PersistedShareRecords &records)
{
    if (records.best_difficulty_lifetime > 0U)
    {
        ESP_LOGI(TAG, "Loaded lifetime best difficulty: %llu",
                 static_cast<unsigned long long>(records.best_difficulty_lifetime));
    }
    ESP_LOGI(TAG, "Loaded %u top shares",
             static_cast<unsigned int>(shareScoreboardCount(&records.top_shares)));
}

void ShareStats::persistLifetimeBest(uint64_t best_difficulty_lifetime_to_persist)
{
    auto &cfg = PMCore::ConfigManager::instance();
    esp_err_t err = cfg.setUint64(NVS_KEY_BEST_DIFFICULTY_LIFETIME,
                                  best_difficulty_lifetime_to_persist);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to persist lifetime best difficulty (%llu): %s",
                 static_cast<unsigned long long>(best_difficulty_lifetime_to_persist),
                 esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "New lifetime best difficulty: %llu",
                 static_cast<unsigned long long>(best_difficulty_lifetime_to_persist));
    }
}

void ShareStats::persistTopShares(const ShareScoreboard &top_shares_to_persist,
                                  uint64_t share_difficulty_exact, uint32_t ntime)
{
    uint8_t top_shares_blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    esp_err_t err = ESP_FAIL;
    if (shareScoreboardEncode(&top_shares_to_persist, top_shares_blob, sizeof(top_shares_blob)))
    {
        auto &cfg = PMCore::ConfigManager::instance();
        err = cfg.setBlob(NVS_KEY_TOP_SHARES, top_shares_blob, sizeof(top_shares_blob));
    }
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to persist top shares: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "New top-%u share: diff=%llu ntime=%lu",
                 static_cast<unsigned int>(SHARE_SCOREBOARD_SIZE),
                 static_cast<unsigned long long>(share_difficulty_exact),
                 static_cast<unsigned long>(ntime));
    }
}

void ShareStats::restoreLocked(const PersistedShareRecords &records)
{
    best_difficulty_session_ = 0U;
    best_difficulty_lifetime_ = records.best_difficulty_lifetime;
    top_shares_ = records.top_shares;
}

void ShareStats::noteRejectedLocked(bool stale)
{
    shares_rejected_++;
    if (stale)
    {
        shares_stale_++;
    }
}

ValidShareOutcome ShareStats::recordValidShareLocked(uint64_t share_difficulty_exact,
                                                     uint32_t ntime)
{
    ValidShareOutcome outcome = {};
    if (share_difficulty_exact > best_difficulty_session_)
    {
        best_difficulty_session_ = share_difficulty_exact;
    }
    if (share_difficulty_exact > best_difficulty_lifetime_)
    {
        outcome.new_lifetime_best = true;
        outcome.previous_lifetime_best = best_difficulty_lifetime_;
        best_difficulty_lifetime_ = share_difficulty_exact;
        outcome.lifetime_best = best_difficulty_lifetime_;
    }
    if (shareScoreboardInsert(&top_shares_, share_difficulty_exact, ntime))
    {
        outcome.top_shares = top_shares_;
        outcome.top_shares_changed = true;
    }
    return outcome;
}

size_t ShareStats::copyTopSharesLocked(ShareScoreboardEntry *out, size_t max_count) const
{
    size_t count = shareScoreboardCount(&top_shares_);
    if (count > max_count)
    {
        count = max_count;
    }
    for (size_t i = 0U; i < count; i++)
    {
        out[i] = top_shares_.entries[i];
    }
    return count;
}

} // namespace PMMining
