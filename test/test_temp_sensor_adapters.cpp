// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_temp_sensor_adapters.cpp
 * @brief Host-based tests for VRTempAdapter and AsicTempAdapter
 *
 * Verifies that adapter classes correctly filter error sentinel values
 * returned by ASIC and VR drivers, preventing bogus temperatures from
 * reaching the ThermalController or HTTP API.
 */

#include "temp_sensor_adapters.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include "host_test.h"
#include "fakes/fake_asic_driver.h"
#include "fakes/fake_voltage_regulator.h"

using MockAsicDriver = PMTestFakes::FakeAsicDriver;

// ============================================================================
// Mock Voltage Regulator Driver
// ============================================================================

/// The shared fake, reading the error sentinel until a test sets a temperature.
class MockVRDriver : public PMTestFakes::FakeVoltageRegulator
{
  public:
    MockVRDriver()
    {
        temperature_c = -1.0f;
        status = PMVoltageRegulator::VRStatus::ENABLED;
    }
};

// ============================================================================
// VRTempAdapter Tests
// ============================================================================

TEST(vr_adapter_returns_nan_when_vr_null)
{
    PMMain::VRTempAdapter adapter("vr_null", nullptr);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
    ASSERT_FALSE(adapter.isValid());
}

TEST(vr_adapter_returns_nan_when_vr_not_running)
{
    MockVRDriver vr;
    vr.running = false;
    vr.temperature_c = 50.0f;
    PMMain::VRTempAdapter adapter("vr_stopped", &vr);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
    ASSERT_FALSE(adapter.isValid());
}

TEST(vr_adapter_returns_nan_for_negative_error_sentinel)
{
    MockVRDriver vr;
    vr.temperature_c = -1.0f; // error sentinel from DumbVR / failed reads
    PMMain::VRTempAdapter adapter("vr_neg", &vr);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));

    // isValid() reports whether the regulator is up, not whether the last
    // reading was good; ThermalController::monitorCycle filters NaN itself.
    ASSERT_TRUE(adapter.isValid());
}

TEST(vr_adapter_isvalid_checks_running_not_temp)
{
    MockVRDriver vr;
    vr.temperature_c = 45.0f;
    PMMain::VRTempAdapter adapter("vr_cheap", &vr);

    // isValid() must not perform a full READ_TEMPERATURE purely to test validity: that doubles the
    // thermal loop's I2C traffic every cycle.
    const uint32_t reads_before = vr.temperature_reads;
    ASSERT_TRUE(adapter.isValid());
    ASSERT_TRUE(vr.temperature_reads == reads_before);

    vr.running = false;
    ASSERT_FALSE(adapter.isValid());
    ASSERT_TRUE(vr.temperature_reads == reads_before);
}

TEST(vr_adapter_returns_valid_positive_temperature)
{
    MockVRDriver vr;
    vr.temperature_c = 45.5f;
    PMMain::VRTempAdapter adapter("vr_ok", &vr);
    ASSERT_NEAR(adapter.getTemperature(), 45.5f, 0.01f);
    ASSERT_TRUE(adapter.isValid());
}

TEST(vr_adapter_returns_zero_temperature)
{
    MockVRDriver vr;
    vr.temperature_c = 0.0f;
    PMMain::VRTempAdapter adapter("vr_zero", &vr);
    ASSERT_NEAR(adapter.getTemperature(), 0.0f, 0.01f);
    ASSERT_TRUE(adapter.isValid());
}

TEST(vr_adapter_component_api_defaults)
{
    MockVRDriver vr;
    vr.running = true;
    vr.temperature_c = 40.0f;
    PMMain::VRTempAdapter adapter("vr_api", &vr);

    ASSERT_TRUE(std::strcmp(adapter.getName(), "vr_api") == 0);
    ASSERT_TRUE(adapter.initialize() == ESP_OK);
    ASSERT_TRUE(adapter.start() == ESP_OK);
    ASSERT_TRUE(adapter.stop() == ESP_OK);
    ASSERT_TRUE(adapter.isRunning());
}

// The name copy lives once, in PassiveTempSensorAdapter.
TEST(adapter_names_are_copied_truncated_and_null_safe)
{
    PMMain::VRTempAdapter unnamed(nullptr, nullptr);
    ASSERT_STREQ(unnamed.getName(), "");

    char long_name[64] = {};
    for (size_t i = 0U; i < (sizeof(long_name) - 1U); i++)
    {
        long_name[i] = 'a';
    }
    PMMain::AsicTempAdapter adapter(long_name, nullptr);
    ASSERT_EQ(std::strlen(adapter.getName()), PMMain::AsicTempAdapter::NAME_CAPACITY - 1U);
    long_name[0] = 'b'; // a copy, not the caller's buffer
    ASSERT_TRUE(adapter.getName()[0] == 'a');

    // Seen through either interface, it is the same name.
    const PMThermal::ITemperatureSensor &sensor = adapter;
    const PMCore::IComponent &component = adapter;
    ASSERT_TRUE(sensor.getName() == component.getName());
}

// ============================================================================
// AsicTempAdapter Tests
// ============================================================================

TEST(asic_adapter_returns_nan_when_asic_null)
{
    PMMain::AsicTempAdapter adapter("asic_null", nullptr);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
    ASSERT_FALSE(adapter.isValid());
}

TEST(asic_adapter_returns_nan_when_uninitialized)
{
    MockAsicDriver asic;
    asic.status = PMAsic::AsicStatus::UNINITIALIZED;
    PMMain::AsicTempAdapter adapter("asic_uninit", &asic);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
}

TEST(asic_adapter_returns_nan_when_chip_count_zero)
{
    MockAsicDriver asic;
    asic.chip_count = 0;
    PMMain::AsicTempAdapter adapter("asic_no_chips", &asic);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
}

TEST(asic_adapter_filters_negative_one_error_sentinel)
{
    // BM1370 stub returns -1.0f — must NOT be treated as valid
    MockAsicDriver asic;
    asic.chip_count = 4;
    asic.chip_temps[0] = -1.0f;
    asic.chip_temps[1] = -1.0f;
    asic.chip_temps[2] = -1.0f;
    asic.chip_temps[3] = -1.0f;
    PMMain::AsicTempAdapter adapter("asic_stub", &asic);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
}

TEST(asic_adapter_filters_any_negative_temperature)
{
    MockAsicDriver asic;
    asic.chip_count = 1;
    asic.chip_temps[0] = -0.5f;
    PMMain::AsicTempAdapter adapter("asic_neg_half", &asic);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
}

TEST(asic_adapter_returns_valid_positive_temperature)
{
    MockAsicDriver asic;
    asic.chip_count = 1;
    asic.chip_temps[0] = 65.0f;
    PMMain::AsicTempAdapter adapter("asic_ok", &asic);
    ASSERT_NEAR(adapter.getTemperature(), 65.0f, 0.01f);
}

TEST(asic_adapter_returns_zero_temperature)
{
    MockAsicDriver asic;
    asic.chip_count = 1;
    asic.chip_temps[0] = 0.0f;
    PMMain::AsicTempAdapter adapter("asic_zero", &asic);
    ASSERT_NEAR(adapter.getTemperature(), 0.0f, 0.01f);
}

TEST(asic_adapter_returns_max_across_chips)
{
    MockAsicDriver asic;
    asic.chip_count = 4;
    asic.chip_temps[0] = 55.0f;
    asic.chip_temps[1] = 72.0f;
    asic.chip_temps[2] = 68.0f;
    asic.chip_temps[3] = 60.0f;
    PMMain::AsicTempAdapter adapter("asic_max", &asic);
    ASSERT_NEAR(adapter.getTemperature(), 72.0f, 0.01f);
}

TEST(asic_adapter_skips_error_chips_in_max)
{
    // Mix of valid and error-sentinel chips
    MockAsicDriver asic;
    asic.chip_count = 4;
    asic.chip_temps[0] = -1.0f; // error
    asic.chip_temps[1] = 55.0f; // valid
    asic.chip_temps[2] = -1.0f; // error
    asic.chip_temps[3] = 70.0f; // valid — max
    PMMain::AsicTempAdapter adapter("asic_mixed", &asic);
    ASSERT_NEAR(adapter.getTemperature(), 70.0f, 0.01f);
}

TEST(asic_adapter_all_error_returns_nan)
{
    // Every chip returns error sentinel
    MockAsicDriver asic;
    asic.chip_count = 2;
    asic.chip_temps[0] = -1.0f;
    asic.chip_temps[1] = -100.0f;
    PMMain::AsicTempAdapter adapter("asic_all_err", &asic);
    ASSERT_TRUE(std::isnan(adapter.getTemperature()));
}

TEST(asic_adapter_isvalid_checks_status_not_temp)
{
    // isValid() should check ASIC status, not perform temperature reads
    MockAsicDriver asic;
    asic.status = PMAsic::AsicStatus::MINING;
    asic.chip_temps[0] = -1.0f; // would fail a temp read
    PMMain::AsicTempAdapter adapter("asic_valid_mining", &asic);
    ASSERT_TRUE(adapter.isValid()); // status is MINING, not ERROR/UNINIT
}

TEST(asic_adapter_isvalid_false_for_error_status)
{
    MockAsicDriver asic;
    asic.status = PMAsic::AsicStatus::ERROR;
    PMMain::AsicTempAdapter adapter("asic_error", &asic);
    ASSERT_FALSE(adapter.isValid());
}

TEST(asic_adapter_component_api_defaults)
{
    MockAsicDriver asic;
    asic.running = false;
    PMMain::AsicTempAdapter adapter("asic_api", &asic);

    ASSERT_TRUE(std::strcmp(adapter.getName(), "asic_api") == 0);
    ASSERT_TRUE(adapter.initialize() == ESP_OK);
    ASSERT_TRUE(adapter.start() == ESP_OK);
    ASSERT_TRUE(adapter.stop() == ESP_OK);
    ASSERT_FALSE(adapter.isRunning());
    asic.running = true;
    ASSERT_TRUE(adapter.isRunning());
}

// ============================================================================

PM_HOST_TEST_MAIN()
