// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_emc2302_driver.cpp
 * @brief Host-based tests for EMC2302 fan driver behavior
 */

#include "thermal/emc2302/emc2302_driver.h"
#include "pm_hal/i2c_bus.h"
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;
using test_fixture::lastWrite;

namespace
{

BoardConfig::FanConfig makeConfig(const char *bus_id = "i2c0", uint8_t channel = 0)
{
    BoardConfig::FanConfig cfg = {};
    cfg.platform = "emc2302";
    cfg.name = "fan0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x2FU;
    cfg.pwm_channel = channel;
    cfg.default_speed = 50U;
    cfg.min_speed = 20U;
    cfg.max_speed = 100U;
    cfg.pwm_pin = GPIO_NUM_NC;
    cfg.tach_pin = GPIO_NUM_NC;
    cfg.tach_pin_2 = GPIO_NUM_NC;
    return cfg;
}

BoardConfig::FanConfig makeConfigWithAddress(uint8_t address, const char *bus_id = "i2c0")
{
    BoardConfig::FanConfig cfg = makeConfig(bus_id);
    cfg.i2c_address = address;
    return cfg;
}

void queueInitSuccess(PMHAL::I2CBus *bus)
{
    bus->queueWriteReadResult({PMThermal::EMC2302ID::PRODUCT_ID});
    bus->queueWriteReadResult({PMThermal::EMC2302ID::MANUFACTURER_ID});
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMThermal::EMC2302FanDriver driver(makeConfig("missing"));
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(initialize_fails_when_bus_id_null)
{
    TestEnv env;
    BoardConfig::FanConfig cfg = makeConfig();
    cfg.i2c_bus = nullptr;
    PMThermal::EMC2302FanDriver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_with_invalid_address)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::EMC2302FanDriver low_addr(makeConfigWithAddress(0x07U));
    ASSERT_EQ(low_addr.initialize(), ESP_ERR_INVALID_ARG);

    PMThermal::EMC2302FanDriver high_addr(makeConfigWithAddress(0x78U));
    ASSERT_EQ(high_addr.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_with_invalid_channel)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::EMC2302FanDriver driver(makeConfig("i2c0", 2U));
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_when_add_device_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueAddDeviceResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_verifies_chip_id)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_TRUE(driver.getName() != nullptr);
    ASSERT_TRUE(driver.getName()[0] != '\0');
    ASSERT_EQ(bus->writeReadHistory().size(), 2U);
}

TEST(initialize_fails_on_product_id_mismatch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({PMThermal::EMC2302ID::MANUFACTURER_ID});

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_RESPONSE);
}

TEST(initialize_fails_when_product_id_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_on_manufacturer_id_mismatch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({PMThermal::EMC2302ID::PRODUCT_ID});
    bus->queueWriteReadResult({0x00U});

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_RESPONSE);
}

TEST(initialize_fails_when_manufacturer_id_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({PMThermal::EMC2302ID::PRODUCT_ID});
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_default_configuration_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_output_config_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_base_freq_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_fan0_config_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_fails_when_fan1_config_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(start_sets_default_speed_and_tracks_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_EQ(driver.getSpeed(), 50U);

    const auto &last = lastWrite(bus);
    ASSERT_EQ(last.data.size(), 2U);
    ASSERT_EQ(last.data[0], 0x30U);
    ASSERT_EQ(last.data[1], 127U);
}

TEST(start_fails_when_default_speed_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.start(), ESP_ERR_TIMEOUT);
    ASSERT_FALSE(driver.isRunning());
}

TEST(stop_sets_full_speed_and_clears_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isRunning());

    const auto &last = lastWrite(bus);
    ASSERT_EQ(last.data.size(), 2U);
    ASSERT_EQ(last.data[0], 0x30U);
    ASSERT_EQ(last.data[1], 0xFFU);
}

TEST(set_speed_honors_requested_percent)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.setSpeed(1U), ESP_OK);
    ASSERT_EQ(driver.getSpeed(), 1U);
    const auto &last = lastWrite(bus);
    ASSERT_EQ(last.data[0], 0x30U);
    ASSERT_EQ(last.data[1], 2U);
}

TEST(set_speed_for_channel1_writes_channel_specific_register)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig("i2c0", 1U));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.setSpeed(25U), ESP_OK);
    const auto &last = lastWrite(bus);
    ASSERT_EQ(last.data[0], 0x40U);
    ASSERT_EQ(last.data[1], 63U);
}

TEST(set_speed_accepts_zero_and_hundred_percent)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.setSpeed(0U), ESP_OK);
    ASSERT_EQ(lastWrite(bus).data[1], 0U);

    ASSERT_EQ(driver.setSpeed(100U), ESP_OK);
    ASSERT_EQ(lastWrite(bus).data[1], 0xFFU);
}

TEST(set_speed_fails_in_invalid_state_and_on_bus_error)
{
    TestEnv env;

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.setSpeed(10U), ESP_ERR_INVALID_STATE);

    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteResult(ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.setSpeed(10U), ESP_ERR_TIMEOUT);
}

TEST(set_speed_rejects_out_of_range)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.setSpeed(101U), ESP_ERR_INVALID_ARG);
}

TEST(get_rpm_decodes_tach_value)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // Raw tach = 0x1F40 -> tach_count=1000 -> rpm=(3932160/1000)*2 = 7864
    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({0x40U});
    ASSERT_EQ(driver.getRPM(), 7864U);
}

TEST(get_rpm_returns_zero_on_invalid_conditions)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.getRPM(), 0U); // not running
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.getRPM(), 0U); // read failure

    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    ASSERT_EQ(driver.getRPM(), 0U); // raw tach zero

    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x01U});
    ASSERT_EQ(driver.getRPM(), 0U); // tach_count == 0 after shift

    bus->queueWriteReadResult({0xFFU});
    bus->queueWriteReadResult({0xA0U});
    ASSERT_EQ(driver.getRPM(), 0U); // rpm below measurable range

    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.getRPM(), 0U); // low-byte read error
}

TEST(get_rpm_clamps_to_uint16_max_for_very_low_tach_count)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x08U}); // tach_count = 1
    ASSERT_EQ(driver.getRPM(), static_cast<uint16_t>(0xFFFFU));
}

TEST(get_status_rejects_null_and_populates_fields)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.getStatus(nullptr), ESP_ERR_INVALID_ARG);

    ASSERT_EQ(driver.setSpeed(0U), ESP_OK);
    PMThermal::FanStatus status = {};
    // getRPM(): high+low, isPresent(): high+low
    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({0x40U});
    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({0x40U});
    ASSERT_EQ(driver.getStatus(&status), ESP_OK);
    ASSERT_EQ(status.speed_percent, 0U);
    ASSERT_EQ(status.rpm, 7864U);
    ASSERT_FALSE(status.stalled);
    ASSERT_TRUE(status.present);
}

TEST(is_present_false_on_open_tach)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    bus->queueWriteReadResult({0xFFU});
    bus->queueWriteReadResult({0xF0U});
    ASSERT_FALSE(driver.isPresent());
}

TEST(is_present_false_when_not_running_or_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_FALSE(driver.isPresent());

    ASSERT_EQ(driver.start(), ESP_OK);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_FALSE(driver.isPresent());
}

TEST(is_stalled_false_when_tach_is_open)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.setSpeed(60U), ESP_OK);

    bus->queueWriteReadResult({0xFFU});
    bus->queueWriteReadResult({0xF0U});
    ASSERT_FALSE(driver.isStalled());
}

TEST(is_stalled_false_when_not_running_or_speed_zero)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_FALSE(driver.isStalled());

    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.setSpeed(0U), ESP_OK);
    ASSERT_FALSE(driver.isStalled());
}

TEST(is_stalled_true_when_drive_fail_bit_is_set)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.setSpeed(60U), ESP_OK);

    // isPresent(): tach good
    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({0x40U});
    // FAN_DRIVE_FAIL_STATUS bit 0 set
    bus->queueWriteReadResult({0x01U});
    ASSERT_TRUE(driver.isStalled());
}

TEST(is_stalled_true_when_rpm_is_below_threshold)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMThermal::EMC2302FanDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.setSpeed(60U), ESP_OK);

    // isPresent(): tach good
    bus->queueWriteReadResult({0x1FU});
    bus->queueWriteReadResult({0x40U});
    // FAN_DRIVE_FAIL_STATUS clear
    bus->queueWriteReadResult({0x00U});
    // getRPM(): tach count near max -> below measurable threshold -> rpm 0
    bus->queueWriteReadResult({0xFFU});
    bus->queueWriteReadResult({0xA0U});
    ASSERT_TRUE(driver.isStalled());
}

PM_HOST_TEST_MAIN()
