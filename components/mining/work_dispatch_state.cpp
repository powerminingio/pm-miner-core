// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file work_dispatch_state.cpp
 * @brief The coordinator's dispatch state
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/work_dispatch_state.h"

#include <cstring>

namespace PMMining
{

bool WorkDispatchState::isStub(const PMAsic::MiningWork &work)
{
    for (size_t i = 0; i < sizeof(work.midstate); i++)
    {
        if (work.midstate[i] != 0)
        {
            return false;
        }
    }
    return true;
}

void WorkDispatchState::adoptLocked(const PMAsic::MiningWork &work, bool mark_has_work,
                                    uint64_t now_ms)
{
    current_work_ = work;
    if (mark_has_work)
    {
        has_work_ = true;
    }
    last_work_time_ms_ = now_ms;
}

void WorkDispatchState::resetLocked()
{
    std::memset(&current_work_, 0, sizeof(current_work_));
    has_work_ = false;
    last_work_time_ms_ = 0U;
    new_job_pending_ = false;
    clean_job_pending_ = false;
    last_distributed_job_id_ = 0U;
    current_version_mask_ = 0U;
}

bool WorkDispatchState::copyResumeWorkLocked(PMAsic::MiningWork *out) const
{
    if (has_work_ && !isStub(current_work_))
    {
        *out = current_work_;
        return true;
    }
    return false;
}

void WorkDispatchState::setVersionMaskLocked(uint32_t mask)
{
    current_version_mask_ = mask;
}

VersionMaskPush WorkDispatchState::planVersionMaskPush(uint32_t work_mask, uint64_t now_ms)
{
    VersionMaskPush push = {};
    push.changed = (work_mask != current_version_mask_);
    push.refresh_due =
        (last_version_mask_push_ms_ == 0U) ||
        ((now_ms - last_version_mask_push_ms_) >= static_cast<uint64_t>(kVersionMaskRefreshMs));
    if (push.changed || push.refresh_due)
    {
        current_version_mask_ = work_mask;
    }
    return push;
}

void WorkDispatchState::noteVersionMaskPushed(uint64_t now_ms)
{
    last_version_mask_push_ms_ = now_ms;
}

bool WorkDispatchState::noteDispatchedJob(uint32_t job_id)
{
    const bool job_changed = (job_id != last_distributed_job_id_);
    last_distributed_job_id_ = job_id;
    return job_changed;
}

void WorkDispatchState::signalNewJob(bool clean_jobs)
{
    if (clean_jobs)
    {
        clean_job_pending_ = true;
    }
    new_job_pending_ = true;
}

bool WorkDispatchState::takeNewJob()
{
    new_job_pending_ = false;
    const bool clean_job = clean_job_pending_;
    clean_job_pending_ = false;
    return clean_job;
}

} // namespace PMMining
