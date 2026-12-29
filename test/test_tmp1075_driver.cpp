// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_tmp1075_driver.cpp
 * @brief Host-based tests for TMP1075 temperature sensor driver behavior
 */

#include "thermal/tmp1075/tmp1075_driver.h"
#include "pm_hal/i2c_bus.h"
#include <cstdint>
#include <cmath>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;
using test_fixture::lastWrite;

namespace
{

BoardConfig::TempSensorConfig makeConfig(const char *bus_id = "i2c0")
{
    BoardConfig::TempSensorConfig cfg = {};
    cfg.platform = "tmp1075";
    cfg.name = "tmp0";
    cfg.zone = "asic";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x48;
    cfg.update_interval = 500;
    return cfg;
}

BoardConfig::TempSensorConfig makeConfigWithAddress(uint8_t address, const char *bus_id = "i2c0")
{
    BoardConfig::TempSensorConfig cfg = makeConfig(bus_id);
    cfg.i2c_address = address;
    return cfg;
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMThermal::TMP1075Driver driver(makeConfig("missing"));
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(initialize_fails_when_bus_id_null)
{
    TestEnv env;
    BoardConfig::TempSensorConfig cfg = makeConfig();
    cfg.i2c_bus = nullptr;
    PMThermal::TMP1075Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_when_address_out_of_range)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver low_addr(makeConfigWithAddress(0x07U));
    ASSERT_EQ(low_addr.initialize(), ESP_ERR_INVALID_ARG);

    PMThermal::TMP1075Driver high_addr(makeConfigWithAddress(0x78U));
    ASSERT_EQ(high_addr.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_when_add_device_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueAddDeviceResult(ESP_ERR_TIMEOUT);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_config_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteResult(ESP_ERR_INVALID_RESPONSE);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_RESPONSE);
}

TEST(initialize_writes_default_config)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_TRUE(driver.getName() != nullptr);
    ASSERT_TRUE(driver.getName()[0] != '\0');

    const auto &last = lastWrite(bus);
    ASSERT_EQ(last.data.size(), 3U);
    ASSERT_EQ(last.data[0], PMThermal::TMP1075Reg::CONFIG);
    ASSERT_EQ(last.data[1], 0x00U);
    ASSERT_EQ(last.data[2], 0x00U);
}

TEST(read_temperature_decodes_positive_and_negative)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // start() performs one priming temperature read
    bus->queueWriteReadResult({0x19U, 0x10U}); // +25.0625 C
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({0x19U, 0x10U}); // +25.0625 C
    ASSERT_NEAR(driver.getTemperature(), 25.0625f, 0.001f);

    bus->queueWriteReadResult({0xF6U, 0x00U}); // -10.0 C
    ASSERT_NEAR(driver.getTemperature(), -10.0f, 0.001f);
}

TEST(get_temperature_returns_nan_when_not_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_TRUE(std::isnan(driver.getTemperature()));
    ASSERT_FALSE(driver.isValid());
}

TEST(start_marks_sensor_invalid_when_priming_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_FALSE(driver.isValid());
}

TEST(start_without_initialize_marks_sensor_invalid)
{
    TestEnv env;
    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_FALSE(driver.isValid());
}

TEST(get_temperature_read_failure_marks_sensor_invalid)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U, 0x00U}); // start() priming read
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_TRUE(std::isnan(driver.getTemperature()));
    ASSERT_FALSE(driver.isValid());
}

TEST(stop_clears_running_and_valid_state)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U, 0x00U}); // priming read for start
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({0x50U, 0x00U}); // 80.0 C
    (void)driver.getTemperature();
    ASSERT_TRUE(driver.isValid());

    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isRunning());
    ASSERT_FALSE(driver.isValid());
    ASSERT_TRUE(std::isnan(driver.getTemperature()));
}

// The bus traffic below is pinned so the shared register-device helper can be shown to change
// nothing.

TEST(initialize_accepts_the_address_range_edges)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver low_edge(makeConfigWithAddress(0x08U));
    ASSERT_EQ(low_edge.initialize(), ESP_OK);
    PMThermal::TMP1075Driver high_edge(makeConfigWithAddress(0x77U));
    ASSERT_EQ(high_edge.initialize(), ESP_OK);

    ASSERT_EQ(bus->addDeviceHistory().size(), 2U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x08U);
    ASSERT_EQ(bus->addDeviceHistory()[1], 0x77U);
}

TEST(initialize_rejections_never_touch_the_bus)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    {
        PMThermal::TMP1075Driver bad_address(makeConfigWithAddress(0x78U));
        ASSERT_EQ(bad_address.initialize(), ESP_ERR_INVALID_ARG);
        PMThermal::TMP1075Driver missing_bus(makeConfig("missing"));
        ASSERT_EQ(missing_bus.initialize(), ESP_ERR_NOT_FOUND);
    }

    ASSERT_TRUE(bus->addDeviceHistory().empty());
    ASSERT_TRUE(bus->writeHistory().empty());
    ASSERT_TRUE(bus->removeDeviceHistory().empty());
}

TEST(initialize_writes_the_config_register_as_one_three_byte_transfer)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x48U);
    ASSERT_EQ(bus->writeHistory().size(), 1U);
    ASSERT_TRUE(bus->writeReadHistory().empty());
    ASSERT_TRUE(bus->readHistory().empty());
    const auto &write = bus->writeHistory()[0];
    ASSERT_TRUE(write.dev_handle != nullptr);
    ASSERT_EQ(write.timeout_ms, 1000);
}

TEST(temperature_read_is_one_register_pointer_write_and_two_byte_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x7FU, 0xF0U}); // priming read: +127.9375 C
    ASSERT_EQ(driver.start(), ESP_OK);
    bus->queueWriteReadResult({0x80U, 0x00U}); // -128.0 C
    ASSERT_NEAR(driver.getTemperature(), -128.0f, 0.001f);

    const auto &reads = bus->writeReadHistory();
    ASSERT_EQ(reads.size(), 2U);
    for (const auto &read : reads)
    {
        ASSERT_EQ(read.write_data.size(), 1U);
        ASSERT_EQ(read.write_data[0], PMThermal::TMP1075Reg::TEMPERATURE);
        ASSERT_EQ(read.read_size, 2U);
        ASSERT_EQ(read.timeout_ms, 1000);
        ASSERT_TRUE(read.dev_handle == bus->writeHistory()[0].dev_handle);
    }
    ASSERT_TRUE(bus->readHistory().empty());
}

TEST(short_read_decodes_the_zero_filled_low_byte)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U, 0x00U});
    ASSERT_EQ(driver.start(), ESP_OK);
    bus->queueWriteReadResult({0x20U}); // only the MSB arrives; the stub zero-fills
    ASSERT_NEAR(driver.getTemperature(), 32.0f, 0.001f);
    ASSERT_TRUE(driver.isValid());
}

TEST(destructor_removes_the_attached_device_once)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    i2c_master_dev_handle_t handle = nullptr;
    {
        PMThermal::TMP1075Driver driver(makeConfig());
        ASSERT_EQ(driver.initialize(), ESP_OK);
        handle = bus->writeHistory()[0].dev_handle;
        ASSERT_TRUE(bus->removeDeviceHistory().empty());
    }

    ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);
    ASSERT_TRUE(bus->removeDeviceHistory()[0] == handle);
}

TEST(destructor_removes_the_device_when_the_config_write_failed)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    {
        bus->queueWriteResult(ESP_ERR_TIMEOUT);
        PMThermal::TMP1075Driver driver(makeConfig());
        ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
    }

    ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);
}

TEST(destructor_removes_nothing_when_no_device_was_added)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    {
        PMThermal::TMP1075Driver never_initialized(makeConfig());
        bus->queueAddDeviceResult(ESP_ERR_TIMEOUT);
        PMThermal::TMP1075Driver add_failed(makeConfig());
        ASSERT_EQ(add_failed.initialize(), ESP_ERR_TIMEOUT);
    }

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_TRUE(bus->removeDeviceHistory().empty());
}

TEST(stop_and_restart_issue_no_bus_traffic_beyond_the_priming_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::TMP1075Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(bus->writeHistory().size(), 1U);      // the config write only
    ASSERT_EQ(bus->writeReadHistory().size(), 2U);  // one priming read per start()
    ASSERT_TRUE(bus->removeDeviceHistory().empty());
}

PM_HOST_TEST_MAIN()
