// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_mdns_probe_tiebreak.cpp
 * @brief Truth table for the vendored mDNS probe tie-break fix (RFC 6762 sections 8.1, 8.2)
 *
 * A newcomer whose address compares higher must not keep a name another host already owns, or both
 * answer for <name>.local.
 */

#include "host_test.h"
#include "mdns_probe_tiebreak.h"

static constexpr int WE_WIN = -1;
static constexpr int THEY_WIN = 1;

TEST(probing_host_that_hears_an_answer_loses_whatever_the_address)
{
    ASSERT_EQ(resolve_probe_tiebreak(WE_WIN, true, false), THEY_WIN);
    ASSERT_EQ(resolve_probe_tiebreak(THEY_WIN, true, false), THEY_WIN);
}

TEST(established_owner_defends_against_a_probe_whatever_the_address)
{
    ASSERT_EQ(resolve_probe_tiebreak(THEY_WIN, false, true), WE_WIN);
    ASSERT_EQ(resolve_probe_tiebreak(WE_WIN, false, true), WE_WIN);
}

TEST(simultaneous_probes_keep_the_address_tiebreak)
{
    ASSERT_EQ(resolve_probe_tiebreak(WE_WIN, true, true), WE_WIN);
    ASSERT_EQ(resolve_probe_tiebreak(THEY_WIN, true, true), THEY_WIN);
}

TEST(two_established_hosts_keep_the_comparison)
{
    ASSERT_EQ(resolve_probe_tiebreak(WE_WIN, false, false), WE_WIN);
    ASSERT_EQ(resolve_probe_tiebreak(THEY_WIN, false, false), THEY_WIN);
}

TEST(no_collision_passes_through)
{
    ASSERT_EQ(resolve_probe_tiebreak(0, true, false), 0);
    ASSERT_EQ(resolve_probe_tiebreak(0, false, true), 0);
}

PM_HOST_TEST_MAIN()
