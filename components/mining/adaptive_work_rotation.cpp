// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file adaptive_work_rotation.cpp
 * @brief Adaptive work rotation and the duplicate-nonce history
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/adaptive_work_rotation.h"
#include "esp_attr.h"
#include "esp_log.h"

// The coordinator's tag: these lines were the coordinator's before the move.
static const char *TAG = "MiningCoordinator";

namespace PMMining
{

/* 2 KB, placed in PSRAM for the same reason as MiningCoordinator::recent_works_:
 * task context only, under the coordinator's mutex, never a DMA target. It is a
 * large slice of the internal free heap during provisioning but nothing in PSRAM. */
EXT_RAM_BSS_ATTR uint64_t AdaptiveWorkRotation::nonce_history_[kNonceHistorySize] = {};

void AdaptiveWorkRotation::setDefaultInterval(uint32_t interval_ms)
{
    work_rotation_interval_ms_ = interval_ms;
    default_work_rotation_ms_ = interval_ms;
}

bool AdaptiveWorkRotation::recordHitLocked(uint32_t dispatch_seq, uint32_t nonce,
                                           uint16_t version_bits, uint64_t now_ms)
{
    const bool is_duplicate = isDuplicateNonceLocked(dispatch_seq, nonce, version_bits);
    if (is_duplicate)
    {
        duplicate_nonces_++;
    }
    noteHitForRotationLocked(is_duplicate, now_ms);
    return is_duplicate;
}

bool AdaptiveWorkRotation::isDuplicateNonceLocked(uint32_t dispatch_seq, uint32_t nonce,
                                                  uint16_t version_bits)
{
    const uint64_t key = (static_cast<uint64_t>(dispatch_seq) * kNonceHashMultiplier) ^
                         (static_cast<uint64_t>(nonce) << 16) ^ static_cast<uint64_t>(version_bits);

    for (size_t i = 0; i < nonce_history_count_; i++)
    {
        if (nonce_history_[i] == key)
        {
            return true;
        }
    }

    nonce_history_[nonce_history_idx_] = key;
    nonce_history_idx_ = (nonce_history_idx_ + 1U) % kNonceHistorySize;
    if (nonce_history_count_ < kNonceHistorySize)
    {
        nonce_history_count_++;
    }
    return false;
}

void AdaptiveWorkRotation::noteHitForRotationLocked(bool was_duplicate, uint64_t now_ms)
{
    if (!was_duplicate)
    {
        clean_hits_since_change_++;
        return;
    }

    clean_hits_since_change_ = 0U;
    if (++duplicates_since_change_ < kDuplicatesBeforeTighten)
    {
        return;
    }
    duplicates_since_change_ = 0U;

    // Remember the rate that failed, so relaxing never returns to it.
    if (work_rotation_interval_ms_ > last_bad_rotation_ms_)
    {
        last_bad_rotation_ms_ = work_rotation_interval_ms_;
    }

    if (work_rotation_interval_ms_ > kMinAdaptiveRotationMs)
    {
        uint32_t next = work_rotation_interval_ms_ / 2U;
        if (next < kMinAdaptiveRotationMs)
        {
            next = kMinAdaptiveRotationMs;
        }
        ESP_LOGW(TAG, "Chip re-walking stale work; work rotation %lu -> %lu ms",
                 static_cast<unsigned long>(work_rotation_interval_ms_),
                 static_cast<unsigned long>(next));
        work_rotation_interval_ms_ = next;
        return;
    }

    if ((now_ms - last_starved_warn_ms_) >= kStarvedWarnIntervalMs)
    {
        // Nothing left to give. Either the pool's version-rolling grant is too
        // narrow for this ASIC or the chip is not rolling at all; no host-side
        // rate can cover it.
        last_starved_warn_ms_ = now_ms;
        ESP_LOGW(TAG,
                 "Chip still re-walking at the %lu ms floor. The pool's version-rolling "
                 "grant is too narrow to keep this ASIC fed; expect rejected shares.",
                 static_cast<unsigned long>(kMinAdaptiveRotationMs));
    }
}

void AdaptiveWorkRotation::relaxWorkRotationLocked()
{
    // Never slower than the per-ASIC default, and never back up to a rate
    // that has already produced duplicates on this pool - rediscovering it
    // every 40 clean hits would be a permanent slow oscillation.
    uint32_t ceiling = default_work_rotation_ms_;
    if (last_bad_rotation_ms_ != 0U)
    {
        const uint32_t safe = last_bad_rotation_ms_ - (last_bad_rotation_ms_ / 4U);
        if (safe < ceiling)
        {
            ceiling = safe;
        }
    }
    if (work_rotation_interval_ms_ >= ceiling)
    {
        return;
    }
    if (clean_hits_since_change_ < kCleanHitsBeforeRelax)
    {
        return;
    }
    clean_hits_since_change_ = 0U;

    uint32_t next = work_rotation_interval_ms_ + (work_rotation_interval_ms_ / 2U);
    if (next > ceiling)
    {
        next = ceiling;
    }
    ESP_LOGI(TAG, "%lu clean hits; work rotation %lu -> %lu ms",
             static_cast<unsigned long>(kCleanHitsBeforeRelax),
             static_cast<unsigned long>(work_rotation_interval_ms_),
             static_cast<unsigned long>(next));
    work_rotation_interval_ms_ = next;
}

} // namespace PMMining
