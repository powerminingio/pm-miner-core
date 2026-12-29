// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_zone_state_filter.cpp
 * @brief Host tests for the thermal zone escalation filter
 *
 * One temperature reading per poll decides a zone's state; these tests check
 * that one hot reading cannot escalate a zone, two in a row can, and cooling
 * is followed at once.
 */

#include "thermal/zone_state_filter.h"

#include <cstdio>
#include "host_test.h"

using namespace PMThermal;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

constexpr uint8_t kNormal = 0U;
constexpr uint8_t kWarning = 1U;
constexpr uint8_t kCritical = 2U;
constexpr uint8_t kShutdown = 3U;

/// Feeds @p candidate as one poll, the way the controller does, and returns the new rank.
uint8_t poll(uint8_t *confirmed, ZoneEscalation *escalation, uint8_t candidate)
{
    *confirmed = confirmZoneRank(*confirmed, candidate, escalation);
    return *confirmed;
}

} // namespace

TEST(single_hot_poll_does_not_escalate)
{
    uint8_t rank = kNormal;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kNormal);
    ASSERT_EQ(poll(&rank, &esc, kNormal), kNormal);
    ASSERT_EQ(esc.count, 0U);
}

TEST(two_hot_polls_escalate)
{
    uint8_t rank = kNormal;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kNormal);
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kShutdown);
    ASSERT_EQ(esc.count, 0U);
}

TEST(escalation_adopts_the_lower_agreed_state)
{
    uint8_t rank = kNormal;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kNormal);
    ASSERT_EQ(poll(&rank, &esc, kWarning), kWarning);
}

TEST(escalation_adopts_the_lower_when_rising)
{
    uint8_t rank = kNormal;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kWarning), kNormal);
    ASSERT_EQ(poll(&rank, &esc, kCritical), kWarning);
    // Still critical: one more poll confirms it from warning.
    ASSERT_EQ(poll(&rank, &esc, kCritical), kWarning);
    ASSERT_EQ(poll(&rank, &esc, kCritical), kCritical);
}

TEST(cooling_is_followed_at_once)
{
    uint8_t rank = kCritical;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kNormal), kNormal);
}

TEST(cool_poll_clears_pending)
{
    uint8_t rank = kWarning;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kWarning);
    ASSERT_EQ(poll(&rank, &esc, kWarning), kWarning);
    ASSERT_EQ(esc.count, 0U);
    // A later lone spike starts counting from scratch.
    ASSERT_EQ(poll(&rank, &esc, kShutdown), kWarning);
    ASSERT_EQ(poll(&rank, &esc, kWarning), kWarning);
}

TEST(same_state_is_kept_without_counting)
{
    uint8_t rank = kWarning;
    ZoneEscalation esc = {};
    ASSERT_EQ(poll(&rank, &esc, kWarning), kWarning);
    ASSERT_EQ(esc.count, 0U);
}

TEST(sustained_hot_stays_escalated)
{
    uint8_t rank = kNormal;
    ZoneEscalation esc = {};
    (void)poll(&rank, &esc, kShutdown);
    (void)poll(&rank, &esc, kShutdown);
    for (int i = 0; i < 10; i++)
    {
        ASSERT_EQ(poll(&rank, &esc, kShutdown), kShutdown);
    }
}

TEST(null_escalation_passes_through)
{
    ASSERT_EQ(confirmZoneRank(kNormal, kShutdown, nullptr), kShutdown);
}

PM_HOST_TEST_MAIN()
