// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file work_dispatch_state.h
 * @brief The work the coordinator is dispatching: the current job, whether there is
 *        usable work, its clock, the version mask on the chips, the last dispatched job
 *        and the new-job flags
 *
 * Owned by value by MiningCoordinator. No mutex of its own: a ...Locked method runs under the
 * coordinator's mutex_; the version-mask and job bookkeeping of a dispatch runs on the poll task
 * without it; the new-job flags are atomics (set by the
 * pool task, taken by the poll task). The coordinator keeps the driver calls (flush, submit,
 * version-mask writes) and logs.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"

#include <atomic>
#include <cstdint>

namespace PMMining
{

/// Which version-mask writes a dispatch owes the chips.
struct VersionMaskPush
{
    bool changed;     ///< The work's mask differs: every chip gets it
    bool refresh_due; ///< First dispatch, or kVersionMaskRefreshMs since the last write:
                      ///< chips that want a periodic refresh get it
};

class WorkDispatchState
{
  public:
    /// Reassert the version mask this often on chips that want it.
    static constexpr uint32_t kVersionMaskRefreshMs = 30000U;

    /// Zeroed midstate: incomplete or stub work, never sent to a chip.
    static bool isStub(const PMAsic::MiningWork &work);

    /// Make @p work current at @p now_ms; @p mark_has_work also marks it usable (a
    /// rotation keeps the flag as it is).
    void adoptLocked(const PMAsic::MiningWork &work, bool mark_has_work, uint64_t now_ms);
    /// No work, no clock, no pending job, no dispatched job, version mask 0.
    void resetLocked();

    bool hasWork() const
    {
        return has_work_;
    }
    uint64_t lastWorkMs() const
    {
        return last_work_time_ms_;
    }
    /// Copy the current work for a resume; false when there is none or it is a stub.
    bool copyResumeWorkLocked(PMAsic::MiningWork *out) const;

    uint32_t versionMask() const
    {
        return current_version_mask_;
    }
    void setVersionMaskLocked(uint32_t mask);

    /// What a dispatch of work with @p work_mask owes the chips; when anything is owed
    /// the mask becomes current. Poll task.
    VersionMaskPush planVersionMaskPush(uint32_t work_mask, uint64_t now_ms);
    /// At least one chip was written at @p now_ms. Poll task.
    void noteVersionMaskPushed(uint64_t now_ms);
    /// True when @p job_id is not the last dispatched job (flush on job change). Poll task.
    bool noteDispatchedJob(uint32_t job_id);

    /// A new pool job was queued; @p clean_jobs: the pool invalidated the old work.
    void signalNewJob(bool clean_jobs);
    bool newJobPending() const
    {
        return new_job_pending_;
    }
    /// Take the new-job signal; true when it carried clean_jobs.
    bool takeNewJob();

  private:
    PMAsic::MiningWork current_work_ = {};
    uint64_t last_work_time_ms_ = 0U;
    uint64_t last_version_mask_push_ms_ = 0U;
    uint32_t current_version_mask_ = 0U;
    uint32_t last_distributed_job_id_ = 0U;
    bool has_work_ = false;
    std::atomic<bool> new_job_pending_{false};
    std::atomic<bool> clean_job_pending_{false};
};

} // namespace PMMining
