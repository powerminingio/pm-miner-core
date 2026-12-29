// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_voltage_resolver.cpp
 * @brief Host-based tests for ASIC core voltage resolution
 *
 * The BM13xx drivers have no on-die voltage register and inherit the IAsicDriver default
 * of -1.0f, so on those boards the only real measurement of the core rail is the voltage
 * regulator's own ADC. These tests pin the fallback rules that let both kinds of board
 * present an ASIC voltage through the same API, make sure a board that does have on-die
 * telemetry keeps its per-chip resolution, and -- unlike the temperature resolver -- that
 * the fallback itself is validated so no sentinel or unscaled rail reaches the JSON.
 */

#include "gateway/asic_voltage_resolver.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include "host_test.h"
#include "fakes/fake_asic_driver.h"

// ============================================================================
// Mock ASIC Drivers
// ============================================================================

// FakeAsicDriver does not override getChipVoltage(): it reproduces the real BM13xx
// path through the IAsicDriver default of -1.0f rather than a stand-in.
using MockAsicDriver = PMTestFakes::FakeAsicDriver;

// A driver with on-die voltage telemetry (the A3197's PVT).
class MockVoltageAsicDriver : public MockAsicDriver
{
  public:
    float chip_voltages[8] = {-1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f};

    float getChipVoltage(uint8_t idx) const override
    {
        return (idx < chip_count) ? chip_voltages[idx] : -1.0f;
    }
};

static constexpr float EPSILON_V = 0.0001f;

// ============================================================================
// On-die telemetry present: the driver wins, the rail is ignored
// ============================================================================

TEST(on_die_reading_wins_over_vr_fallback)
{
    MockVoltageAsicDriver asic;
    asic.chip_voltages[0] = 0.412f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.412f, EPSILON_V);
}

TEST(per_chip_resolution_is_preserved)
{
    MockVoltageAsicDriver asic;
    asic.chip_count = 4;
    asic.chip_voltages[0] = 0.400f;
    asic.chip_voltages[1] = 0.412f;
    asic.chip_voltages[2] = 0.395f;
    asic.chip_voltages[3] = 0.408f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.400f, EPSILON_V);
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 1, 0.930f), 0.412f, EPSILON_V);
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 2, 0.930f), 0.395f, EPSILON_V);
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 3, 0.930f), 0.408f, EPSILON_V);
}

// ============================================================================
// On-die reading rejected: fall back to the rail
// ============================================================================

// The deliberate counterpart to the temperature resolver, which accepts 0 as a real
// cold-start reading. A 0 V core rail means the chip is not powered, so it is not a
// measurement to display beside a 0.930 V target.
TEST(zero_is_not_a_valid_on_die_reading)
{
    MockVoltageAsicDriver asic;
    asic.chip_voltages[0] = 0.0f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.930f, EPSILON_V);
}

TEST(negative_one_sentinel_falls_back_to_vr)
{
    MockVoltageAsicDriver asic;
    asic.chip_voltages[0] = -1.0f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.930f, EPSILON_V);
}

TEST(nan_on_die_reading_falls_back_to_vr)
{
    MockVoltageAsicDriver asic;
    asic.chip_voltages[0] = NAN;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.930f, EPSILON_V);
}

TEST(out_of_range_chip_index_falls_back_to_vr)
{
    MockVoltageAsicDriver asic;
    asic.chip_count = 2;
    asic.chip_voltages[0] = 0.412f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 7, 0.930f), 0.930f, EPSILON_V);
}

// A corrupt PMBus word can decode inside the SiC450's own 0..48 V acceptance window.
TEST(implausibly_high_on_die_reading_falls_back_to_vr)
{
    MockVoltageAsicDriver asic;
    asic.chip_voltages[0] = 48.0f;
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.930f), 0.930f, EPSILON_V);
}

// ============================================================================
// No on-die register at all: the Bitcube BM1373 case this change exists for
// ============================================================================

TEST(driver_without_voltage_support_uses_vr_measurement)
{
    MockAsicDriver asic; // no getChipVoltage() override -> real IAsicDriver default
    ASSERT_NEAR(asic.getChipVoltage(0), -1.0f, EPSILON_V);
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.936f), 0.936f, EPSILON_V);
}

// ============================================================================
// Fallback validation: what the temperature resolver deliberately does not do
// ============================================================================

TEST(negative_vr_fallback_yields_nan)
{
    MockAsicDriver asic;
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(&asic, 0, -1.0f)));
}

TEST(zero_vr_fallback_yields_nan)
{
    MockAsicDriver asic;
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(&asic, 0, 0.0f)));
}

TEST(nan_vr_fallback_yields_nan)
{
    MockAsicDriver asic;
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(&asic, 0, NAN)));
}

TEST(implausibly_high_vr_fallback_yields_nan)
{
    MockAsicDriver asic;
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(&asic, 0, 48.0f)));
}

// Pins that the caller owes the railVoltsToPerAsicVolts() divide: a 3.6 V rail across 12 series
// chips is 0.3 V per ASIC, and the undivided figure must not slip through.
TEST(undivided_series_rail_is_rejected_but_per_asic_value_is_accepted)
{
    MockAsicDriver asic;
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(&asic, 0, 3.6f)));
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(&asic, 0, 0.3f), 0.3f, EPSILON_V);
}

// ============================================================================
// Null driver
// ============================================================================

TEST(null_driver_yields_the_vr_value)
{
    ASSERT_NEAR(PMGateway::resolveAsicVoltageV(nullptr, 0, 0.936f), 0.936f, EPSILON_V);
}

TEST(null_driver_and_no_vr_reading_yields_nan)
{
    ASSERT_TRUE(std::isnan(PMGateway::resolveAsicVoltageV(nullptr, 0, NAN)));
}

// ============================================================================
// The plausibility predicate itself
// ============================================================================

TEST(plausibility_bounds)
{
    ASSERT_TRUE(PMGateway::isPlausibleAsicVoltageV(0.0001f));
    ASSERT_TRUE(PMGateway::isPlausibleAsicVoltageV(0.930f));
    ASSERT_TRUE(PMGateway::isPlausibleAsicVoltageV(PMGateway::kAsicVoltageMaxPlausibleV));

    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(0.0f));
    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(-0.0f));
    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(-1.0f));
    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(NAN));
    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(INFINITY));
    ASSERT_FALSE(PMGateway::isPlausibleAsicVoltageV(PMGateway::kAsicVoltageMaxPlausibleV + 0.1f));
}

PM_HOST_TEST_MAIN()
