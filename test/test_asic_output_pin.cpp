// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_output_pin.cpp
 * @brief Host tests for PMAsic::AsicOutputPin (configure once, drive every time)
 *
 * A reset pin is configured once: gpio_config() on every initialize() would run on every hash-rail
 * re-arm, and ESP-IDF 6.1 logs that as a conflict. All drivers use this helper.
 */

#include "asic_output_pin.h"
#include "driver/gpio.h"
#include "host_test.h"

using PMAsic::AsicOutputPin;

TEST(the_pin_is_configured_once_and_driven_every_time)
{
    test_stubs::gpio::reset();
    AsicOutputPin pin;
    ASSERT_EQ(pin.configureAndSet(7, 1U), ESP_OK);
    ASSERT_EQ(pin.configureAndSet(7, 1U), ESP_OK);
    ASSERT_EQ(pin.configureAndSet(7, 0U), ESP_OK);

    const auto &state = test_stubs::gpio::state();
    ASSERT_EQ(state.configs.size(), 1U);
    ASSERT_TRUE(state.configs[0].pin_bit_mask == (1ULL << 7U));
    ASSERT_TRUE(state.configs[0].mode == GPIO_MODE_OUTPUT);
    ASSERT_TRUE(state.configs[0].pull_up_en == GPIO_PULLUP_DISABLE);
    ASSERT_TRUE(state.configs[0].pull_down_en == GPIO_PULLDOWN_DISABLE);
    ASSERT_EQ(state.set_levels.size(), 3U);
    ASSERT_EQ(state.set_levels[2].first, 7);
    ASSERT_EQ(state.set_levels[2].second, 0U);
}

TEST(an_unconnected_pin_is_left_alone)
{
    test_stubs::gpio::reset();
    AsicOutputPin pin;
    ASSERT_EQ(pin.configureAndSet(GPIO_NUM_NC, 1U), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 0U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);
}

TEST(a_failed_configure_is_retried_and_drives_nothing)
{
    test_stubs::gpio::reset();
    test_stubs::gpio::state().config_results.push_back(ESP_FAIL);
    AsicOutputPin pin;
    ASSERT_EQ(pin.configureAndSet(4, 1U), ESP_FAIL);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);
    ASSERT_EQ(pin.configureAndSet(4, 1U), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
}

PM_HOST_TEST_MAIN()
