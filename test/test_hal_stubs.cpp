// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hal_stubs.cpp
 * @brief Pins the ESP-IDF semantics the GPIO, UART and SPI host stubs reproduce
 *
 * A stub looser than ESP-IDF hides firmware argument bugs (an invalid pin, a null buffer,
 * an oversize transfer) that the real driver rejects; these checks keep the stubs strict.
 */

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "host_test.h"

#include <cstdint>
#include <vector>

TEST(gpio_valid_pins_follow_the_esp32s3_map)
{
    ASSERT_TRUE(GPIO_IS_VALID_GPIO(0));
    ASSERT_TRUE(GPIO_IS_VALID_GPIO(21));
    ASSERT_FALSE(GPIO_IS_VALID_GPIO(22));
    ASSERT_FALSE(GPIO_IS_VALID_GPIO(25));
    ASSERT_TRUE(GPIO_IS_VALID_GPIO(26));
    ASSERT_TRUE(GPIO_IS_VALID_GPIO(48));
    ASSERT_FALSE(GPIO_IS_VALID_GPIO(49));
    ASSERT_FALSE(GPIO_IS_VALID_GPIO(GPIO_NUM_NC));
    ASSERT_FALSE(GPIO_IS_VALID_OUTPUT_GPIO(23));
    ASSERT_TRUE(GPIO_IS_VALID_OUTPUT_GPIO(47));
}

TEST(gpio_set_level_rejects_pins_that_cannot_drive)
{
    test_stubs::gpio::reset();
    ASSERT_EQ(gpio_set_level(GPIO_NUM_NC, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(gpio_set_level(24, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_TRUE(test_stubs::gpio::state().set_levels.empty());
    ASSERT_EQ(gpio_set_level(4, 1U), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
}

TEST(gpio_isr_service_flags_are_recorded)
{
    test_stubs::gpio::reset();
    ASSERT_EQ(gpio_install_isr_service(0), ESP_OK);
    ASSERT_EQ(gpio_install_isr_service(0x400), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().isr_service_flags.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().isr_service_flags[0], 0);
    ASSERT_EQ(test_stubs::gpio::state().isr_service_flags[1], 0x400);
}

TEST(uart_read_returns_bytes_copied_not_the_scripted_count)
{
    test_stubs::uart::reset();
    test_stubs::uart::queueReadResult(8, {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U});
    uint8_t buffer[4] = {};
    ASSERT_EQ(uart_read_bytes(UART_NUM_1, buffer, 4U, 0U), 4);
    ASSERT_EQ(buffer[3], 4U);

    // The bytes not asked for stay queued, as in the driver's RX ring buffer.
    ASSERT_EQ(uart_read_bytes(UART_NUM_1, buffer, 4U, 0U), 4);
    ASSERT_EQ(buffer[0], 5U);
    ASSERT_EQ(buffer[3], 8U);

    test_stubs::uart::queueReadResult(6, {9U, 10U});
    ASSERT_EQ(uart_read_bytes(UART_NUM_1, buffer, 4U, 0U), 2);
}

TEST(uart_write_rejects_null_buffer)
{
    test_stubs::uart::reset();
    ASSERT_EQ(uart_write_bytes(UART_NUM_1, nullptr, 4U), -1);
    ASSERT_TRUE(test_stubs::uart::state().writes.empty());
}

TEST(spi_rejects_null_and_oversize_transactions)
{
    spi_stub_reset_queue();
    spi_bus_config_t bus = {};
    bus.max_transfer_sz = 64;
    ASSERT_EQ(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), ESP_OK);
    spi_device_handle_t handle = nullptr;
    ASSERT_EQ(spi_bus_add_device(SPI2_HOST, nullptr, &handle), ESP_OK);

    ASSERT_EQ(spi_device_queue_trans(handle, nullptr, 0), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(spi_device_transmit(handle, nullptr), ESP_ERR_INVALID_ARG);

    spi_transaction_t tx = {};
    tx.length = 64U * 8U;
    ASSERT_EQ(spi_device_queue_trans(handle, &tx, 0), ESP_OK);
    tx.length = (64U * 8U) + 1U;
    ASSERT_EQ(spi_device_transmit(handle, &tx), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(spi_stub_queued_count(), 1U);

    // A bus left at 0 gets the one-descriptor DMA default.
    bus.max_transfer_sz = 0;
    ASSERT_EQ(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), ESP_OK);
    tx.length = 4092U * 8U;
    ASSERT_EQ(spi_device_transmit(handle, &tx), ESP_OK);
}

PM_HOST_TEST_MAIN()
