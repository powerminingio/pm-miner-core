// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_uart_bus.cpp
 * @brief Host-based tests for PMHAL::UartBus
 */

#include "pm_hal/uart_bus.h"
#include "driver/uart.h"
#include "freertos/semphr.h"
#include <cstdint>
#include <cstdio>
#include <vector>
#include "host_test.h"
#include "fakes/uart_fixture.h"

using TestEnv = test_fixture::UartStubEnv;

namespace
{

PMHAL::UartBusConfig makeConfig(uint32_t baud = 115200U)
{
    PMHAL::UartBusConfig cfg = {};
    cfg.tx_pin = 17;
    cfg.rx_pin = 18;
    cfg.baud_rate = baud;
    cfg.port = UART_NUM_1;
    cfg.buffer_size = 256U;
    return cfg;
}

} // namespace

TEST(create_and_get_success)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);
    ASSERT_TRUE(bus->isInitialized());
    ASSERT_TRUE(PMHAL::UartBus::get("uart1") == bus);

    ASSERT_EQ(test_stubs::uart::state().param_configs.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().installed_ports.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().installed_ports[0], UART_NUM_1);
    ASSERT_EQ(test_stubs::uart::state().pin_updates.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().pin_updates[0][0], UART_NUM_1);
    ASSERT_EQ(test_stubs::uart::state().pin_updates[0][1], 17);
    ASSERT_EQ(test_stubs::uart::state().pin_updates[0][2], 18);
    ASSERT_EQ(test_stubs::uart::state().line_inverse_updates.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().line_inverse_updates[0].first, UART_NUM_1);
    ASSERT_EQ(test_stubs::uart::state().line_inverse_updates[0].second, UART_SIGNAL_INV_DISABLE);
}

TEST(create_duplicate_id_returns_existing_instance)
{
    TestEnv env;
    PMHAL::UartBus *first = PMHAL::UartBus::create("uart1", makeConfig(115200U));
    PMHAL::UartBus *second = PMHAL::UartBus::create("uart1", makeConfig(9600U));

    ASSERT_TRUE(first != nullptr);
    ASSERT_TRUE(second != nullptr);
    ASSERT_TRUE(first == second);

    // Only first create() should initialize the hardware.
    ASSERT_EQ(test_stubs::uart::state().param_configs.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().installed_ports.size(), 1U);
}

TEST(create_fails_when_uart_param_config_fails)
{
    TestEnv env;
    test_stubs::uart::queueParamConfigResult(ESP_FAIL);
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus == nullptr);
    ASSERT_TRUE(PMHAL::UartBus::get("uart1") == nullptr);
    ASSERT_EQ(test_stubs::uart::state().installed_ports.size(), 0U);
}

TEST(a_failed_initialize_frees_its_slot)
{
    // BusRegistry: the slot of a bus that did not initialise is free again, so the next create() of
    // any id gets it.
    TestEnv env;
    test_stubs::uart::queueParamConfigResult(ESP_FAIL);
    ASSERT_TRUE(PMHAL::UartBus::create("uart1", makeConfig()) == nullptr);
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart2", makeConfig());
    ASSERT_TRUE(bus != nullptr);
    ASSERT_TRUE(PMHAL::UartBus::get("uart2") == bus);
    ASSERT_TRUE(PMHAL::UartBus::get("uart1") == nullptr);
}

TEST(create_fails_when_every_slot_holds_a_bus_until_destroy_all)
{
    TestEnv env;
    static const char *const kIds[] = {"u0", "u1", "u2", "u3", "u4", "u5", "u6", "u7"};
    const size_t slots = BoardConfig::kHalMaxUartBuses;
    ASSERT_TRUE(slots < (sizeof(kIds) / sizeof(kIds[0])));
    for (size_t i = 0U; i < slots; i++)
    {
        PMHAL::UartBusConfig cfg = makeConfig();
        cfg.port = static_cast<uart_port_t>(i); // one driver per port
        ASSERT_TRUE(PMHAL::UartBus::create(kIds[i], cfg) != nullptr);
    }
    ASSERT_TRUE(PMHAL::UartBus::create(kIds[slots], makeConfig()) == nullptr);
    ASSERT_EQ(test_stubs::uart::state().installed_ports.size(), slots);
    // Existing ids are still found and returned, full or not.
    ASSERT_TRUE(PMHAL::UartBus::create(kIds[0], makeConfig()) == PMHAL::UartBus::get(kIds[0]));

    PMHAL::UartBus::destroyAll();
    ASSERT_TRUE(PMHAL::UartBus::get(kIds[0]) == nullptr);
    ASSERT_TRUE(PMHAL::UartBus::create(kIds[slots], makeConfig()) != nullptr);
}

TEST(get_of_an_unknown_or_null_id_is_null)
{
    TestEnv env;
    ASSERT_TRUE(PMHAL::UartBus::create("uart1", makeConfig()) != nullptr);
    ASSERT_TRUE(PMHAL::UartBus::get("uart9") == nullptr);
    ASSERT_TRUE(PMHAL::UartBus::get(nullptr) == nullptr);
    ASSERT_TRUE(PMHAL::UartBus::create(nullptr, makeConfig()) == nullptr);
}

TEST(create_applies_configured_uart_line_inversion)
{
    TestEnv env;
    PMHAL::UartBusConfig cfg = makeConfig();
    cfg.invert_tx = true;
    cfg.invert_rx = true;

    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", cfg);
    ASSERT_TRUE(bus != nullptr);
    ASSERT_EQ(test_stubs::uart::state().line_inverse_updates.size(), 1U);
    ASSERT_EQ(
        test_stubs::uart::state().line_inverse_updates[0].second,
        static_cast<uint32_t>(UART_SIGNAL_TXD_INV | UART_SIGNAL_RXD_INV)
    );
}

TEST(create_fails_when_line_inversion_setup_fails)
{
    TestEnv env;
    test_stubs::uart::queueSetLineInverseResult(ESP_FAIL);
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus == nullptr);
    ASSERT_TRUE(PMHAL::UartBus::get("uart1") == nullptr);
    ASSERT_EQ(test_stubs::uart::state().line_inverse_updates.size(), 1U);
}

TEST(api_returns_invalid_state_before_initialize)
{
    TestEnv env;
    PMHAL::UartBus raw("raw", makeConfig());

    const uint8_t one = 0x55;
    uint8_t out = 0U;
    ASSERT_EQ(raw.write(&one, 1U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(raw.read(&out, 1U, 10U), -1);
    ASSERT_EQ(raw.setBaudRate(1'000'000U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(raw.flush(), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(raw.flushInput(), ESP_ERR_INVALID_STATE);
}

TEST(write_validates_args_and_propagates_short_write)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);

    uint8_t data[3] = {0x10, 0x20, 0x30};
    ASSERT_EQ(bus->write(nullptr, 3U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(bus->write(data, 0U), ESP_ERR_INVALID_ARG);

    test_stubs::uart::queueWriteResult(2); // short write
    ASSERT_EQ(bus->write(data, 3U), ESP_FAIL);

    ASSERT_EQ(bus->write(data, 3U), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 2U);
    ASSERT_EQ(test_stubs::uart::state().writes[1].data.size(), 3U);
    ASSERT_EQ(test_stubs::uart::state().writes[1].data[0], 0x10U);
    ASSERT_EQ(test_stubs::uart::state().writes[1].data[1], 0x20U);
    ASSERT_EQ(test_stubs::uart::state().writes[1].data[2], 0x30U);
}

TEST(write_returns_timeout_when_mutex_take_fails)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);

    uint8_t data[1] = {0xAB};
    test_stubs::semaphore::queueTakeResult(pdFALSE);
    ASSERT_EQ(bus->write(data, 1U, 5), ESP_ERR_TIMEOUT);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 0U);
}

TEST(read_returns_stubbed_data_and_tracks_timeout)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);

    test_stubs::uart::queueReadResult(3, {0xAA, 0xBB, 0xCC});
    uint8_t rx[4] = {};
    ASSERT_EQ(bus->read(rx, sizeof(rx), 25U), 3);
    ASSERT_EQ(rx[0], 0xAAU);
    ASSERT_EQ(rx[1], 0xBBU);
    ASSERT_EQ(rx[2], 0xCCU);
    ASSERT_EQ(test_stubs::uart::state().read_requests.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().read_requests[0].timeout_ticks, pdMS_TO_TICKS(25U));

    ASSERT_EQ(bus->read(nullptr, 1U, 25U), -1);
    ASSERT_EQ(bus->read(rx, 0U, 25U), -1);
}

TEST(read_returns_error_when_mutex_take_fails)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);

    uint8_t rx[2] = {};
    test_stubs::semaphore::queueTakeResult(pdFALSE);
    ASSERT_EQ(bus->read(rx, sizeof(rx), 20U), -1);
    ASSERT_EQ(test_stubs::uart::state().read_requests.size(), 0U);
}

TEST(set_baud_rate_updates_state_only_on_success)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig(115200U));
    ASSERT_TRUE(bus != nullptr);
    ASSERT_EQ(bus->getBaudRate(), 115200U);

    test_stubs::uart::queueSetBaudResult(ESP_FAIL);
    ASSERT_EQ(bus->setBaudRate(1'000'000U), ESP_FAIL);
    ASSERT_EQ(bus->getBaudRate(), 115200U);

    ASSERT_EQ(bus->setBaudRate(1'000'000U), ESP_OK);
    ASSERT_EQ(bus->getBaudRate(), 1'000'000U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates.size(), 2U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates[0].second, 1'000'000U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates[1].second, 1'000'000U);
}

TEST(flush_calls_driver_and_destroy_all_releases_ports)
{
    TestEnv env;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", makeConfig());
    ASSERT_TRUE(bus != nullptr);

    ASSERT_EQ(bus->flush(), ESP_OK);
    ASSERT_EQ(bus->flushInput(), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().flushes.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().flush_inputs.size(), 1U);

    PMHAL::UartBus::destroyAll();
    ASSERT_TRUE(PMHAL::UartBus::get("uart1") == nullptr);
    ASSERT_EQ(test_stubs::uart::state().deleted_ports.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().deleted_ports[0], UART_NUM_1);
}

PM_HOST_TEST_MAIN()
