// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file poll_liveness.cpp
 * @brief Stall detection for mine_results
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/poll_liveness.h"

namespace PMMining
{

PollLivenessVerdict PollLivenessMonitor::check(bool policing, uint64_t now_ms)
{
    PollLivenessVerdict verdict = {};
    const uint32_t iterations = poll_loop_iterations_;

    if (!policing)
    {
        liveness_last_iterations_ = iterations;
        liveness_last_progress_ms_ = now_ms;
        liveness_stall_reported_ = false;
        return verdict;
    }

    if (liveness_last_progress_ms_ == 0U)
    {
        liveness_last_iterations_ = iterations;
        liveness_last_progress_ms_ = now_ms;
        return verdict;
    }

    if (iterations != liveness_last_iterations_)
    {
        if (liveness_stall_reported_)
        {
            verdict.recovered = true;
            verdict.recovered_after_ms = now_ms - liveness_last_progress_ms_;
        }
        liveness_last_iterations_ = iterations;
        liveness_last_progress_ms_ = now_ms;
        liveness_stall_reported_ = false;
        return verdict;
    }

    const uint64_t stalled_ms = now_ms - liveness_last_progress_ms_;
    if (stalled_ms < kPollStallWarnMs)
    {
        return verdict;
    }

    verdict.stalled = true;
    verdict.stalled_ms = stalled_ms;
    verdict.first_report = !liveness_stall_reported_;
    liveness_stall_reported_ = true;
    verdict.restart = (stalled_ms >= kPollStallRestartMs);
    return verdict;
}

} // namespace PMMining
