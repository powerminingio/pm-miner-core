// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sic450_driver.cpp
 * @brief Host-based tests for SiC450 voltage regulator driver behavior
 */

#include "voltage_regulator/sic450/sic450_driver.h"
#include "core/fault_injection.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "pm_hal/i2c_bus.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using test_fixture::createI2cBus;
using test_fixture::lastWrite;
using test_fixture::findWrite;
using test_fixture::hasWrite;

namespace
{

// The shared environment, plus the injected-fault table this suite drives.
class TestEnv : public test_fixture::I2cStubEnv
{
  public:
    TestEnv()
    {
        PMCore::clearInjectedFaults();
    }

    ~TestEnv()
    {
        PMCore::clearInjectedFaults();
    }
};

BoardConfig::VRConfig makeConfig(const char *bus_id = "i2c0", gpio_num_t enable_pin = 7)
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = "sic450";
    cfg.name = "vr0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x10;
    cfg.enable_pin = enable_pin;
    cfg.power_good_pin = GPIO_NUM_NC;
    cfg.power_good_active_high = true;
    cfg.min_voltage = 900;
    cfg.max_voltage = 1400;
    cfg.current_limit = 30000;
    cfg.default_voltage = 1200;
    cfg.default_switching_frequency_khz = 600;
    cfg.max_current = 56000;
    cfg.vin_ov_fault_limit_voltage = 13000;
    return cfg;
}

void queueInitSuccess(PMHAL::I2CBus *bus, uint8_t vout_mode = 0x17U,
                      uint16_t vout_trim_baseline = 0x0000U)
{
    bus->queueWriteReadResult({0x33U});
    bus->queueWriteReadResult({0xD0U});
    bus->queueWriteReadResult({vout_mode});
    bus->queueWriteReadResult({0x08U, 0xE8U});
    bus->queueWriteReadResult({static_cast<uint8_t>(vout_trim_baseline & 0xFFU),
                               static_cast<uint8_t>((vout_trim_baseline >> 8) & 0xFFU)});
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMVoltageRegulator::SiC450Driver driver(makeConfig("missing-bus", 7));
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(device_fact_capabilities_report_the_sic450_quirks)
{
    TestEnv env;
    PMVoltageRegulator::SiC450Driver driver(makeConfig());

    // Input-OV limit is whatever the driver programs from board config.
    ASSERT_NEAR(driver.getInputOverVoltageLimitV(), 13.0f, 0.001f);
    BoardConfig::VRConfig no_limit = makeConfig();
    no_limit.vin_ov_fault_limit_voltage = 0U;
    PMVoltageRegulator::SiC450Driver no_limit_driver(no_limit);
    ASSERT_NEAR(no_limit_driver.getInputOverVoltageLimitV(), -1.0f, 0.001f);

    // ~12 s PMBus drop-out after a VBUS step, covered with 30 s of grace.
    ASSERT_EQ(driver.getSupplyStepBusGraceMs(), 30000U);

    // One VOUT_COMMAND code at the default VOUT_MODE exponent (-9): the autotune's step.
    ASSERT_EQ(driver.getVoltageStepUv(), 1953U);
}

TEST(initialize_success_configures_gpio_and_registers)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig("i2c0", 7));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x10U);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].first, 7);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].second, 0U);

    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 1U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays[0], 10U);

    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::WRITE_PROTECT));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::OPERATION));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::ON_OFF_CONFIG));
    const PMHAL::I2CBus::WriteOp *on_off_config =
        findWrite(bus, PMVoltageRegulator::SiC450Reg::ON_OFF_CONFIG);
    ASSERT_TRUE(on_off_config != nullptr);
    ASSERT_EQ(on_off_config->data.size(), 2U);
    ASSERT_EQ(on_off_config->data[1], 0x1FU);
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VIN_ON));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VIN_OFF));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::CLEAR_FAULTS));
}

TEST(initialize_without_enable_pin_uses_pmbus_only_control)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig("i2c0", GPIO_NUM_NC));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const PMHAL::I2CBus::WriteOp *on_off_config =
        findWrite(bus, PMVoltageRegulator::SiC450Reg::ON_OFF_CONFIG);
    ASSERT_TRUE(on_off_config != nullptr);
    ASSERT_EQ(on_off_config->data.size(), 2U);
    ASSERT_EQ(on_off_config->data[1], 0x1BU);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 0U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);

    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_EQ(driver.disable(), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 0U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= 2U);
    ASSERT_EQ(writes[writes.size() - 2U].data[0], PMVoltageRegulator::SiC450Reg::OPERATION);
    ASSERT_EQ(writes[writes.size() - 2U].data[1], 0x88U);
    ASSERT_EQ(writes.back().data[0], PMVoltageRegulator::SiC450Reg::OPERATION);
    ASSERT_EQ(writes.back().data[1], 0x08U);
}

TEST(initialize_uses_configured_vin_ov_fault_limit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7);
    cfg.vin_ov_fault_limit_voltage = 13000U;
    PMVoltageRegulator::SiC450Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const PMHAL::I2CBus::WriteOp *write =
        findWrite(bus, PMVoltageRegulator::SiC450Reg::VIN_OV_FAULT_LIMIT);
    ASSERT_TRUE(write != nullptr);
    ASSERT_EQ(write->data.size(), 3U);
    ASSERT_EQ(write->data[1], 0x1AU);
    ASSERT_EQ(write->data[2], 0xF8U);
}

TEST(initialize_fails_when_vin_ov_fault_limit_missing)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7);
    cfg.vin_ov_fault_limit_voltage = 0U;
    PMVoltageRegulator::SiC450Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_on_revision_mismatch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x22U});

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(set_voltage_writes_expected_pmbus_value)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(driver.getVoltage(), 1200U);

    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_COMMAND));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_OV_FAULT_LIMIT));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::POWER_GOOD_OFF));
}

TEST(set_voltage_same_value_after_program_is_noop)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    const size_t writes_after_first_set = bus->writeHistory().size();

    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(bus->writeHistory().size(), writes_after_first_set);
}

TEST(set_current_limit_and_frequency_write_expected_values)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setCurrentLimit(30100U), ESP_OK);
    ASSERT_EQ(driver.setSwitchingFrequencyKHz(640U), ESP_OK);

    // FAULT_LIMIT, then the warning limit that follows it, then FREQUENCY_SWITCH.
    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes[writes.size() - 3U].data[0], PMVoltageRegulator::SiC450Reg::IOUT_OC_FAULT_LIMIT);
    ASSERT_EQ(writes[writes.size() - 3U].data[1], 0x3DU);
    ASSERT_EQ(writes[writes.size() - 3U].data[2], 0xF8U);
    ASSERT_EQ(writes[writes.size() - 2U].data[0], PMVoltageRegulator::SiC450Reg::IOUT_OC_WARN_LIMIT);
    ASSERT_EQ(writes.back().data[0], PMVoltageRegulator::SiC450Reg::FREQUENCY_SWITCH);
    ASSERT_EQ(writes.back().data[1], 0x8AU);
    ASSERT_EQ(writes.back().data[2], 0x02U);
}

TEST(switching_frequency_before_initialize_is_cached)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteReadResult({0x00U, 0x00U});

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.setSwitchingFrequencyKHz(640U), ESP_OK);
    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 650U);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::FREQUENCY_SWITCH));
    ASSERT_EQ(lastWrite(bus).data[0], PMVoltageRegulator::SiC450Reg::OPERATION);
}

// Re-enabled a few hundred milliseconds after going off, an A3197 comes up half-retained and its
// first init trips the SiC450's OV fault.
TEST(enable_keeps_the_rail_off_for_two_seconds_after_it_went_off)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    test_stubs::timer::setTimeUs(10000000LL);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK); // off from here
    auto &delays = test_stubs::freertos::delayState().delays;

    test_stubs::timer::advanceTimeUs(300000LL);
    delays.clear();
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_TRUE(!delays.empty());
    ASSERT_EQ(delays[0], pdMS_TO_TICKS(1700U));

    ASSERT_EQ(driver.disable(), ESP_OK);
    test_stubs::timer::advanceTimeUs(5000000LL);
    delays.clear();
    ASSERT_EQ(driver.enable(), ESP_OK);
    for (const TickType_t d : delays)
    {
        ASSERT_TRUE(d < pdMS_TO_TICKS(1000U)); // off long enough: no hold
    }
}

TEST(enable_sets_gpio_and_operation_bit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_TRUE(driver.isEnabled());

    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[1].first, 7);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[1].second, 1U);

    const auto &write = lastWrite(bus);
    ASSERT_EQ(write.data[0], PMVoltageRegulator::SiC450Reg::OPERATION);
    ASSERT_EQ(write.data[1], 0x88U);
}

TEST(start_sets_defaults_and_marks_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteReadResult({0x00U, 0x00U});

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_TRUE(driver.isEnabled());

    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_COMMAND));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::IOUT_OC_FAULT_LIMIT));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::FREQUENCY_SWITCH));
    ASSERT_TRUE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::OPERATION));
}

static void queueTelemetryBatch(PMHAL::I2CBus *bus, uint16_t status_word);

namespace
{
BoardConfig::VRConfig makePgConfig()
{
    BoardConfig::VRConfig cfg = makeConfig();
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;
    return cfg;
}

/// Reads the flags the drop handler sets, without a refresh decoding them again.
struct ProbedSiC450 : public PMVoltageRegulator::SiC450Driver
{
    using PMVoltageRegulator::SiC450Driver::SiC450Driver;
    uint16_t rawFaults() const
    {
        return fault_flags_;
    }
};

int g_recoveries = 0;

esp_err_t onPowerGoodRecovered(void *ctx)
{
    (void)ctx;
    g_recoveries++;
    return ESP_OK;
}
} // namespace

// IO40 was read without ever being configured as an input (FUTURE-01). It is an input
// with an edge interrupt now; only STATUS_WORD ends the boot-time wait.
TEST(power_good_pin_is_an_input_with_an_edge_interrupt)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makePgConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    const auto &gpio_state = test_stubs::gpio::state();
    ASSERT_EQ(gpio_state.configs.size(), 2U); // enable pin, then power-good pin
    ASSERT_EQ(gpio_state.configs[1].pin_bit_mask, (1ULL << 11U));
    ASSERT_TRUE(gpio_state.configs[1].mode == GPIO_MODE_INPUT);
    ASSERT_TRUE(gpio_state.configs[1].intr_type == GPIO_INTR_NEGEDGE);
    // AGENTS.md: no non-zero flag mask to gpio_install_isr_service() (PSRAM task stacks).
    ASSERT_EQ(gpio_state.isr_service_flags.size(), 1U);
    ASSERT_EQ(gpio_state.isr_service_flags[0], 0);
    ASSERT_EQ(gpio_state.isr_handlers.back().pin, 11);
    ASSERT_EQ(gpio_state.intr_disabled.back(), 11); // off until the monitor starts

    // The pin says "good", STATUS_WORD says POWER_GOOD# + OFF: still waiting.
    test_stubs::gpio::queueGetLevelResult(1);
    bus->queueWriteReadResult({0x40U, 0x08U});
    test_stubs::gpio::queueGetLevelResult(1);
    bus->queueWriteReadResult({0x00U, 0x00U});
    ASSERT_EQ(driver.waitForPowerGood(50U), ESP_OK);
    ASSERT_TRUE(test_stubs::freertos::delayState().delays.size() >= 2U);
}

TEST(the_recovery_callback_is_taken_only_with_a_power_good_pin)
{
    TestEnv env;
    PMVoltageRegulator::SiC450Driver without_pin(makeConfig());
    ASSERT_EQ(without_pin.setPowerGoodRecoveryCallback(onPowerGoodRecovered, nullptr),
              ESP_ERR_NOT_SUPPORTED);
    PMVoltageRegulator::SiC450Driver with_pin(makePgConfig());
    ASSERT_EQ(with_pin.setPowerGoodRecoveryCallback(onPowerGoodRecovered, nullptr), ESP_OK);
}

TEST(start_runs_the_power_good_monitor_once_the_rail_is_good)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD good

    PMVoltageRegulator::SiC450Driver driver(makePgConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    test_stubs::gpio::queueGetLevelResult(1); // waitForPowerGood (logged)
    test_stubs::gpio::queueGetLevelResult(1); // "rail on" log
    test_stubs::gpio::queueGetLevelResult(1); // check after the interrupt goes live
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_TRUE(driver.power_good_monitor_task_ != nullptr);
    ASSERT_TRUE(!driver.pgood_expected_low_);
    ASSERT_EQ(test_stubs::gpio::state().intr_enabled.back(), 11);
    ASSERT_TRUE(test_stubs::freertos::taskState().notified_tasks.empty()); // no drop

    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_TRUE(driver.pgood_expected_low_);
    ASSERT_EQ(test_stubs::gpio::state().intr_disabled.back(), 11);
}

TEST(a_power_good_drop_flags_the_rail_and_calls_back_once_it_returns)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    ProbedSiC450 driver(makePgConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    g_recoveries = 0;
    ASSERT_EQ(driver.setPowerGoodRecoveryCallback(onPowerGoodRecovered, nullptr), ESP_OK);
    driver.power_good_monitor_running_ = true;
    driver.pgood_expected_low_ = false;

    test_stubs::gpio::queueGetLevelResult(0);
    ASSERT_TRUE(!driver.isPowerGoodPinAsserted());
    driver.handlePowerGoodPinDrop();
    ASSERT_TRUE((driver.rawFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) != 0U);

    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(1);
    ASSERT_TRUE(driver.waitForPowerGoodPinRecovery());
    driver.notifyPowerGoodRecovered();
    ASSERT_EQ(g_recoveries, 1);

    // The rail switched off by a hold while waiting: its re-arm re-inits the chips.
    driver.pgood_expected_low_ = true;
    test_stubs::gpio::queueGetLevelResult(0);
    ASSERT_TRUE(!driver.waitForPowerGoodPinRecovery());
}

// The injection has no pin edge: it reads as a low pin and is handed to the monitor.
TEST(an_injected_pg_loss_drives_the_monitor)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);
    PMVoltageRegulator::SiC450Driver driver(makePgConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);
    driver.pgood_expected_low_ = false;
    driver.power_good_monitor_task_ = reinterpret_cast<TaskHandle_t>(0x5150U);

    PMCore::injectFault(PMCore::InjectedFault::VR_PG_LOST, 2000U);
    test_stubs::gpio::queueGetLevelResult(1);
    ASSERT_TRUE(!driver.isPowerGoodPinAsserted());

    queueTelemetryBatch(bus, 0x0000U); // the injection ORs POWER_GOOD# in
    (void)driver.getFaults();
    const auto &notified = test_stubs::freertos::taskState().notified_tasks;
    ASSERT_TRUE(!notified.empty());
    ASSERT_TRUE(notified.back() == reinterpret_cast<TaskHandle_t>(0x5150U));
    driver.power_good_monitor_task_ = nullptr;
}

// Telemetry is refreshed as one batch in this register order. Tests must queue
// responses to match, and the STATUS_WORD read closes every batch.
static void queueTelemetryBatch(PMHAL::I2CBus *bus, uint16_t status_word = 0x0000U)
{
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN         12.000 V
    bus->queueWriteReadResult({0x80U, 0x02U}); // READ_VOUT         1.250 V
    bus->queueWriteReadResult({0x19U, 0xF8U}); // READ_IOUT        12.500 A
    bus->queueWriteReadResult({0x1EU, 0xF8U}); // READ_PIN         15.000 W
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_POUT        12.000 W
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE 25.0 C
    // The driver re-reads FREQUENCY_SWITCH each batch because the part silently
    // reverts to its RT strap after any EN cycle; 600 kHz encodes as 0x0258.
    bus->queueWriteReadResult({0x58U, 0x02U}); // FREQUENCY_SWITCH 600 kHz
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(status_word & 0xFFU), static_cast<uint8_t>(status_word >> 8)});
}

/// Registers read by one refresh: six telemetry values plus STATUS_WORD.
static constexpr size_t K_TELEMETRY_BATCH_READS = 8U;

TEST(get_telemetry_decodes_formats)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);

    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);
    ASSERT_NEAR(driver.getOutputVoltage(), 1.25f, 0.001f);
    ASSERT_NEAR(driver.getOutputCurrent(), 12.5f, 0.001f);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    ASSERT_NEAR(driver.getInputPower(), 15.0f, 0.001f);
    ASSERT_NEAR(driver.getOutputPower(), 12.0f, 0.001f);
}

TEST(telemetry_getters_share_one_cached_batch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);
    const size_t history_before = bus->writeReadHistory().size();

    // Six getters share one batch.
    (void)driver.getInputVoltage();
    (void)driver.getOutputVoltage();
    (void)driver.getOutputCurrent();
    (void)driver.getTemperature();
    (void)driver.getInputPower();
    (void)driver.getOutputPower();

    const auto &history = bus->writeReadHistory();
    ASSERT_EQ(history.size(), history_before + K_TELEMETRY_BATCH_READS);
    ASSERT_EQ(history[history_before].write_data[0], PMVoltageRegulator::SiC450Reg::READ_VIN);
    ASSERT_EQ(history[history_before + 6U].write_data[0],
              PMVoltageRegulator::SiC450Reg::FREQUENCY_SWITCH);
    ASSERT_EQ(history[history_before + 7U].write_data[0],
              PMVoltageRegulator::SiC450Reg::STATUS_WORD);
}

TEST(telemetry_cache_expires_and_resamples)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch(bus);
    const size_t history_before = bus->writeReadHistory().size();
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), history_before + K_TELEMETRY_BATCH_READS);

    // Still inside the cache window: no new traffic.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::SiC450Driver::K_TELEMETRY_CACHE_MS / 2U);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), history_before + K_TELEMETRY_BATCH_READS);

    // Past the window: exactly one more batch.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::SiC450Driver::K_TELEMETRY_CACHE_MS);
    queueTelemetryBatch(bus);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), history_before + (2U * K_TELEMETRY_BATCH_READS));
}

TEST(telemetry_retries_transient_invalid_response)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // First register of the batch NACKs once, then the whole batch succeeds.
    bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    queueTelemetryBatch(bus);

    const size_t history_before = bus->writeReadHistory().size();
    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);

    const auto &history = bus->writeReadHistory();
    ASSERT_EQ(history.size(), history_before + K_TELEMETRY_BATCH_READS + 1U);
    ASSERT_EQ(history[history_before].write_data.size(), 1U);
    ASSERT_EQ(history[history_before].write_data[0], PMVoltageRegulator::SiC450Reg::READ_VIN);
    ASSERT_EQ(history[history_before + 1U].write_data.size(), 1U);
    ASSERT_EQ(history[history_before + 1U].write_data[0], PMVoltageRegulator::SiC450Reg::READ_VIN);
}

TEST(telemetry_rejects_implausible_readings)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Establish a good sample first.
    queueTelemetryBatch(bus);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);

    const uint32_t implausible_before = driver.getBusStats().implausible;

    // Second batch reports a temperature far outside the datasheet TJ range.
    // 0x2864 is exponent +5, mantissa 100 -> 3200 C.
    bus->queueWriteReadResult({0x18U, 0xF8U});
    bus->queueWriteReadResult({0x80U, 0x02U});
    bus->queueWriteReadResult({0x19U, 0xF8U});
    bus->queueWriteReadResult({0x1EU, 0xF8U});
    bus->queueWriteReadResult({0x18U, 0xF8U});
    bus->queueWriteReadResult({0x64U, 0x28U});
    bus->queueWriteReadResult({0x00U, 0x00U});

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::SiC450Driver::K_TELEMETRY_CACHE_MS + 1U);

    // The garbage value is counted and discarded; the last good one survives.
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    ASSERT_EQ(driver.getBusStats().implausible, implausible_before + 1U);
}

TEST(get_status_maps_fault_summaries_to_fault_flags)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0xC806U);
    bus->queueWriteReadResult({0xD0U}); // STATUS_VOUT
    bus->queueWriteReadResult({0xA0U}); // STATUS_IOUT
    bus->queueWriteReadResult({0xC0U}); // STATUS_TEMPERATURE

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);

    const size_t history_after_status = bus->writeReadHistory().size();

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

    // Faults are decoded once per sample, so reading them again is free.
    ASSERT_EQ(bus->writeReadHistory().size(), history_after_status);
}

TEST(a_latched_ov_warning_with_power_good_lost_is_not_an_over_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // VOUT summary + POWER_GOOD#, STATUS_VOUT = OV warning only (0x40). The warning latches on a
    // voltage raise; it must not name the power-good loss as an over-voltage.
    queueTelemetryBatch(bus, 0x8800U);
    bus->queueWriteReadResult({0x40U}); // STATUS_VOUT

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) !=
                0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE)) == 0U);
}

TEST(oc_warning_is_its_own_flag_and_does_not_fault_the_rail)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x4000U);  // IOUT summary only
    bus->queueWriteReadResult({0x20U}); // STATUS_IOUT: warning bit only

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_CURRENT_WARN)) !=
                0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_CURRENT)) == 0U);
    // A FAULTED driver refuses start(), so a warning must leave it ENABLED.
    ASSERT_TRUE(driver.getStatus() == PMVoltageRegulator::VRStatus::ENABLED);
}

TEST(input_status_is_decoded_without_faulting_the_rail)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x2000U);  // INPUT summary
    bus->queueWriteReadResult({0xB0U}); // STATUS_INPUT: VIN_OV_FAULT + UV warn + UV fault

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::INPUT_OV)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::INPUT_UV_WARN)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::INPUT_UV_FAULT)) != 0U);
    // The supply is not the regulator's fault: it must still start() on re-arm.
    ASSERT_TRUE(driver.getStatus() == PMVoltageRegulator::VRStatus::ENABLED);
}

TEST(uv_warning_alone_is_not_under_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // A lowered VOUT_COMMAND can latch the UV warning before the limits follow;
    // under-voltage now holds hashing, so only the fault bit may count.
    queueTelemetryBatch(bus, 0x8000U);  // VOUT summary
    bus->queueWriteReadResult({0x20U}); // STATUS_VOUT: UV warning only

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) == 0U);
    ASSERT_TRUE(driver.getStatus() == PMVoltageRegulator::VRStatus::ENABLED);
}

// A rail the hash-power gate switched off sits at 0 V. Counting its under-voltage (and the OFF /
// POWER_GOOD# bits) left the driver FAULTED, and start() then refused to re-arm it.
TEST(switched_off_rail_is_not_under_voltage_or_power_good_lost)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_EQ(driver.disable(), ESP_OK);

    queueTelemetryBatch(bus, 0x8840U);  // VOUT summary + POWER_GOOD# + OFF
    bus->queueWriteReadResult({0x10U}); // STATUS_VOUT: UV fault

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) == 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) ==
                0U);
    ASSERT_TRUE(driver.getStatus() != PMVoltageRegulator::VRStatus::FAULTED);
}

TEST(enabled_rail_with_uv_fault_is_under_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch(bus, 0x8000U);  // VOUT summary
    bus->queueWriteReadResult({0x10U}); // STATUS_VOUT: UV fault

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) != 0U);
}

// The VOUT-deviation readback ran while the part reported its output OFF (260 mV against 330 mV on
// one cold boot in 48) and logged a false excursion.
TEST(vout_deviation_is_not_checked_while_the_part_reports_off)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1000U), ESP_OK); // READ_VOUT in the batch is 1.250 V
    ASSERT_EQ(driver.enable(), ESP_OK);

    const size_t before_off = bus->writeReadHistory().size();
    queueTelemetryBatch(bus, 0x0040U); // OFF
    (void)driver.getOutputVoltage();
    ASSERT_EQ(bus->writeReadHistory().size() - before_off, K_TELEMETRY_BATCH_READS);
}

TEST(vout_deviation_readback_runs_once_while_the_output_is_on)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1000U), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    const size_t before_on = bus->writeReadHistory().size();
    queueTelemetryBatch(bus, 0x0000U);
    (void)driver.getOutputVoltage();
    ASSERT_TRUE(bus->writeReadHistory().size() - before_on > K_TELEMETRY_BATCH_READS);
}

TEST(current_limit_also_programs_the_warning_limit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setCurrentLimit(50000U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), writes_before + 2U);
    ASSERT_EQ(writes[writes_before].data[0], PMVoltageRegulator::SiC450Reg::IOUT_OC_FAULT_LIMIT);
    ASSERT_EQ(writes[writes_before + 1U].data[0], PMVoltageRegulator::SiC450Reg::IOUT_OC_WARN_LIMIT);
    // 99 % of 50 A = 49.5 A, LINEAR11 with exponent -1: mantissa 99.
    const uint16_t raw = static_cast<uint16_t>(writes[writes_before + 1U].data[1]) |
                         (static_cast<uint16_t>(writes[writes_before + 1U].data[2]) << 8);
    ASSERT_EQ(raw & 0x07FFU, 99U);
}

// Fault injection is folded in at the register level, so the driver's own STATUS decode has to turn
// it into the same flag a real fault would.
TEST(injected_oc_fault_goes_through_the_status_decode)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    PMCore::injectFault(PMCore::InjectedFault::VR_OC_FAULT, 10000U);
    queueTelemetryBatch(bus, 0x0000U);  // the device itself reports nothing
    bus->queueWriteReadResult({0x00U}); // STATUS_IOUT, read because of the injected summary

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_CURRENT)) != 0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) == 0U);
}

TEST(injected_comm_loss_fails_reads_without_touching_the_bus)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    const size_t history_before = bus->writeReadHistory().size();
    const uint32_t failed_before = driver.getBusStats().failed;

    PMCore::injectFault(PMCore::InjectedFault::VR_COMM_LOST, 10000U);
    (void)driver.getTemperature();

    // No bus traffic at all: a reset of the shared bus would take the touch
    // controller and the USB-PD sink down for a fault that is not real.
    ASSERT_EQ(bus->writeReadHistory().size(), history_before);
    ASSERT_TRUE(driver.getBusStats().failed > failed_before);
    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) != 0U);
}

TEST(injected_fault_expires_on_its_own)
{
    TestEnv env;
    PMCore::injectFault(PMCore::InjectedFault::VR_PG_LOST, 2000U);
    ASSERT_TRUE(PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST));
    ASSERT_FALSE(PMCore::faultInjected(PMCore::InjectedFault::VR_OC_FAULT));
    test_stubs::timer::advanceTimeUs(1999000);
    ASSERT_TRUE(PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST));
    test_stubs::timer::advanceTimeUs(2000);
    ASSERT_FALSE(PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST));

    PMCore::InjectedFault parsed = PMCore::InjectedFault::COUNT;
    ASSERT_TRUE(PMCore::injectedFaultFromName("vr_input_ov", &parsed));
    ASSERT_TRUE(parsed == PMCore::InjectedFault::VR_INPUT_OV);
    ASSERT_FALSE(PMCore::injectedFaultFromName("nonsense", &parsed));
}

TEST(latched_cml_raises_communication_fault_only_while_bus_is_failing)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // Exhaust a transaction so the transport is genuinely failing, then let the
    // batch succeed with the CML summary bit set.
    for (int i = 0; i < 3; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }
    for (int i = 0; i < 8; i++)
    {
        bus->queueProbeResult(ESP_ERR_NOT_FOUND);
    }
    (void)driver.getTemperature();
    ASSERT_TRUE(driver.getBusStats().failed > 0U);

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::SiC450Driver::K_TELEMETRY_CACHE_MS + 1U);
    queueTelemetryBatch(bus, 0x0002U); // CML summary bit only
    bus->queueWriteReadResult({0x02U}); // STATUS_CML

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) != 0U);
}

TEST(retry_exhaustion_never_writes_clear_faults)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t writes_before = bus->writeHistory().size();

    // Every read fails, so the CML diagnostic capture runs.
    for (int i = 0; i < 200; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }
    (void)driver.getTemperature();

    // CLEAR_FAULTS clears every bit in every status register, so it must never
    // be issued as a side effect of a comms error - it would erase latched
    // OV/UV/OC/OT state, and several drivers gate init on exactly that state.
    const auto &writes = bus->writeHistory();
    for (size_t i = writes_before; i < writes.size(); i++)
    {
        ASSERT_TRUE(writes[i].data.empty() ||
                    writes[i].data[0] != PMVoltageRegulator::SiC450Reg::CLEAR_FAULTS);
    }
}

TEST(exhausted_retries_count_as_failed_and_escalate)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    driver.resetBusStats();

    // Every read fails. Each batch register burns its three attempts.
    for (int i = 0; i < 200; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }
    // The device stays silent to probes too, so recovery cannot stop at the
    // cheap device-handle re-add and must go on to reset the bus.
    for (int i = 0; i < 64; i++)
    {
        bus->queueProbeResult(ESP_ERR_NOT_FOUND);
    }

    ASSERT_NEAR(driver.getTemperature(), -1.0f, 0.001f);

    const PMVoltageRegulator::PMBusBusStats &stats = driver.getBusStats();
    ASSERT_TRUE(stats.failed > 0U);
    ASSERT_TRUE(stats.retried > 0U);
    ASSERT_EQ(stats.last_error, ESP_ERR_INVALID_RESPONSE);

    // Sustained failure must reach the bus reset, not stop at a handle re-add.
    ASSERT_TRUE(stats.reconnects > 0U);
    ASSERT_TRUE(bus->busResetCount() > 0U);
    ASSERT_TRUE(bus->probeHistory().size() > 0U);
}

TEST(recovery_resets_bus_when_probe_answers_but_reads_fail)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    driver.resetBusStats();

    // Every read fails while the address still ACKs (probes default to OK), as after an ESP-only
    // reset: a probe-only check would stop the ladder at the handle re-add and never reset the bus.
    for (int i = 0; i < 200; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }

    (void)driver.getTemperature();

    ASSERT_TRUE(driver.getBusStats().reconnects > 0U);
    ASSERT_TRUE(bus->busResetCount() > 0U);
}

TEST(recovery_stops_at_device_reconnect_when_device_reads)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    driver.resetBusStats();

    // Nine failed reads take a telemetry sample to its first escalation (three
    // exhausted reads plus the CML capture). The escalation's own check read is
    // the tenth and succeeds, as does everything after it.
    for (int i = 0; i < 9; i++)
    {
        bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    }

    (void)driver.getTemperature();

    // A bus reset disturbs every peripheral on i2c0, so it must not fire while
    // the device still answers a register read after the handle was re-added.
    ASSERT_EQ(driver.getBusStats().reconnects, 1U);
    ASSERT_EQ(bus->busResetCount(), 0U);
}

TEST(non_transient_error_is_not_retried)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t history_before = bus->writeReadHistory().size();
    bus->queueWriteReadResult({}, ESP_ERR_INVALID_ARG);
    for (int i = 0; i < 16; i++)
    {
        bus->queueWriteReadResult({0x00U, 0x00U});
    }

    (void)driver.getInputVoltage();

    // READ_VIN must be issued exactly once: a non-transient error short-circuits
    // instead of burning the retry budget.
    const auto &history = bus->writeReadHistory();
    size_t vin_reads = 0U;
    for (size_t i = history_before; i < history.size(); i++)
    {
        if (!history[i].write_data.empty() &&
            history[i].write_data[0] == PMVoltageRegulator::SiC450Reg::READ_VIN)
        {
            vin_reads++;
        }
    }
    ASSERT_EQ(vin_reads, 1U);
}

TEST(bus_contention_is_retried_and_counted_separately)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    driver.resetBusStats();

    // ESP_ERR_NOT_FINISHED means another task held the bus mutex, not a device
    // fault, so it is retried but tracked apart from real bus errors.
    bus->queueWriteReadResult({}, ESP_ERR_NOT_FINISHED);
    queueTelemetryBatch(bus);

    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);

    const PMVoltageRegulator::PMBusBusStats &stats = driver.getBusStats();
    ASSERT_EQ(stats.contended, 1U);
    ASSERT_EQ(stats.recovered, 1U);
    ASSERT_EQ(stats.failed, 0U);
}

TEST(invalid_state_reconnects_i2c_device)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t adds_before = bus->addDeviceHistory().size();
    const size_t removes_before = bus->removeDeviceHistory().size();

    bus->queueWriteReadResult({}, ESP_ERR_INVALID_STATE);
    queueTelemetryBatch(bus);

    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);

    ASSERT_EQ(bus->removeDeviceHistory().size(), removes_before + 1U);
    ASSERT_EQ(bus->addDeviceHistory().size(), adds_before + 1U);
    ASSERT_TRUE(driver.getBusStats().reconnects > 0U);
}

// --- VOUT_TRIM ------------------------------------------------------------
// One trim count is 2^-9 V = 1953 uV with VOUT_SCALE_LOOP at 1.0 V/V, so the
// numbers below are steps * 1.953 mV rounded to the nearest millivolt.

TEST(initialize_caches_vout_trim_factory_baseline)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x1234U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Init reads the baseline but must never write the register.
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM));
    ASSERT_EQ(driver.getVoltageTrimSteps(), 0);
}

TEST(set_voltage_trim_steps_writes_factory_baseline_plus_steps)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x1234U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    bus->reset();
    ASSERT_EQ(driver.setVoltageTrimSteps(10), ESP_OK);
    ASSERT_EQ(driver.getVoltageTrimSteps(), 10);

    // The user trim is a delta on the per-part factory value, never absolute.
    const auto *trim = findWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM);
    ASSERT_TRUE(trim != nullptr);
    ASSERT_EQ(trim->data[1], 0x3EU);
    ASSERT_EQ(trim->data[2], 0x12U);

    // Trim shifts the real output, so the protection window must follow it:
    // 1200 + 20 = 1220 mV, OV fault at 115 % = 1403 mV -> 1403 * 512 / 1000.
    const auto *ov = findWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_OV_FAULT_LIMIT);
    ASSERT_TRUE(ov != nullptr);
    const uint16_t ov_raw = static_cast<uint16_t>(ov->data[1] | (ov->data[2] << 8));
    ASSERT_EQ(ov_raw, 718U);
}

TEST(negative_trim_writes_twos_complement_delta)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(driver.setVoltageTrimSteps(-4), ESP_OK);

    const auto *trim = findWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM);
    ASSERT_TRUE(trim != nullptr);
    ASSERT_EQ(trim->data[1], 0xFCU);
    ASSERT_EQ(trim->data[2], 0xFFU);
}

TEST(trim_outside_configured_rail_window_is_rejected)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1400), ESP_OK);

    // 1400 + 63 steps = 1523 mV, past the configured 1400 mV ceiling.
    ASSERT_EQ(driver.setVoltageTrimSteps(63), ESP_ERR_INVALID_ARG);
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM));
    ASSERT_EQ(driver.getVoltageTrimSteps(), 0);
}

TEST(trim_outside_protocol_range_is_rejected)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltageTrimSteps(64), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setVoltageTrimSteps(-64), ESP_ERR_INVALID_ARG);
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM));
}

TEST(trim_is_refused_when_factory_baseline_read_failed)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x33U});
    bus->queueWriteReadResult({0xD0U});
    bus->queueWriteReadResult({0x17U});
    bus->queueWriteReadResult({0x08U, 0xE8U});
    // Fail the VOUT_TRIM baseline read. Init still succeeds; only trim is lost.
    bus->queueWriteReadResult({}, ESP_ERR_INVALID_ARG);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Without the baseline an absolute write would discard the factory trim.
    ASSERT_EQ(driver.setVoltageTrimSteps(5), ESP_ERR_INVALID_STATE);
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM));
}

TEST(trim_range_reports_headroom_to_the_rail_window)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1380), ESP_OK);

    int32_t min_steps = 0;
    int32_t max_steps = 0;
    ASSERT_EQ(driver.getVoltageTrimStepsRange(&min_steps, &max_steps), ESP_OK);
    // 20 mV of headroom is 10 counts; the 480 mV below clamps at the -63 limit.
    ASSERT_EQ(max_steps, 10);
    ASSERT_EQ(min_steps, -63);
}

TEST(enable_reprograms_the_volatile_config_before_turning_the_output_on)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(driver.setVoltageTrimSteps(8), ESP_OK);

    // Driving EN low and back up is a power cycle for the controller: it
    // reloads every volatile register from NVM. So enable() has to rewrite the
    // whole output configuration, not just the trim, and must not turn the
    // output on until it has.
    bus->reset();
    ASSERT_EQ(driver.enable(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() > 2U);

    const size_t none = writes.size();
    size_t operation_on = none;
    size_t vout_command = none;
    size_t vout_trim = none;
    size_t scale_loop = none;
    for (size_t i = 0; i < writes.size(); ++i)
    {
        const uint8_t reg = writes[i].data[0];
        if (reg == PMVoltageRegulator::SiC450Reg::OPERATION && writes[i].data[1] == 0x88U)
        {
            operation_on = i;
        }
        else if (reg == PMVoltageRegulator::SiC450Reg::VOUT_COMMAND)
        {
            vout_command = i;
        }
        else if (reg == PMVoltageRegulator::SiC450Reg::VOUT_TRIM)
        {
            vout_trim = i;
        }
        else if (reg == PMVoltageRegulator::SiC450Reg::VOUT_SCALE_LOOP)
        {
            scale_loop = i;
        }
    }

    // The setpoint is the write that is easy to lose: setVoltage() has already cached 1200 mV, so
    // an idempotency check would skip the register and the rail would come back up on the part's
    // NVM default instead.
    ASSERT_TRUE(vout_command != none);
    const uint16_t vout_raw =
        static_cast<uint16_t>(writes[vout_command].data[1] | (writes[vout_command].data[2] << 8));
    ASSERT_EQ(vout_raw, 614U);

    ASSERT_TRUE(vout_trim != none);
    ASSERT_EQ(writes[vout_trim].data[1], 0x08U);

    // Feedback scaling decides what the setpoint means, so it has to precede it.
    ASSERT_TRUE(scale_loop != none);
    ASSERT_TRUE(scale_loop < vout_command);

    // Output goes live last, so nothing above is applied to a running rail.
    ASSERT_TRUE(operation_on != none);
    ASSERT_EQ(operation_on, writes.size() - 1U);
    ASSERT_TRUE(vout_command < operation_on);
    ASSERT_TRUE(vout_trim < operation_on);
}

TEST(set_voltage_keeps_the_active_trim_in_the_limit_window)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 0x17U, 0x0000U);

    PMVoltageRegulator::SiC450Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(1200), ESP_OK);
    ASSERT_EQ(driver.setVoltageTrimSteps(10), ESP_OK);

    bus->reset();
    ASSERT_EQ(driver.setVoltage(1300), ESP_OK);

    // Limits track 1300 + 20 = 1320 mV, OV fault at 115 % = 1518 mV.
    const auto *ov = findWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_OV_FAULT_LIMIT);
    ASSERT_TRUE(ov != nullptr);
    const uint16_t ov_raw = static_cast<uint16_t>(ov->data[1] | (ov->data[2] << 8));
    ASSERT_EQ(ov_raw, 777U);
    // The trim register itself is untouched by a plain voltage change.
    ASSERT_FALSE(hasWrite(bus, PMVoltageRegulator::SiC450Reg::VOUT_TRIM));
}

PM_HOST_TEST_MAIN()
