// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_recent_work_ring.cpp
 * @brief Host tests for RecentWorkRing
 *
 * Pins how a result finds the work it was hashed on: newest first, by job id and
 * extranonce2, or by job id alone with the driver's dispatch header; 32 slots; a
 * monotonic dispatch sequence that survives a clear.
 */

#include "mining/recent_work_ring.h"

#include <cstdint>
#include <cstring>
#include "host_test.h"

using PMAsic::MiningResult;
using PMAsic::MiningWork;
using PMMining::RecentWorkRing;

namespace
{

MiningWork work(uint32_t job_id, uint8_t en2, uint32_t ntime)
{
    MiningWork w = {};
    w.job_id = job_id;
    w.extranonce2[0] = en2;
    w.extranonce2_len = 4U;
    w.ntime = ntime;
    return w;
}

MiningResult result(uint32_t job_id, uint8_t en2)
{
    MiningResult r = {};
    r.job_id = job_id;
    r.extranonce2[0] = en2;
    r.extranonce2_len = 4U;
    return r;
}

} // namespace

TEST(matches_job_and_extranonce2_with_its_dispatch_sequence)
{
    RecentWorkRing ring = {};
    ring.recordDispatchLocked(work(1U, 0xA1U, 100U));
    ring.recordDispatchLocked(work(1U, 0xA2U, 200U));
    ring.recordDispatchLocked(work(2U, 0xA1U, 300U));

    MiningWork out = {};
    uint32_t seq = 0U;
    ASSERT_TRUE(ring.findRecentWorkLocked(result(1U, 0xA2U), &out, &seq));
    ASSERT_EQ(out.ntime, 200U);
    ASSERT_EQ(seq, 2U);
    ASSERT_TRUE(ring.findRecentWorkLocked(result(2U, 0xA1U), &out, &seq));
    ASSERT_EQ(seq, 3U);
    // Unknown job, or the right job with another extranonce2: no match.
    ASSERT_TRUE(!ring.findRecentWorkLocked(result(9U, 0xA1U), &out, &seq));
    ASSERT_TRUE(!ring.findRecentWorkLocked(result(2U, 0xA2U), &out, &seq));
    MiningResult other_len = result(1U, 0xA1U);
    other_len.extranonce2_len = 3U;
    ASSERT_TRUE(!ring.findRecentWorkLocked(other_len, &out, &seq));
}

TEST(newest_dispatch_wins)
{
    RecentWorkRing ring = {};
    ring.recordDispatchLocked(work(5U, 0x10U, 1U));
    ring.recordDispatchLocked(work(5U, 0x10U, 2U));
    MiningWork out = {};
    uint32_t seq = 0U;
    ASSERT_TRUE(ring.findRecentWorkLocked(result(5U, 0x10U), &out, &seq));
    ASSERT_EQ(out.ntime, 2U);
    ASSERT_EQ(seq, 2U);
}

TEST(keeps_the_last_32_dispatches)
{
    RecentWorkRing ring = {};
    for (uint32_t job = 1U; job <= 33U; job++)
    {
        ring.recordDispatchLocked(work(job, 0x01U, job));
    }
    MiningWork out = {};
    uint32_t seq = 0U;
    ASSERT_EQ(RecentWorkRing::kRecentWorksSize, 32U);
    ASSERT_TRUE(!ring.findRecentWorkLocked(result(1U, 0x01U), &out, &seq));
    ASSERT_TRUE(ring.findRecentWorkLocked(result(2U, 0x01U), &out, &seq));
    ASSERT_EQ(seq, 2U);
    ASSERT_TRUE(ring.findRecentWorkLocked(result(33U, 0x01U), &out, &seq));
    ASSERT_EQ(seq, 33U);
}

TEST(dispatch_header_results_match_on_job_id_and_take_the_header)
{
    RecentWorkRing ring = {};
    ring.recordDispatchLocked(work(7U, 0xEEU, 111U));

    MiningResult r = {};
    r.job_id = 7U;
    r.dispatch_header_valid = true;
    r.extranonce2_len = 2U; // the driver's own encoding: not compared
    r.extranonce2[0] = 0x55U;
    r.extranonce2[1] = 0x66U;
    std::memcpy(r.job_id_str, "abc", 4U);
    r.dispatch_header80[0] = 0x04U; // version LE
    r.dispatch_header80[68] = 0x78U; // ntime LE
    r.dispatch_header80[69] = 0x56U;
    r.dispatch_header80[72] = 0x11U; // nbits LE
    r.dispatch_header80[4] = 0x99U; // prevhash[0]
    r.dispatch_header80[36] = 0x77U; // merkle_root[0]

    MiningWork out = {};
    uint32_t seq = 0U;
    ASSERT_TRUE(ring.findRecentWorkLocked(r, &out, &seq));
    ASSERT_EQ(seq, 1U);
    ASSERT_EQ(out.version, 4U);
    ASSERT_EQ(out.ntime, 0x5678U);
    ASSERT_EQ(out.nbits, 0x11U);
    ASSERT_EQ(out.prevhash[0], 0x99U);
    ASSERT_EQ(out.merkle_root[0], 0x77U);
    ASSERT_EQ(out.extranonce2_len, 2U);
    ASSERT_EQ(out.extranonce2[1], 0x66U);
    ASSERT_EQ(out.extranonce2[2], 0U);
    ASSERT_TRUE(std::strcmp(out.job_id_str, "abc") == 0);

    // An oversized extranonce2 from the driver is refused.
    r.extranonce2_len = 33U;
    ASSERT_TRUE(!ring.findRecentWorkLocked(r, &out, &seq));
}

TEST(clear_forgets_works_but_the_sequence_keeps_counting)
{
    RecentWorkRing ring = {};
    ring.recordDispatchLocked(work(1U, 0x01U, 1U));
    ring.recordDispatchLocked(work(2U, 0x01U, 2U));
    ring.clearLocked();
    MiningWork out = {};
    uint32_t seq = 0U;
    ASSERT_TRUE(!ring.findRecentWorkLocked(result(2U, 0x01U), &out, &seq));

    ring.recordDispatchLocked(work(2U, 0x01U, 3U));
    ASSERT_TRUE(ring.findRecentWorkLocked(result(2U, 0x01U), &out, &seq));
    // Never reused: duplicate detection keys on it.
    ASSERT_EQ(seq, 3U);
}

PM_HOST_TEST_MAIN()
