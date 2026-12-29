// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_work_dispatch_state.cpp
 * @brief Host tests for WorkDispatchState
 *
 * Pins the dispatch bookkeeping: adopting work (the resume and new-job paths mark it usable,
 * a rotation keeps the flag), the reset after a connectivity loss or a re-init, the resume
 * copy that never hands out a stub, the version-mask rule (every chip on a change, the
 * periodic refresh on the first dispatch and every 30 s), the flush-on-job-change rule and
 * the new-job / clean-jobs signal.
 */

#include "mining/work_dispatch_state.h"

#include <cstdint>
#include <cstring>
#include "host_test.h"

using PMMining::VersionMaskPush;
using PMMining::WorkDispatchState;

namespace
{

PMAsic::MiningWork workFor(uint32_t job_id, uint32_t version_mask)
{
    PMAsic::MiningWork work = {};
    work.midstate[5] = 0xA5U;
    work.job_id = job_id;
    work.version_mask = version_mask;
    return work;
}

} // namespace

TEST(starts_with_no_work)
{
    const WorkDispatchState state;
    ASSERT_TRUE(!state.hasWork());
    ASSERT_EQ(state.lastWorkMs(), 0U);
    ASSERT_EQ(state.versionMask(), 0U);
    ASSERT_TRUE(!state.newJobPending());
    ASSERT_EQ(WorkDispatchState::kVersionMaskRefreshMs, 30000U);
}

TEST(a_zeroed_midstate_is_a_stub)
{
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(WorkDispatchState::isStub(work));
    work.midstate[31] = 1U;
    ASSERT_TRUE(!WorkDispatchState::isStub(work));
}

TEST(adopting_marks_usable_only_when_asked_and_restarts_the_clock)
{
    WorkDispatchState state;
    PMAsic::MiningWork resume = {};
    state.adoptLocked(workFor(7U, 0U), false, 1000U); // a rotation
    ASSERT_TRUE(!state.hasWork());
    ASSERT_EQ(state.lastWorkMs(), 1000U);
    ASSERT_TRUE(!state.copyResumeWorkLocked(&resume));

    state.adoptLocked(workFor(8U, 0U), true, 2000U); // a new job
    ASSERT_TRUE(state.hasWork());
    ASSERT_EQ(state.lastWorkMs(), 2000U);
    ASSERT_TRUE(state.copyResumeWorkLocked(&resume));
    ASSERT_EQ(resume.job_id, 8U);

    state.adoptLocked(workFor(9U, 0U), false, 3000U); // rotation keeps the flag
    ASSERT_TRUE(state.hasWork());
    ASSERT_TRUE(state.copyResumeWorkLocked(&resume));
    ASSERT_EQ(resume.job_id, 9U);
}

TEST(a_stub_is_never_handed_out_for_a_resume)
{
    WorkDispatchState state;
    PMAsic::MiningWork stub = {};
    stub.job_id = 4U;
    state.adoptLocked(stub, true, 100U);
    PMAsic::MiningWork resume = {};
    resume.job_id = 99U;
    ASSERT_TRUE(!state.copyResumeWorkLocked(&resume));
    ASSERT_EQ(resume.job_id, 99U);
}

TEST(reset_drops_the_work_the_clock_the_job_and_the_flags)
{
    WorkDispatchState state;
    state.adoptLocked(workFor(8U, 0x1FFFE000U), true, 2000U);
    (void)state.planVersionMaskPush(0x1FFFE000U, 2000U);
    (void)state.noteDispatchedJob(8U);
    state.signalNewJob(true);
    state.resetLocked();
    ASSERT_TRUE(!state.hasWork());
    ASSERT_EQ(state.lastWorkMs(), 0U);
    ASSERT_EQ(state.versionMask(), 0U);
    ASSERT_TRUE(!state.newJobPending());
    ASSERT_TRUE(!state.takeNewJob()); // the clean flag went too
    // The same job after a reset counts as a change (the chips get flushed).
    ASSERT_TRUE(state.noteDispatchedJob(8U));
    PMAsic::MiningWork resume = {};
    ASSERT_TRUE(!state.copyResumeWorkLocked(&resume));
}

TEST(the_version_mask_goes_out_on_a_change_and_is_refreshed_every_30_s)
{
    WorkDispatchState state;
    // First dispatch: nothing written yet, so the refresh is due even for mask 0.
    VersionMaskPush push = state.planVersionMaskPush(0U, 1000U);
    ASSERT_TRUE(!push.changed);
    ASSERT_TRUE(push.refresh_due);
    state.noteVersionMaskPushed(1000U);

    push = state.planVersionMaskPush(0x1FFFE000U, 2000U);
    ASSERT_TRUE(push.changed);
    ASSERT_TRUE(!push.refresh_due);
    ASSERT_EQ(state.versionMask(), 0x1FFFE000U);
    state.noteVersionMaskPushed(2000U);

    push = state.planVersionMaskPush(0x1FFFE000U, 31999U);
    ASSERT_TRUE(!push.changed);
    ASSERT_TRUE(!push.refresh_due);
    push = state.planVersionMaskPush(0x1FFFE000U, 32000U);
    ASSERT_TRUE(push.refresh_due);

    // No chip took the refresh: the clock is not restarted, so it stays due.
    push = state.planVersionMaskPush(0x1FFFE000U, 33000U);
    ASSERT_TRUE(push.refresh_due);
}

TEST(the_dispatched_mask_becomes_current)
{
    WorkDispatchState state;
    state.setVersionMaskLocked(0x00FF0000U);
    state.noteVersionMaskPushed(1000U);
    (void)state.planVersionMaskPush(0x00FF0000U, 1500U);
    ASSERT_EQ(state.versionMask(), 0x00FF0000U);
    (void)state.planVersionMaskPush(0U, 1600U);
    ASSERT_EQ(state.versionMask(), 0U);
}

TEST(only_a_new_job_id_flushes)
{
    WorkDispatchState state;
    ASSERT_TRUE(state.noteDispatchedJob(5U));
    ASSERT_TRUE(!state.noteDispatchedJob(5U)); // a nonce rotation of the same job
    ASSERT_TRUE(state.noteDispatchedJob(6U));
}

TEST(the_new_job_signal_carries_clean_jobs_once)
{
    WorkDispatchState state;
    state.signalNewJob(false);
    ASSERT_TRUE(state.newJobPending());
    ASSERT_TRUE(!state.takeNewJob());
    ASSERT_TRUE(!state.newJobPending());

    state.signalNewJob(true);
    state.signalNewJob(false); // a later plain job keeps the pending clean
    ASSERT_TRUE(state.takeNewJob());
    ASSERT_TRUE(!state.newJobPending());
    ASSERT_TRUE(!state.takeNewJob());
}

PM_HOST_TEST_MAIN()
