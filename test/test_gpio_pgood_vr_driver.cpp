// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_gpio_pgood_vr_driver.cpp
 * @brief Host-based tests for GPIO power-good VR driver
 */

#include "voltage_regulator/gpio_pgood/gpio_pgood_vr_driver.h"
#include "driver/gpio.h"
#include "freertos/task.h"
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/stub_env.h"

using TestEnv = test_fixture::StubEnv;

namespace
{

BoardConfig::VRConfig makeConfig()
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = "gpio_pgood";
    cfg.name = "vr0";
    cfg.enable_pin = 10;
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;
    cfg.stabilization_delay_ms = 10;
    return cfg;
}

} // namespace

TEST(initialize_requires_both_gpio_pins)
{
    TestEnv env;
    BoardConfig::VRConfig cfg = makeConfig();
    cfg.power_good_pin = GPIO_NUM_NC;

    PMVoltageRegulator::GpioPowerGoodVRDriver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_sets_enable_low_and_supports_no_voltage_control)
{
    TestEnv env;
    PMVoltageRegulator::GpioPowerGoodVRDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_FALSE(driver.supportsVoltageControl());
    // An enable-pin-only rail cannot set a voltage but IS a real power gate.
    // The two predicates are independent, and here they invert.
    ASSERT_TRUE(driver.supportsOutputGating());
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].first, 10);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].second, 0U);
}

TEST(start_enables_and_waits_for_power_good)
{
    TestEnv env;
    PMVoltageRegulator::GpioPowerGoodVRDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(1);

    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isEnabled());
    ASSERT_TRUE(driver.isRunning());
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);

    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_TRUE(delays.size() >= 3U);
    ASSERT_EQ(delays[0], 10U);
    ASSERT_EQ(delays[1], 5U);
    ASSERT_EQ(delays[2], 5U);
}

TEST(wait_for_power_good_times_out_and_sets_fault)
{
    TestEnv env;
    PMVoltageRegulator::GpioPowerGoodVRDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(0);

    ASSERT_EQ(driver.waitForPowerGood(10U), ESP_ERR_TIMEOUT);
    ASSERT_TRUE(driver.isFaulted());
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_EQ(driver.getFaults(),
              static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST));
}

TEST(active_low_power_good_is_supported)
{
    TestEnv env;
    BoardConfig::VRConfig cfg = makeConfig();
    cfg.power_good_active_high = false;

    PMVoltageRegulator::GpioPowerGoodVRDriver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(0);
    ASSERT_EQ(driver.waitForPowerGood(0U), ESP_OK);
}

TEST(stop_disables_output)
{
    TestEnv env;
    PMVoltageRegulator::GpioPowerGoodVRDriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    test_stubs::gpio::queueGetLevelResult(1);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isEnabled());
    ASSERT_FALSE(driver.isRunning());

    ASSERT_TRUE(test_stubs::gpio::state().set_levels.size() >= 3U);
    const auto &last_level = test_stubs::gpio::state().set_levels.back();
    ASSERT_EQ(last_level.first, 10);
    ASSERT_EQ(last_level.second, 0U);
}

PM_HOST_TEST_MAIN()
