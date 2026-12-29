// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_latency.cpp
 * @brief Pool round-trip latency
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/pool_latency.h"
#include <cstring>

namespace PMMining
{

void PoolLatencyTracker::recordSubmitLocked(uint64_t submit_ms)
{
    last_share_submit_time_ms_ = submit_ms;

    if (pending_share_submit_count_ < kPendingShareTimestampsSize)
    {
        uint8_t tail = static_cast<uint8_t>((pending_share_submit_head_ +
                                             pending_share_submit_count_) %
                                            kPendingShareTimestampsSize);
        pending_share_submit_ms_[tail] = submit_ms;
        pending_share_submit_count_++;
    }
    else
    {
        // Queue full: drop oldest timestamp and keep the newest.
        pending_share_submit_ms_[pending_share_submit_head_] = submit_ms;
        pending_share_submit_head_ =
            static_cast<uint8_t>((pending_share_submit_head_ + 1U) %
                                 kPendingShareTimestampsSize);
    }
}

bool PoolLatencyTracker::popOldestSubmitLocked(uint64_t *out_submit_ms)
{
    if (pending_share_submit_count_ == 0U)
    {
        return false;
    }
    *out_submit_ms = pending_share_submit_ms_[pending_share_submit_head_];
    pending_share_submit_head_ =
        static_cast<uint8_t>((pending_share_submit_head_ + 1U) % kPendingShareTimestampsSize);
    pending_share_submit_count_--;
    return true;
}

void PoolLatencyTracker::noteResponseLocked(uint64_t submit_ms, uint64_t now_ms)
{
    if (now_ms > submit_ms)
    {
        uint64_t latency = now_ms - submit_ms;
        if (latency > static_cast<uint64_t>(UINT32_MAX))
        {
            latency = static_cast<uint64_t>(UINT32_MAX);
        }
        last_pool_latency_ms_ = static_cast<uint32_t>(latency);
    }
    else
    {
        last_pool_latency_ms_ = 0U;
    }
}

void PoolLatencyTracker::resetLocked()
{
    std::memset(pending_share_submit_ms_, 0, sizeof(pending_share_submit_ms_));
    pending_share_submit_head_ = 0U;
    pending_share_submit_count_ = 0U;
    last_pool_latency_ms_ = UINT32_MAX;
}

} // namespace PMMining
