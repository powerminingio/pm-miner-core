// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_i2c_register_device.cpp
 * @brief Host tests for PMHAL::I2cRegisterDevice
 */

#include "pm_hal/i2c_register_device.h"
#include "pm_hal/i2c_bus.h"
#include <cstdint>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;

namespace
{
constexpr const char *kTag = "TEST";
} // namespace

TEST(attach_rejects_a_null_bus_id_without_touching_the_bus)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach(nullptr, 0x48U, kTag), ESP_ERR_INVALID_ARG);
    ASSERT_FALSE(device.isAttached());
    ASSERT_TRUE(bus->addDeviceHistory().empty());
}

TEST(attach_rejects_reserved_addresses_and_accepts_the_edges)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice low;
    ASSERT_EQ(low.attach("i2c0", 0x07U, kTag), ESP_ERR_INVALID_ARG);
    PMHAL::I2cRegisterDevice high;
    ASSERT_EQ(high.attach("i2c0", 0x78U, kTag), ESP_ERR_INVALID_ARG);
    ASSERT_TRUE(bus->addDeviceHistory().empty());

    PMHAL::I2cRegisterDevice low_edge;
    ASSERT_EQ(low_edge.attach("i2c0", 0x08U, kTag), ESP_OK);
    PMHAL::I2cRegisterDevice high_edge;
    ASSERT_EQ(high_edge.attach("i2c0", 0x77U, kTag), ESP_OK);
    ASSERT_EQ(bus->addDeviceHistory().size(), 2U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x08U);
    ASSERT_EQ(bus->addDeviceHistory()[1], 0x77U);
}

TEST(attach_reports_an_unknown_bus)
{
    TestEnv env;
    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("missing", 0x48U, kTag), ESP_ERR_NOT_FOUND);
    ASSERT_FALSE(device.isAttached());
}

TEST(attach_passes_an_add_device_failure_through)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueAddDeviceResult(ESP_ERR_TIMEOUT);

    {
        PMHAL::I2cRegisterDevice device;
        ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_ERR_TIMEOUT);
        ASSERT_FALSE(device.isAttached());
    }
    ASSERT_TRUE(bus->removeDeviceHistory().empty());
}

TEST(register_calls_need_an_attached_device)
{
    TestEnv env;
    PMHAL::I2cRegisterDevice device;
    uint8_t byte = 0xAAU;
    uint16_t word = 0xAAAAU;
    ASSERT_EQ(device.read8(0x01U, &byte), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(device.write8(0x01U, 0x02U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(device.read16BE(0x01U, &word), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(device.write16BE(0x01U, 0x0203U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(byte, 0xAAU);
    ASSERT_EQ(word, 0xAAAAU);
}

TEST(reads_reject_a_null_destination_without_a_transfer)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_OK);
    ASSERT_EQ(device.read8(0x01U, nullptr), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(device.read16BE(0x01U, nullptr), ESP_ERR_INVALID_ARG);
    ASSERT_TRUE(bus->writeReadHistory().empty());
}

TEST(read8_is_a_pointer_write_and_one_byte_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("i2c0", 0x4CU, kTag), ESP_OK);
    bus->queueWriteReadResult({0x5DU});
    uint8_t value = 0U;
    ASSERT_EQ(device.read8(0xFEU, &value), ESP_OK);
    ASSERT_EQ(value, 0x5DU);

    const auto &op = bus->writeReadHistory().back();
    ASSERT_EQ(op.write_data.size(), 1U);
    ASSERT_EQ(op.write_data[0], 0xFEU);
    ASSERT_EQ(op.read_size, 1U);
    ASSERT_EQ(op.timeout_ms, 1000);
}

TEST(read16be_assembles_the_high_byte_first)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_OK);
    bus->queueWriteReadResult({0x19U, 0x10U});
    uint16_t value = 0U;
    ASSERT_EQ(device.read16BE(0x00U, &value), ESP_OK);
    ASSERT_EQ(value, 0x1910U);
    ASSERT_EQ(bus->writeReadHistory().back().read_size, 2U);
}

TEST(read_failures_leave_the_destination_untouched)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_OK);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    uint8_t byte = 0xAAU;
    ASSERT_EQ(device.read8(0x01U, &byte), ESP_ERR_TIMEOUT);
    ASSERT_EQ(byte, 0xAAU);

    bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    uint16_t word = 0xAAAAU;
    ASSERT_EQ(device.read16BE(0x01U, &word), ESP_ERR_INVALID_RESPONSE);
    ASSERT_EQ(word, 0xAAAAU);
}

TEST(writes_are_single_transfers_with_the_value_high_byte_first)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMHAL::I2cRegisterDevice device;
    ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_OK);
    ASSERT_EQ(device.write8(0x4CU, 0x2EU), ESP_OK);
    ASSERT_EQ(device.write16BE(0x01U, 0x1234U), ESP_OK);
    bus->queueWriteResult(ESP_ERR_TIMEOUT);
    ASSERT_EQ(device.write8(0x4CU, 0x00U), ESP_ERR_TIMEOUT);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 3U);
    ASSERT_EQ(writes[0].data.size(), 2U);
    ASSERT_EQ(writes[0].data[0], 0x4CU);
    ASSERT_EQ(writes[0].data[1], 0x2EU);
    ASSERT_EQ(writes[1].data.size(), 3U);
    ASSERT_EQ(writes[1].data[0], 0x01U);
    ASSERT_EQ(writes[1].data[1], 0x12U);
    ASSERT_EQ(writes[1].data[2], 0x34U);
    ASSERT_EQ(writes[0].timeout_ms, 1000);
}

TEST(detach_removes_the_device_once_and_the_destructor_detaches)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    {
        PMHAL::I2cRegisterDevice device;
        ASSERT_EQ(device.attach("i2c0", 0x48U, kTag), ESP_OK);
        ASSERT_TRUE(device.isAttached());
        device.detach();
        ASSERT_FALSE(device.isAttached());
        device.detach();
        ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);
        uint8_t value = 0U;
        ASSERT_EQ(device.read8(0x00U, &value), ESP_ERR_INVALID_STATE);
    }
    ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);

    {
        PMHAL::I2cRegisterDevice device;
        ASSERT_EQ(device.attach("i2c0", 0x49U, kTag), ESP_OK);
    }
    ASSERT_EQ(bus->removeDeviceHistory().size(), 2U);
}

PM_HOST_TEST_MAIN()
