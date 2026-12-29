// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_temperature_resolver.cpp
 * @brief Host-based tests for ASIC die temperature resolution
 *
 * The BM13xx drivers have no on-die temperature sensor and report a negative sentinel.
 * On those boards the ASIC die temperature is measured by an external sensor bound to the
 * "asic" thermal zone. These tests pin the fallback rules that let both kinds of board
 * present an ASIC temperature through the same API, and make sure a board that does have
 * an on-die sensor keeps its per-chip resolution.
 */

#include "gateway/asic_temperature_resolver.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include "host_test.h"
#include "fakes/fake_asic_driver.h"

using MockAsicDriver = PMTestFakes::FakeAsicDriver;

// ============================================================================
// On-die sensor present: the driver wins, the zone is ignored
// ============================================================================

TEST(on_die_reading_wins_over_zone_fallback)
{
    MockAsicDriver asic;
    asic.chip_count = 1;
    asic.chip_temps[0] = 62.5f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 78.0f), 62.5f, 0.001f);
}

// Boards with on-die sensors report a different temperature per chip. The fallback must not flatten
// them to one shared zone value.
TEST(per_chip_resolution_is_preserved)
{
    MockAsicDriver asic;
    asic.chip_count = 4;
    asic.chip_temps[0] = 60.0f;
    asic.chip_temps[1] = 64.0f;
    asic.chip_temps[2] = 71.5f;
    asic.chip_temps[3] = 58.25f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 90.0f), 60.0f, 0.001f);
    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 1, 90.0f), 64.0f, 0.001f);
    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 2, 90.0f), 71.5f, 0.001f);
    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 3, 90.0f), 58.25f, 0.001f);
}

// 0 C is a legitimate reading on a cold start, not an error.
TEST(zero_is_a_valid_on_die_reading)
{
    MockAsicDriver asic;
    asic.chip_temps[0] = 0.0f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 78.0f), 0.0f, 0.001f);
}

// ============================================================================
// No on-die sensor: fall back to the "asic" zone
// ============================================================================

// BM1370 / BM1373 sentinel.
TEST(negative_one_sentinel_falls_back_to_zone)
{
    MockAsicDriver asic;
    asic.chip_temps[0] = -1.0f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 78.0f), 78.0f, 0.001f);
}

// A3197 uses a different sentinel when its PVT read is out of range.
TEST(a3197_absolute_zero_sentinel_falls_back_to_zone)
{
    MockAsicDriver asic;
    asic.chip_temps[0] = -273.0f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 78.0f), 78.0f, 0.001f);
}

TEST(nan_on_die_reading_falls_back_to_zone)
{
    MockAsicDriver asic;
    asic.chip_temps[0] = NAN;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 0, 78.0f), 78.0f, 0.001f);
}

// An index past the chain still resolves to the chain-wide zone value rather than the
// driver sentinel, so a short chain never reports a bogus -1 C.
TEST(out_of_range_chip_index_falls_back_to_zone)
{
    MockAsicDriver asic;
    asic.chip_count = 2;
    asic.chip_temps[0] = 60.0f;

    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(&asic, 7, 78.0f), 78.0f, 0.001f);
}

// ============================================================================
// Nothing to report
// ============================================================================

// External sensor faulted (EMC2101 open diode) and no on-die sensor: callers must see NaN
// so the field is omitted from JSON and the UI renders "--" instead of -1 or 0.
TEST(no_on_die_sensor_and_no_zone_yields_nan)
{
    MockAsicDriver asic;
    asic.chip_temps[0] = -1.0f;

    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicTemperatureC(&asic, 0, NAN)));
}

TEST(null_driver_yields_the_zone_value)
{
    ASSERT_NEAR(PMGateway::resolveAsicTemperatureC(nullptr, 0, 78.0f), 78.0f, 0.001f);
}

TEST(null_driver_and_no_zone_yields_nan)
{
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicTemperatureC(nullptr, 0, NAN)));
}

PM_HOST_TEST_MAIN()
