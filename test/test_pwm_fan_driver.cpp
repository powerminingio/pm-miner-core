// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pwm_fan_driver.cpp
 * @brief Host tests for GPIO PWM fan tachometer setup and RPM calculation
 */

#include "thermal/pwm_fan/pwm_fan_driver.h"
#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "esp_timer.h"
#include "freertos/timers.h"
#include "pm_hal/gpio_manager.h"
#include <cstdint>
#include <cstdio>
#include "host_test.h"

namespace
{

void resetStubs()
{
    test_stubs::gpio::reset();
    test_stubs::ledc::reset();
    test_stubs::pcnt::reset();
    test_stubs::freertos_timer::reset();
    test_stubs::timer::setTimeUs(0);
}

BoardConfig::FanConfig makeConfig(gpio_num_t pwm_pin, gpio_num_t tach_pin)
{
    BoardConfig::FanConfig cfg = {};
    cfg.platform = "pwm";
    cfg.name = "fan0";
    cfg.pwm_channel = 0U;
    cfg.default_speed = 60U;
    cfg.min_speed = 20U;
    cfg.max_speed = 100U;
    cfg.pwm_pin = pwm_pin;
    cfg.tach_pin = tach_pin;
    cfg.tach_pin_2 = GPIO_NUM_NC;
    return cfg;
}

size_t findCall(test_stubs::pcnt::Call target)
{
    const auto &calls = test_stubs::pcnt::state().calls;
    for (size_t i = 0U; i < calls.size(); ++i)
    {
        if (calls[i] == target)
        {
            return i;
        }
    }
    return calls.size();
}

void releasePins(gpio_num_t pwm_pin, gpio_num_t tach_pin)
{
    (void)PMHAL::GPIOManager::instance().free(pwm_pin);
    (void)PMHAL::GPIOManager::instance().free(tach_pin);
}

} // namespace

TEST(initialize_enables_tach_pullup_and_glitch_filter_before_pcnt)
{
    resetStubs();
    PMThermal::PWMFanDriver driver(makeConfig(38, 39));

    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().set_pull_modes.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_pull_modes[0].first, 39);
    ASSERT_EQ(test_stubs::gpio::state().set_pull_modes[0].second, GPIO_PULLUP_ONLY);
    ASSERT_EQ(test_stubs::pcnt::state().filter_widths_ns.size(), 1U);
    ASSERT_EQ(test_stubs::pcnt::state().filter_widths_ns[0], 10000U);
    ASSERT_TRUE(findCall(test_stubs::pcnt::Call::SET_GLITCH_FILTER) <
                findCall(test_stubs::pcnt::Call::ENABLE));
    releasePins(38, 39);
}

TEST(initialize_propagates_tach_pullup_failure)
{
    resetStubs();
    test_stubs::gpio::queueSetPullModeResult(ESP_FAIL);
    PMThermal::PWMFanDriver driver(makeConfig(40, 41));

    ASSERT_EQ(driver.initialize(), ESP_FAIL);
    ASSERT_EQ(test_stubs::pcnt::state().filter_widths_ns.size(), 0U);
    releasePins(40, 41);
}

TEST(initialize_propagates_glitch_filter_failure)
{
    resetStubs();
    test_stubs::pcnt::state().filter_results.push_back(ESP_FAIL);
    PMThermal::PWMFanDriver driver(makeConfig(42, 43));

    ASSERT_EQ(driver.initialize(), ESP_FAIL);
    ASSERT_EQ(test_stubs::pcnt::state().filter_widths_ns.size(), 1U);
    ASSERT_EQ(findCall(test_stubs::pcnt::Call::ENABLE),
              test_stubs::pcnt::state().calls.size());
    releasePins(42, 43);
}

TEST(measure_rpm_keeps_two_pulse_per_revolution_calculation)
{
    resetStubs();
    PMThermal::PWMFanDriver driver(makeConfig(44, 45));

    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    test_stubs::timer::advanceTimeUs(1000000);
    test_stubs::pcnt::setLastUnitCount(100);
    test_stubs::freertos_timer::triggerLastTimer();

    ASSERT_EQ(driver.getRPM(), 3000U);
    releasePins(44, 45);
}

PM_HOST_TEST_MAIN()
