// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_tps546_driver.cpp
 * @brief Host-based tests for TPS546 voltage regulator driver behavior
 */

#include "voltage_regulator/tps546/tps546_driver.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "pm_hal/i2c_bus.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;
using test_fixture::hasWrite;
using test_fixture::hasWrite16;
using test_fixture::hasWrite8;
using test_fixture::lastWrite;

namespace
{

BoardConfig::VRConfig makeConfig(const char *bus_id = "i2c0", gpio_num_t enable_pin = 7)
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = "tps546d24a";
    cfg.name = "vr0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x24;
    cfg.enable_pin = enable_pin;
    cfg.min_voltage = 900;
    cfg.max_voltage = 1400;
    cfg.current_limit = 30000;
    cfg.default_voltage = 1200;
    return cfg;
}

/// A 12 V USB-PD board: makeConfig() plus an input over-voltage limit.
BoardConfig::VRConfig makeConfigWithInputLimit()
{
    BoardConfig::VRConfig cfg = makeConfig();
    cfg.vin_ov_fault_limit_voltage = 13000U;
    return cfg;
}

bool hasFault(uint16_t faults, PMVoltageRegulator::VRFault fault)
{
    return (faults & static_cast<uint16_t>(fault)) != 0U;
}

/// True when a one-byte-command read of @p reg is in the history.
bool hasRead(const PMHAL::I2CBus *bus, uint8_t reg)
{
    for (const auto &op : bus->writeReadHistory())
    {
        if (!op.write_data.empty() && (op.write_data[0] == reg))
        {
            return true;
        }
    }
    return false;
}

// Last IC_DEVICE_ID byte is the only wire-level difference between the parts.
static constexpr uint8_t K_DEVICE_ID_TAIL_D24A = 0x41U;
static constexpr uint8_t K_DEVICE_ID_TAIL_D24S = 0x62U;

void queueInitSuccess(PMHAL::I2CBus *bus, uint8_t vout_mode = 0x17,
                      uint8_t device_id_tail = K_DEVICE_ID_TAIL_D24A)
{
    // validateDeviceId -> single block frame [count][payload...]
    bus->queueWriteReadResult({6, 0x54, 0x49, 0x54, 0x6D, 0x24, device_id_tail});
    // read VOUT_MODE
    bus->queueWriteReadResult({vout_mode});
    // startup STATUS_CML
    bus->queueWriteReadResult({0x00U});
}

// Telemetry is refreshed as one batch in this register order. Tests must queue
// responses to match, and the STATUS_WORD read closes every batch.
void queueTelemetryBatch(PMHAL::I2CBus *bus, uint16_t status_word = 0x0000U)
{
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN            12.000 V
    bus->queueWriteReadResult({0x80U, 0x02U}); // READ_VOUT            1.250 V
    bus->queueWriteReadResult({0x32U, 0xF0U}); // READ_IOUT           12.500 A
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE_1  25.0 C
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(status_word & 0xFFU), static_cast<uint8_t>(status_word >> 8)});
}

/// Registers read by one refresh: four telemetry values plus STATUS_WORD.
constexpr size_t K_TELEMETRY_BATCH_READS = 5U;

uint16_t expectedLinear11For30A()
{
    // 30 A encoded with floatToLinear11 implementation:
    // 30 * 2^5 = 960, exponent = -5, mantissa = 960 -> 0xDBC0
    return 0xDBC0U;
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMVoltageRegulator::TPS546Driver driver(makeConfig("missing-bus", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(voltage_step_is_one_vout_command_code)
{
    TestEnv env;
    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.getVoltageStepUv(), 1953U); // 2^-9 V, the voltage autotune's step
}

TEST(initialize_success_configures_gpio_and_registers)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x24U);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().configs[0].pin_bit_mask, (1ULL << 7));
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].first, 7);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].second, 0U);

    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 2U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[0], 15U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[1], 1U);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 3U);
    ASSERT_EQ(writes[0].data.size(), 2U);
    ASSERT_EQ(writes[0].data[0], PMVoltageRegulator::TPS546Reg::OPERATION);
    ASSERT_EQ(writes[0].data[1], 0x00U);
    ASSERT_EQ(writes[1].data.size(), 2U);
    ASSERT_EQ(writes[1].data[0], PMVoltageRegulator::TPS546Reg::ON_OFF_CONFIG);
    ASSERT_EQ(writes[1].data[1], 0x1FU);
    ASSERT_EQ(writes[2].data.size(), 1U);
    ASSERT_EQ(writes[2].data[0], PMVoltageRegulator::TPS546Reg::CLEAR_FAULTS);

    // The strapped values are read back for the boot log: a wrong resistor shows there.
    ASSERT_TRUE(hasRead(bus, PMVoltageRegulator::TPS546Reg::FREQUENCY_SWITCH));
    ASSERT_TRUE(hasRead(bus, PMVoltageRegulator::TPS546Reg::VOUT_SCALE_LOOP));
}

// The part ignores an input over-voltage out of the box (VIN_OV_FAULT_RESPONSE 3Ch, 21 V).
TEST(input_over_voltage_limit_and_shutdown_are_programmed_from_the_board)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfigWithInputLimit(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // 13 V = 52 x 0.25 V (exponent -2); shut down at once, retry for as long as it takes.
    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS546Reg::VIN_OV_FAULT_LIMIT, 0xF034U));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS546Reg::VIN_OV_FAULT_RESPONSE, 0xBCU));
    ASSERT_NEAR(driver.getInputOverVoltageLimitV(), 13.0f, 0.001f);
}

TEST(input_over_voltage_protection_is_left_alone_without_a_board_limit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::TPS546Reg::VIN_OV_FAULT_LIMIT));
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::TPS546Reg::VIN_OV_FAULT_RESPONSE));
    ASSERT_TRUE(driver.getInputOverVoltageLimitV() < 0.0f);
}

TEST(initialize_fails_when_the_input_limit_cannot_be_written)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    for (int i = 0; i < 3; i++)
    {
        bus->queueWriteResult(ESP_OK); // OPERATION, ON_OFF_CONFIG, CLEAR_FAULTS
    }
    bus->queueWriteResult(ESP_FAIL); // VIN_OV_FAULT_LIMIT

    PMVoltageRegulator::TPS546Driver driver(makeConfigWithInputLimit(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

// STATUS_CML bit 4 is the memory fault, bit 3 the processor fault (datasheet 7.6.60).
TEST(initialize_fails_on_a_memory_or_processor_fault)
{
    for (const uint8_t status_cml : {static_cast<uint8_t>(0x10U), static_cast<uint8_t>(0x08U)})
    {
        TestEnv env;
        PMHAL::I2CBus *bus = createI2cBus();
        ASSERT_TRUE(bus != nullptr);
        bus->queueWriteReadResult({6, 0x54, 0x49, 0x54, 0x6D, 0x24, K_DEVICE_ID_TAIL_D24A});
        bus->queueWriteReadResult({0x17U});
        bus->queueWriteReadResult({status_cml});

        PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                                PMVoltageRegulator::TPS546Driver::Variant::D24A);
        ASSERT_EQ(driver.initialize(), ESP_FAIL);
    }
}

TEST(initialize_without_enable_pin_uses_pmbus_only_control)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", GPIO_NUM_NC),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 3U);
    ASSERT_EQ(writes[1].data.size(), 2U);
    ASSERT_EQ(writes[1].data[0], PMVoltageRegulator::TPS546Reg::ON_OFF_CONFIG);
    ASSERT_EQ(writes[1].data[1], 0x1BU);
}

TEST(initialize_retries_device_id_then_succeeds)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    // Attempt 1 fails; attempt 2 succeeds.
    bus->queueWriteReadResult({}, ESP_FAIL);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 3U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[0], 15U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[1], 3U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[2], 1U);

    const auto &wr = bus->writeReadHistory();
    ASSERT_TRUE(wr.size() >= 4U);
    ASSERT_EQ(wr[0].write_data.size(), 1U);
    ASSERT_EQ(wr[0].write_data[0], PMVoltageRegulator::TPS546Reg::IC_DEVICE_ID);
    ASSERT_EQ(wr[1].write_data[0], PMVoltageRegulator::TPS546Reg::IC_DEVICE_ID);
}

TEST(initialize_fails_on_device_id_mismatch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({6, 0x54, 0x49, 0x54, 0x6B, 0x24, 0x99});

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_fails_after_repeated_invalid_block_count)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    for (int i = 0; i < 6; i++)
    {
        bus->queueWriteReadResult({0});
    }

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_FAIL);

    // POR delay plus one inter-attempt delay. The outer loop is 2 attempts
    // because PMBusVRDriver already retries each transaction 3x with backoff.
    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 2U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[0], 15U);
    for (size_t i = 1; i < 2; i++)
    {
        ASSERT_EQ(test_stubs::freertos::delayState().delays[i], 3U);
    }
}

TEST(d24s_variant_accepts_its_own_device_id)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17, K_DEVICE_ID_TAIL_D24S);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24S);
    ASSERT_EQ(driver.initialize(), ESP_OK);
}

TEST(variant_rejects_the_other_parts_device_id)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    // A D24S fitted where the board declares a D24A must not be accepted:
    // the shared implementation still checks the variant's own ID.
    queueInitSuccess(bus, 0x17, K_DEVICE_ID_TAIL_D24S);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", 7),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_without_enable_pin_skips_gpio_setup)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig("i2c0", GPIO_NUM_NC),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 0U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);
}

TEST(set_voltage_rejects_out_of_range)
{
    TestEnv env;
    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.setVoltage(800), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setVoltage(1500), ESP_ERR_INVALID_ARG);
}

TEST(set_voltage_writes_expected_pmbus_value)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(driver.getVoltage(), 1200U);

    const auto &write = lastWrite(bus);
    ASSERT_EQ(write.data.size(), 3U);
    ASSERT_EQ(write.data[0], PMVoltageRegulator::TPS546Reg::VOUT_COMMAND);
    ASSERT_EQ(write.data[1], 0x66U);
    ASSERT_EQ(write.data[2], 0x02U);
}

TEST(set_current_limit_writes_linear11_value)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0xFFU}); // PHASE = FFh
    const uint16_t expected = expectedLinear11For30A();
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(expected & 0xFFU), static_cast<uint8_t>((expected >> 8) & 0xFFU)});
    ASSERT_EQ(driver.setCurrentLimit(30000), ESP_OK);

    ASSERT_TRUE(hasWrite16(bus->writeHistory(), PMVoltageRegulator::TPS546Reg::IOUT_OC_FAULT_LIMIT,
                           expected));
}

// Strapped, the warning is 40 A: at or above a board's own fault limit it never warns first.
TEST(over_current_warning_sits_one_step_below_the_fault_limit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0xFFU}); // PHASE = FFh
    const uint16_t fault = expectedLinear11For30A();
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(fault & 0xFFU), static_cast<uint8_t>((fault >> 8) & 0xFFU)});
    ASSERT_EQ(driver.setCurrentLimit(30000), ESP_OK);

    // 28 A = 112 x 0.25 A (exponent -2).
    ASSERT_TRUE(hasWrite16(bus->writeHistory(), PMVoltageRegulator::TPS546Reg::IOUT_OC_WARN_LIMIT,
                           0xF070U));
}

TEST(enable_sets_gpio_and_operation_bit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_TRUE(driver.isEnabled());

    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[1].first, 7);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[1].second, 1U);

    const auto &write = lastWrite(bus);
    ASSERT_EQ(write.data.size(), 2U);
    ASSERT_EQ(write.data[0], PMVoltageRegulator::TPS546Reg::OPERATION);
    ASSERT_EQ(write.data[1], 0x80U);
}

// The BM1373 has only been run with the rail off for at least 2 s between power cycles.
TEST(enable_keeps_the_rail_off_for_two_seconds_after_it_went_off)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    test_stubs::timer::setTimeUs(10000000LL);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK); // off, then a 1 ms settle delay
    auto &delays = test_stubs::freertos::delayState().delays;

    test_stubs::timer::advanceTimeUs(300000LL);
    delays.clear();
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_EQ(delays.size(), 1U);
    ASSERT_EQ(delays[0], pdMS_TO_TICKS(1699U)); // 2000 - 1 - 300

    ASSERT_EQ(driver.disable(), ESP_OK);
    test_stubs::timer::advanceTimeUs(5000000LL);
    delays.clear();
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_TRUE(delays.empty()); // off long enough: no hold
}

TEST(disable_propagates_pmbus_error)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);
    bus->queueWriteResult(ESP_FAIL);

    ASSERT_EQ(driver.disable(), ESP_FAIL);
    ASSERT_FALSE(driver.isEnabled());

    ASSERT_TRUE(!test_stubs::gpio::state().set_levels.empty());
    const auto &last_level = test_stubs::gpio::state().set_levels.back();
    ASSERT_EQ(last_level.first, 7);
    ASSERT_EQ(last_level.second, 0U);
}

TEST(start_sets_defaults_and_marks_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_TRUE(driver.isEnabled());

    // initialize() contributes 15 ms POR delay and 1 ms CML settle delay, enable() the rest
    // of the 2 s minimum off time.
    // start() may add zero or more 5 ms polling delays from waitForPowerGood().
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_TRUE(delays.size() >= 3U);
    ASSERT_EQ(delays[0], 15U);
    ASSERT_EQ(delays[1], 1U);
    ASSERT_EQ(delays[2], pdMS_TO_TICKS(1999U));
    for (size_t i = 3; i < delays.size(); i++)
    {
        ASSERT_EQ(delays[i], 5U);
    }
}

TEST(stop_disables_output_and_clears_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isRunning());
    ASSERT_FALSE(driver.isEnabled());
}

TEST(get_telemetry_decodes_formats)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);

    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);
    ASSERT_NEAR(driver.getOutputVoltage(), 1.25f, 0.001f);
    ASSERT_NEAR(driver.getOutputCurrent(), 12.5f, 0.001f);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);

    // No READ_POUT on this part: power is derived from the same sample.
    ASSERT_NEAR(driver.getOutputPower(), 1.25f * 12.5f, 0.001f);
}

TEST(telemetry_getters_share_one_cached_batch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);
    const size_t reads_before = bus->writeReadHistory().size();

    // Five getters share one batch.
    (void)driver.getInputVoltage();
    (void)driver.getOutputVoltage();
    (void)driver.getOutputCurrent();
    (void)driver.getTemperature();
    (void)driver.getOutputPower();

    const auto &history = bus->writeReadHistory();
    ASSERT_EQ(history.size(), reads_before + K_TELEMETRY_BATCH_READS);
    ASSERT_EQ(history[reads_before].write_data[0], PMVoltageRegulator::TPS546Reg::READ_VIN);
    ASSERT_EQ(history[reads_before + 4U].write_data[0],
              PMVoltageRegulator::TPS546Reg::STATUS_WORD);
}

TEST(telemetry_cache_expires_and_resamples)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);
    const size_t reads_before = bus->writeReadHistory().size();
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before + K_TELEMETRY_BATCH_READS);

    // Inside the cache window: no new traffic.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS546Driver::K_TELEMETRY_CACHE_MS / 2U);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before + K_TELEMETRY_BATCH_READS);

    // Past the window: exactly one more batch.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS546Driver::K_TELEMETRY_CACHE_MS);
    queueTelemetryBatch(bus);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before + (2U * K_TELEMETRY_BATCH_READS));
}

TEST(telemetry_rejects_implausible_readings)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    const uint32_t implausible_before = driver.getBusStats().implausible;

    // 0x2864 is exponent +5, mantissa 100 -> 3200 C, far outside the TJ range.
    bus->queueWriteReadResult({0x18U, 0xF8U});
    bus->queueWriteReadResult({0x80U, 0x02U});
    bus->queueWriteReadResult({0x32U, 0xF0U});
    bus->queueWriteReadResult({0x64U, 0x28U});
    bus->queueWriteReadResult({0x00U, 0x00U});

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS546Driver::K_TELEMETRY_CACHE_MS + 1U);

    // The garbage value is counted and discarded; the last good one survives.
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    ASSERT_EQ(driver.getBusStats().implausible, implausible_before + 1U);
}

// An input over-voltage above 20 V must not be thrown away as implausible.
TEST(input_over_voltage_reading_is_reported)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x54U, 0xF0U}); // READ_VIN 21.0 V (84 x 0.25)
    ASSERT_NEAR(driver.getInputVoltage(), 21.0f, 0.001f);
}

// The current sense reads slightly below zero with the rail off. Rejected, the last load
// current (and the power derived from it) stayed on the screen.
TEST(idle_current_below_zero_reads_as_zero)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    queueTelemetryBatch(bus);
    ASSERT_NEAR(driver.getOutputCurrent(), 12.5f, 0.001f);

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS546Driver::K_TELEMETRY_CACHE_MS + 1U);
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN
    bus->queueWriteReadResult({0x00U, 0x00U}); // READ_VOUT 0 V
    bus->queueWriteReadResult({0xFEU, 0xF7U}); // READ_IOUT -0.5 A (-2 x 0.25)
    ASSERT_NEAR(driver.getOutputCurrent(), 0.0f, 0.001f);
    ASSERT_NEAR(driver.getOutputPower(), 0.0f, 0.001f);
}

// The strapped over-current fault is 52 A: a reading on the way there must get through.
TEST(over_current_reading_is_reported)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN
    bus->queueWriteReadResult({0x80U, 0x02U}); // READ_VOUT
    bus->queueWriteReadResult({0xC8U, 0xF0U}); // READ_IOUT 50.0 A (200 x 0.25)
    ASSERT_NEAR(driver.getOutputCurrent(), 50.0f, 0.001f);
}

TEST(telemetry_returns_negative_on_read_error)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Every register in the batch fails, so the sample is not valid at all.
    for (int i = 0; i < 8; i++)
    {
        bus->queueWriteReadResult({}, ESP_FAIL);
    }
    ASSERT_TRUE(driver.getOutputVoltage() < 0.0f);
    ASSERT_TRUE(driver.getOutputCurrent() < 0.0f);
    ASSERT_TRUE(driver.getTemperature() < 0.0f);
}

TEST(retry_exhaustion_never_writes_clear_faults)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t writes_before = bus->writeHistory().size();
    for (int i = 0; i < 200; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }
    (void)driver.getTemperature();

    // CLEAR_FAULTS clears every bit in every status register, and this driver
    // gates initialization on latched STATUS_CML state. It must never be issued
    // as a side effect of a comms error.
    const auto &writes = bus->writeHistory();
    for (size_t i = writes_before; i < writes.size(); i++)
    {
        ASSERT_TRUE(writes[i].data.empty() ||
                    writes[i].data[0] != PMVoltageRegulator::TPS546Reg::CLEAR_FAULTS);
    }
}

TEST(get_status_maps_fault_summaries_to_fault_flags)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // STATUS_WORD: VOUT(15), IOUT(14), PGOOD(11), TEMP(2), CML(1)
    queueTelemetryBatch(bus, 0xC806U);
    bus->queueWriteReadResult({0xD0}); // STATUS_VOUT: OV + UV
    bus->queueWriteReadResult({0xA0}); // STATUS_IOUT: OC
    bus->queueWriteReadResult({0xC0}); // STATUS_TEMPERATURE: OT

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) !=
                0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_CURRENT)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_TEMP)) != 0U);

    // STATUS_WORD bit 1 (CML) is set here, but the bus is healthy. The bit
    // latches until CLEAR_FAULTS, so honouring it on its own would pin a
    // communication fault on forever after one historical glitch.
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) == 0U);
}

TEST(get_status_does_not_count_a_latched_ov_warning_as_over_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x8800U); // VOUT + PGOOD#
    bus->queueWriteReadResult({0x40}); // STATUS_VOUT: OV warning only

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) !=
                0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE)) == 0U);
}

TEST(get_status_does_not_count_a_latched_uv_warning_as_under_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x8000U); // VOUT summary only
    bus->queueWriteReadResult({0x20}); // STATUS_VOUT: UV warning only

    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) == 0U);
}

TEST(get_status_sets_comm_fault_when_status_word_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    for (int i = 0; i < 8; i++)
    {
        bus->queueWriteReadResult({}, ESP_FAIL);
    }
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) != 0U);
}

// A rail the hash-power gate switched off sits at 0 V. Counting its power-good and
// under-voltage bits left the driver FAULTED, and start() then refused to re-arm it.
TEST(switched_off_rail_is_not_a_fault_and_starts_again)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.stop(), ESP_OK);

    queueTelemetryBatch(bus, 0x8840U);  // VOUT summary + PGOOD# + OFF
    bus->queueWriteReadResult({0x10U}); // STATUS_VOUT: UV fault
    const uint16_t faults = driver.getFaults();
    ASSERT_FALSE(hasFault(faults, PMVoltageRegulator::VRFault::POWER_GOOD_LOST));
    ASSERT_FALSE(hasFault(faults, PMVoltageRegulator::VRFault::UNDER_VOLTAGE));
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);
    ASSERT_EQ(driver.start(), ESP_OK);
}

TEST(rail_that_drops_out_on_its_own_is_power_good_lost)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x0040U); // OFF, though we never switched it off
    ASSERT_TRUE(hasFault(driver.getFaults(), PMVoltageRegulator::VRFault::POWER_GOOD_LOST));
}

TEST(status_recovers_once_the_fault_is_gone)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x0800U); // PGOOD#
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS546Driver::K_TELEMETRY_CACHE_MS + 1U);
    queueTelemetryBatch(bus);
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
}

TEST(input_status_is_decoded_without_faulting_the_rail)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x2000U);  // INPUT summary
    bus->queueWriteReadResult({0xA8U}); // STATUS_INPUT: VIN_OVF + VIN_UVW + LOW_VIN

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE(hasFault(faults, PMVoltageRegulator::VRFault::INPUT_OV));
    ASSERT_TRUE(hasFault(faults, PMVoltageRegulator::VRFault::INPUT_UV_WARN));
    ASSERT_TRUE(hasFault(faults, PMVoltageRegulator::VRFault::INPUT_UV_FAULT));
    // The supply is not the regulator's fault: it must still start() on re-arm.
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
}

TEST(clear_faults_resets_fault_state)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS546Driver driver(makeConfig(),
                                            PMVoltageRegulator::TPS546Driver::Variant::D24A);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // Force faulted state via communication failure in the telemetry batch.
    for (int i = 0; i < 8; i++)
    {
        bus->queueWriteReadResult({}, ESP_FAIL);
    }
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE(driver.isFaulted());

    // clearFaults() invalidates the cache, so queue a clean batch for the
    // resample that isFaulted()/getFaults() will now perform.
    queueTelemetryBatch(bus);
    ASSERT_EQ(driver.clearFaults(), ESP_OK);
    ASSERT_FALSE(driver.isFaulted());
    ASSERT_EQ(driver.getFaults(), 0U);

    // No fault bits in STATUS_WORD: state should remain enabled.
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
}

PM_HOST_TEST_MAIN()
