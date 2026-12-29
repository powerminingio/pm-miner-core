// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_latency.h
 * @brief Pool round-trip latency: share submit timestamps matched to pool responses
 *
 * Owned by value by MiningCoordinator. No lock of its own: every method runs with the coordinator's
 * mutex held, where the coordinator ran the same code before (the Locked suffix). Time is passed
 * in, never read here.
 *
 * Responses are matched to submits in order (oldest first). The queue keeps the
 * newest kPendingShareTimestampsSize submits; when full the oldest is dropped.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

class PoolLatencyTracker
{
  public:
    static constexpr uint8_t kPendingShareTimestampsSize = 16U;

    /// Queue one submit timestamp and remember it as the last submit.
    void recordSubmitLocked(uint64_t submit_ms);

    /// Take the oldest queued submit for a pool response; false when none is queued.
    bool popOldestSubmitLocked(uint64_t *out_submit_ms);

    /// Latency of a response at @p now_ms to the submit at @p submit_ms (saturating;
    /// 0 when the clock did not advance).
    void noteResponseLocked(uint64_t submit_ms, uint64_t now_ms);

    /// Work reset: drop the queue and the last latency. The last submit time stays.
    void resetLocked();

    /// Last submit, esp_timer ms; 0 when nothing was submitted yet.
    uint64_t lastSubmitMsLocked() const
    {
        return last_share_submit_time_ms_;
    }

    /// Last measured round trip, ms; UINT32_MAX when unknown.
    uint32_t latencyMsLocked() const
    {
        return last_pool_latency_ms_;
    }

  private:
    // Widest first, so the object carries no padding hole.
    uint64_t pending_share_submit_ms_[kPendingShareTimestampsSize] = {};
    uint64_t last_share_submit_time_ms_ = 0;
    uint32_t last_pool_latency_ms_ = UINT32_MAX;
    uint8_t pending_share_submit_head_ = 0U;
    uint8_t pending_share_submit_count_ = 0U;
};

} // namespace PMMining
