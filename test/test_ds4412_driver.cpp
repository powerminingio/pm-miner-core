// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_ds4412_driver.cpp
 * @brief Host-based tests for DS4412 feedback-trim driver behavior
 */

#include "voltage_regulator/ds4412/ds4412_driver.h"
#include "driver/gpio.h"
#include "freertos/task.h"
#include "pm_hal/i2c_bus.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;
using test_fixture::lastWrite;

namespace
{

static constexpr uint8_t K_OUT0_REGISTER = 0xF8U;
static constexpr uint8_t K_OUT1_REGISTER = 0xF9U;

BoardConfig::VRConfig makeConfig(const char *bus_id = "i2c0", gpio_num_t enable_pin = 7)
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = "ds4412";
    cfg.name = "vr0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x48U;
    cfg.enable_pin = enable_pin;
    cfg.min_voltage = 500U;
    cfg.max_voltage = 1500U;
    cfg.current_limit = 0U;
    cfg.default_voltage = 1000U;
    return cfg;
}

BoardConfig::Ds4412Params makeParams()
{
    BoardConfig::Ds4412Params params = {};
    params.instance_name = "vr0";
    params.fs0_resistor_ohms = 4700U;
    params.fs1_resistor_ohms = 4700U;
    params.feedback_upper_resistor_ohms = 1000U;
    params.output_channel = 0U;
    return params;
}

double voltageStepMv()
{
    const double full_scale_current_ua = ((0.607 / 4700.0) * (15.0 / 1.974)) * 1000000.0;
    return (full_scale_current_ua / 15.0) * (1000.0 / 1000.0);
}

uint8_t expectedRegisterForVoltage(uint32_t voltage_mv)
{
    const int32_t delta_mv = static_cast<int32_t>(voltage_mv) - 1000;
    const long steps = std::lround(static_cast<double>(delta_mv) / voltageStepMv());
    if (steps == 0L)
    {
        return 0U;
    }

    uint8_t magnitude = static_cast<uint8_t>((steps > 0L) ? steps : -steps);
    uint8_t value = static_cast<uint8_t>(magnitude & 0x0FU);
    if (steps < 0L)
    {
        value = static_cast<uint8_t>(value | 0x80U);
    }
    return value;
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMVoltageRegulator::DS4412Driver driver(makeConfig("missing"), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(initialize_rejects_wrong_fixed_address)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.i2c_address = 0x49U;
    PMVoltageRegulator::DS4412Driver driver(cfg, makeParams());
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_allows_unused_channel_open_when_out0_selected)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::Ds4412Params params = makeParams();
    params.output_channel = 0U;
    params.fs1_resistor_ohms = 0U;
    PMVoltageRegulator::DS4412Driver driver(makeConfig(), params);
    ASSERT_EQ(driver.initialize(), ESP_OK);
}

TEST(initialize_rejects_open_selected_channel_resistor)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::Ds4412Params params = makeParams();
    params.output_channel = 0U;
    params.fs0_resistor_ohms = 0U;
    PMVoltageRegulator::DS4412Driver driver(makeConfig(), params);
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_writes_zero_current_to_both_outputs)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x48U);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 2U);
    ASSERT_EQ(writes[0].data[0], K_OUT0_REGISTER);
    ASSERT_EQ(writes[0].data[1], 0U);
    ASSERT_EQ(writes[1].data[0], K_OUT1_REGISTER);
    ASSERT_EQ(writes[1].data[1], 0U);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].first, 7);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].second, 0U);
}

TEST(set_voltage_encodes_sink_and_source_steps)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.setVoltage(1131U), ESP_OK);
    ASSERT_EQ(lastWrite(bus).data[0], K_OUT0_REGISTER);
    ASSERT_EQ(lastWrite(bus).data[1], expectedRegisterForVoltage(1131U));

    ASSERT_EQ(driver.setVoltage(869U), ESP_OK);
    ASSERT_EQ(lastWrite(bus).data[0], K_OUT0_REGISTER);
    ASSERT_EQ(lastWrite(bus).data[1], expectedRegisterForVoltage(869U));
}

TEST(set_voltage_rejects_out_of_range_request)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1600U), ESP_ERR_INVALID_ARG);
}

TEST(set_voltage_trim_steps_applies_within_dac_range)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.setVoltageTrimSteps(10), ESP_OK);
    ASSERT_EQ(driver.getVoltageTrimSteps(), 10);
    ASSERT_EQ(lastWrite(bus).data[0], K_OUT0_REGISTER);

    ASSERT_EQ(driver.setVoltageTrimSteps(-15), ESP_OK);
    ASSERT_EQ(driver.getVoltageTrimSteps(), -15);
}

TEST(set_voltage_trim_steps_rejects_beyond_dac_range)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltageTrimSteps(5), ESP_OK);

    const size_t writes_before = bus->writeHistory().size();

    // The DAC has 15 steps per polarity. Clamping these to 15 and reporting
    // ESP_OK made callers persist and display a trim never applied.
    ASSERT_EQ(driver.setVoltageTrimSteps(40), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setVoltageTrimSteps(-40), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(bus->writeHistory().size(), writes_before);
    ASSERT_EQ(driver.getVoltageTrimSteps(), 5);
}

TEST(voltage_trim_steps_range_reports_dac_limits)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    int32_t min_steps = 0;
    int32_t max_steps = 0;
    ASSERT_EQ(driver.getVoltageTrimStepsRange(&min_steps, &max_steps), ESP_OK);
    ASSERT_EQ(min_steps, -15);
    ASSERT_EQ(max_steps, 15);
}

TEST(output_gating_requires_an_enable_pin)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver gated(makeConfig("i2c0", 7), makeParams());
    ASSERT_EQ(gated.initialize(), ESP_OK);
    ASSERT_TRUE(gated.supportsOutputGating());

    // With no enable pin the DAC can only zero its own trim, which leaves the
    // rail energised at its nominal voltage. Callers that need the rail
    // actually de-energised must not treat this as a gate.
    PMVoltageRegulator::DS4412Driver trim_only(makeConfig("i2c0", GPIO_NUM_NC), makeParams());
    ASSERT_EQ(trim_only.initialize(), ESP_OK);
    ASSERT_FALSE(trim_only.supportsOutputGating());
    ASSERT_TRUE(trim_only.supportsVoltageControl());

    ASSERT_EQ(trim_only.setVoltage(1131U), ESP_OK);
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(trim_only.disable(), ESP_OK);
    ASSERT_EQ(bus->writeHistory().size(), writes_before + 1U);
    // It wrote the output register to zero -- a trim reset, not a power cut.
    ASSERT_EQ(lastWrite(bus).data[1], 0U);
}

TEST(start_and_stop_toggle_enable_pin)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::DS4412Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_TRUE(driver.isEnabled());
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);

    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isRunning());
    ASSERT_FALSE(driver.isEnabled());

    ASSERT_TRUE(test_stubs::gpio::state().set_levels.size() >= 3U);
    const auto &last_level = test_stubs::gpio::state().set_levels.back();
    ASSERT_EQ(last_level.first, 7);
    ASSERT_EQ(last_level.second, 0U);
}

PM_HOST_TEST_MAIN()
