// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file poll_liveness.h
 * @brief Stall detection for the result-polling task (mine_results)
 *
 * Owned by value by MiningCoordinator. beat() runs on the poll task at the start of every pass;
 * check() runs on the stats task, its single caller, with no lock, as the coordinator's members did
 * before. check() only decides: the coordinator logs, raises the fault and restarts the board.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <atomic>
#include <cstdint>

namespace PMMining
{

/// What one liveness check found.
struct PollLivenessVerdict
{
    /// The loop advanced after a reported stall: clear the fault.
    bool recovered;
    /// How long it had been stalled when it recovered, ms.
    uint64_t recovered_after_ms;
    /// The loop has not advanced for kPollStallWarnMs or longer.
    bool stalled;
    uint64_t stalled_ms;
    /// The first check of this stall: raise the fault.
    bool first_report;
    /// Stalled for kPollStallRestartMs or longer: restart the board.
    bool restart;
};

class PollLivenessMonitor
{
  public:
    /// Loop frozen this long is reported. Well above the worst legitimate
    /// blocking pass — periodic maintenance resets ASICs but returns rather
    /// than waiting for a pool job.
    static constexpr uint32_t kPollStallWarnMs = 60000U;
    /// Loop frozen this long is unrecoverable in place; restart the board.
    static constexpr uint32_t kPollStallRestartMs = 300000U;

    /// One poll-loop pass. Poll task only.
    void beat()
    {
        (void)poll_loop_iterations_.fetch_add(1U);
    }

    /// @p policing false before start() or after stop(): a stopped coordinator is
    /// not a stalled one. Stats task only.
    PollLivenessVerdict check(bool policing, uint64_t now_ms);

  private:
    /// Bumped once per result-polling loop pass. Single writer (the polling
    /// task), read by check() from the stats task; wrap is harmless since only
    /// change matters, not magnitude.
    std::atomic<uint32_t> poll_loop_iterations_{0U};
    /// check() bookkeeping. Touched only by its single caller.
    uint32_t liveness_last_iterations_ = 0U;
    uint64_t liveness_last_progress_ms_ = 0U;
    bool liveness_stall_reported_ = false;
};

} // namespace PMMining
