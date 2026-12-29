// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sensor_health_policy.cpp
 * @brief Host tests for the per-sensor health state machine
 */

#include "core/sensor_health_policy.h"

#include <cstdio>
#include "host_test.h"

using namespace PMCore;

namespace
{

constexpr uint32_t kT0 = 100U;

void run(SensorHealth &h, uint32_t from, uint32_t to, bool reading, bool offline = false)
{
    for (uint32_t t = from; t <= to; t++)
    {
        updateSensorHealth(&h, reading, offline, t);
    }
}

} // namespace

TEST(starts_in_warmup_and_reads_ok)
{
    SensorHealth h = {};
    run(h, kT0, kT0, false);
    ASSERT_TRUE(h.state == SensorHealthState::WARMUP);
    run(h, kT0 + 1U, kT0 + 1U, true);
    ASSERT_TRUE(h.state == SensorHealthState::OK);
}

TEST(no_reading_ever_fails_after_the_warmup)
{
    SensorHealth h = {};
    run(h, kT0, kT0 + kSensorWarmupS - 1U, false);
    ASSERT_TRUE(h.state == SensorHealthState::WARMUP);
    run(h, kT0 + kSensorWarmupS, kT0 + kSensorWarmupS, false);
    ASSERT_TRUE(h.state == SensorHealthState::FAILED);
}

TEST(a_lost_reading_degrades_then_fails_after_10s)
{
    SensorHealth h = {};
    run(h, kT0, kT0 + 5U, true);
    run(h, kT0 + 6U, kT0 + 6U, false);
    ASSERT_TRUE(h.state == SensorHealthState::DEGRADED);
    run(h, kT0 + 7U, kT0 + 6U + kSensorFailS - 1U, false);
    ASSERT_TRUE(h.state == SensorHealthState::DEGRADED);
    run(h, kT0 + 6U + kSensorFailS, kT0 + 6U + kSensorFailS, false);
    ASSERT_TRUE(h.state == SensorHealthState::FAILED);
}

TEST(a_failed_sensor_recovers_when_read_again)
{
    SensorHealth h = {};
    run(h, kT0, kT0 + kSensorWarmupS, false);
    ASSERT_TRUE(h.state == SensorHealthState::FAILED);
    run(h, kT0 + kSensorWarmupS + 1U, kT0 + kSensorWarmupS + 1U, true);
    ASSERT_TRUE(h.state == SensorHealthState::OK);
}

TEST(a_short_gap_does_not_fail)
{
    SensorHealth h = {};
    run(h, kT0, kT0 + 5U, true);
    run(h, kT0 + 6U, kT0 + 6U + kSensorFailS - 2U, false);
    run(h, kT0 + 6U + kSensorFailS - 1U, kT0 + 6U + kSensorFailS - 1U, true);
    ASSERT_TRUE(h.state == SensorHealthState::OK);
}

TEST(expected_offline_never_fails_and_warms_up_again_after)
{
    SensorHealth h = {};
    run(h, kT0, kT0 + 5U, true);
    run(h, kT0 + 6U, kT0 + 600U, false, true); // gated for ten minutes
    ASSERT_TRUE(h.state == SensorHealthState::OFFLINE);
    // Re-armed: the chip has no reading until mining polls it; that is warm-up,
    // not a failure, for the first minute.
    run(h, kT0 + 601U, kT0 + 601U + kSensorWarmupS - 1U, false);
    ASSERT_TRUE(h.state == SensorHealthState::WARMUP);
    run(h, kT0 + 601U + kSensorWarmupS, kT0 + 601U + kSensorWarmupS, false);
    ASSERT_TRUE(h.state == SensorHealthState::FAILED);
}

PM_HOST_TEST_MAIN()
