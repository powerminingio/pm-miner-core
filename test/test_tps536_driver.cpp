// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_tps536_driver.cpp
 * @brief Host-based tests for TPS536 voltage regulator driver behavior
 */

#include "voltage_regulator/tps536/tps53647_driver.h"
#include "voltage_regulator/tps536/tps53679_driver.h"
#include "driver/gpio.h"
#include "freertos/task.h"
#include "pm_hal/i2c_bus.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;
using test_fixture::lastWrite;
using test_fixture::hasWrite16;
using test_fixture::hasWrite8;

namespace
{

BoardConfig::VRConfig makeConfig(const char *bus_id = "i2c0", gpio_num_t enable_pin = 7,
                                 const char *platform = "tps53679")
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = platform;
    cfg.name = "vr0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x60;
    cfg.enable_pin = enable_pin;
    cfg.power_good_pin = GPIO_NUM_NC;
    cfg.power_good_active_high = true;
    cfg.min_voltage = 250;
    cfg.max_voltage = 350;
    cfg.input_min_voltage = 10800;
    cfg.input_max_voltage = 14400;
    cfg.current_limit = 120000;
    cfg.phases = 3;
    cfg.default_voltage = 300;
    cfg.default_trim_steps = 3;
    cfg.default_switching_frequency_khz = 500;
    cfg.default_slew_rate_uv_per_us = 40000;
    cfg.max_current = 180000;
    return cfg;
}

PMVoltageRegulator::TPS53647Driver createTps53647Driver(const BoardConfig::VRConfig &cfg)
{
    BoardConfig::VRConfig model_cfg = cfg;
    model_cfg.platform = "tps53647";
    return PMVoltageRegulator::TPS53647Driver(model_cfg);
}

uint16_t expectedVid(uint32_t voltage_mv)
{
    float v = static_cast<float>(voltage_mv) / 1000.0f;
    int code = static_cast<int>(lroundf((v - 0.25f) / 0.005f)) + 1;
    if (code < 0)
    {
        code = 0;
    }
    if (code > 0xFF)
    {
        code = 0xFF;
    }
    return static_cast<uint16_t>(code);
}

uint16_t linear11FromVolts(float volts, int exponent)
{
    float scaled = ldexpf(volts, -exponent);
    int mantissa = static_cast<int>(lroundf(scaled));
    if (mantissa > 1023)
    {
        mantissa = 1023;
    }
    if (mantissa < -1024)
    {
        mantissa = -1024;
    }

    return static_cast<uint16_t>((static_cast<uint16_t>(exponent & 0x1F) << 11) |
                                 (static_cast<uint16_t>(mantissa) & 0x07FFU));
}

void queueDeviceIdRead(PMHAL::I2CBus *bus, uint8_t count, uint8_t id)
{
    std::vector<uint8_t> block(static_cast<size_t>(count) + 1U, 0U);
    block[0] = count;
    if (count > 0)
    {
        block[1] = id;
    }
    bus->queueWriteReadResult(block);
}

void queueInitPreClearSnapshot79(PMHAL::I2CBus *bus)
{
    // initialize(): logStartupPreClearSnapshot() readPage
    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A});

    // PAGE A snapshot
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD
    bus->queueWriteReadResult({0x00U});        // STATUS_INPUT
    bus->queueWriteReadResult({0x00U});        // STATUS_VOUT
    bus->queueWriteReadResult({0x00U});        // STATUS_IOUT
    bus->queueWriteReadResult({0x00U});        // STATUS_TEMPERATURE
    bus->queueWriteReadResult({0x00U});        // STATUS_CML
    bus->queueWriteReadResult({0x00U});        // STATUS_MFR_SPECIFIC

    // PAGE B snapshot
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD
    bus->queueWriteReadResult({0x00U});        // STATUS_INPUT
    bus->queueWriteReadResult({0x00U});        // STATUS_VOUT
    bus->queueWriteReadResult({0x00U});        // STATUS_IOUT
    bus->queueWriteReadResult({0x00U});        // STATUS_TEMPERATURE
    bus->queueWriteReadResult({0x00U});        // STATUS_CML
    bus->queueWriteReadResult({0x00U});        // STATUS_MFR_SPECIFIC

    // Shared catastrophic record + MFR00 PAGE0/PAGE1
    bus->queueWriteReadResult({0x00U});        // MFR_SPECIFIC_08
    bus->queueWriteReadResult({0x00U, 0x00U}); // MFR_SPECIFIC_00 PAGE0
    bus->queueWriteReadResult({0x00U, 0x00U}); // MFR_SPECIFIC_00 PAGE1
}

void queueInitSuccess(PMHAL::I2CBus *bus, uint8_t id_count = 1U, uint8_t vout_mode = 0x01U,
                      uint16_t scale_loop_raw = 0xE808U, uint8_t device_id = 0x79U)
{
    queueDeviceIdRead(bus, id_count, device_id);
    queueInitPreClearSnapshot79(bus);
    // initialize(): startup STATUS_CML
    bus->queueWriteReadResult({0x00U});
    // initialize(): MFR_SPECIFIC_13
    bus->queueWriteReadResult({0x00U, 0x00U});
    // writeEntireConfig(): saved PAGE read
    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A});
    // writeEntireConfig(): MFR_SPECIFIC_00 PAGE0 / PAGE1
    bus->queueWriteReadResult({0x00U, 0x00U});
    bus->queueWriteReadResult({0x00U, 0x00U});
    // writeEntireConfig(): MFR_SPECIFIC_13
    bus->queueWriteReadResult({0x00U, 0x00U});
    // writeEntireConfig(): VOUT_DROOP readback (0xD000 => bin 0, 0 mOhm)
    bus->queueWriteReadResult({0x00U, 0xD0U});
    // writeEntireConfig(): MFR_SPECIFIC_06 read + readback
    bus->queueWriteReadResult({0x00U, 0x00U});
    bus->queueWriteReadResult({0x00U, 0x00U});
    // writeEntireConfig(): STATUS_CML
    bus->queueWriteReadResult({0x00U});
    // initialize(): cacheVidParametersFromDevice
    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // readPage
    bus->queueWriteReadResult({vout_mode});                                     // VOUT_MODE
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(scale_loop_raw & 0xFFU),
         static_cast<uint8_t>((scale_loop_raw >> 8) & 0xFFU)}); // VOUT_SCALE_LOOP
}

void queueInitSuccess47(PMHAL::I2CBus *bus, uint16_t device_code = 0x01F0U,
                        uint8_t vout_mode = 0x01U)
{
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(device_code & 0xFFU),
         static_cast<uint8_t>((device_code >> 8) & 0xFFU)}); // DEVICE_CODE (MFR_SPECIFIC_44)
    bus->queueWriteReadResult({0x00U}); // initialize(): startup STATUS_CML
    bus->queueWriteReadResult({0x20U}); // writeEntireConfig47(): MFR_SPECIFIC_12 (FSW/TRISE)
    bus->queueWriteReadResult({vout_mode});                  // VOUT_MODE
}

bool hasCommand(const std::vector<PMHAL::I2CBus::WriteOp> &writes, uint8_t cmd)
{
    for (const auto &w : writes)
    {
        if (w.data.size() == 1U && w.data[0] == cmd)
        {
            return true;
        }
    }
    return false;
}

bool hasRegisterWrite(const std::vector<PMHAL::I2CBus::WriteOp> &writes, uint8_t reg)
{
    for (const auto &w : writes)
    {
        if (!w.data.empty() && w.data[0] == reg)
        {
            return true;
        }
    }
    return false;
}

// Telemetry is refreshed as one batch. PAGE A is selected once for the whole
// pass instead of per register, so tests queue this exact sequence.
//
// TPS53679 (paged): readPage, READ_VIN, MFR_SPECIFIC_04, PHASE, READ_IOUT,
// READ_POUT, READ_TEMPERATURE_1, STATUS_WORD.
void queueTelemetryBatch79(PMHAL::I2CBus *bus, uint8_t saved_page = 0x00U)
{
    const uint16_t vout = linear11FromVolts(0.300f, -9);
    const uint16_t pout = linear11FromVolts(104.5f, -1);
    bus->queueWriteReadResult({saved_page});   // readPage
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN 12.0 V
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(vout & 0xFFU), static_cast<uint8_t>(vout >> 8)}); // MFR_SPECIFIC_04
    bus->queueWriteReadResult({0x05U});        // PHASE (saved)
    bus->queueWriteReadResult({0x32U, 0xF0U}); // READ_IOUT 12.5 A
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(pout & 0xFFU), static_cast<uint8_t>(pout >> 8)}); // READ_POUT
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE_1 25.0 C
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (telemetry pass)
}

/// Reads issued by one TPS53679 telemetry batch.
constexpr size_t K_BATCH_READS_79 = 8U;

/// Fault decode after the batch: readPage, STATUS_WORD page A, STATUS_WORD page B.
void queueCleanFaultDecode79(PMHAL::I2CBus *bus, uint8_t saved_page = 0x00U)
{
    bus->queueWriteReadResult({saved_page});
    bus->queueWriteReadResult({0x00U, 0x00U});
    bus->queueWriteReadResult({0x00U, 0x00U});
}

// TPS53647 is single-channel: setPage/readPage are no-ops, so the batch is just
// READ_VIN, READ_VOUT, READ_IOUT, READ_POUT, READ_TEMPERATURE_1, STATUS_WORD.
void queueTelemetryBatch47(PMHAL::I2CBus *bus)
{
    const uint16_t pout = linear11FromVolts(104.5f, -1);
    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN 12.0 V
    bus->queueWriteReadResult({0x0BU, 0x00U}); // READ_VOUT 300 mV via VID
    bus->queueWriteReadResult({0x32U, 0xF0U}); // READ_IOUT 12.5 A
    bus->queueWriteReadResult(
        {static_cast<uint8_t>(pout & 0xFFU), static_cast<uint8_t>(pout >> 8)}); // READ_POUT
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE_1 25.0 C
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (telemetry pass)
}

/// Reads issued by one TPS53647 telemetry batch.
constexpr size_t K_BATCH_READS_47 = 6U;

/// Fault decode for the single-channel part: one STATUS_WORD read, no paging.
void queueCleanFaultDecode47(PMHAL::I2CBus *bus)
{
    bus->queueWriteReadResult({0x00U, 0x00U});
}

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMVoltageRegulator::TPS53679Driver driver(makeConfig("missing-bus"));
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(default_switching_frequency_is_the_datasheet_500khz)
{
    TestEnv env;

    // resolveDefaultVrSwitchingFrequencyKHz() (hash_rail_resolver.h) shows this
    // as the UI default when the board yaml declares no switching frequency.
    PMVoltageRegulator::TPS53679Driver tps53679(makeConfig("i2c0"));
    ASSERT_EQ(tps53679.getDefaultSwitchingFrequencyKHz(), 500U);

    PMVoltageRegulator::TPS53647Driver tps53647 = createTps53647Driver(makeConfig("i2c0"));
    ASSERT_EQ(tps53647.getDefaultSwitchingFrequencyKHz(), 500U);
}

TEST(voltage_step_is_one_vid_code)
{
    TestEnv env;
    // VR13 5 mV mode at VOUT_SCALE_LOOP 1.0: the voltage autotune's step. Trim is a fixed
    // board offset, not a step setVoltage() takes.
    PMVoltageRegulator::TPS53679Driver tps53679(makeConfig("i2c0"));
    ASSERT_EQ(tps53679.getVoltageStepUv(), 5000U);
}

TEST(initialize_fails_when_add_device_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueAddDeviceResult(ESP_FAIL);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_accepts_device_id_block_count_9)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 9U);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &wr = bus->writeReadHistory();
    ASSERT_TRUE(wr.size() >= 1U);
    ASSERT_EQ(wr[0].write_data.size(), 1U);
    ASSERT_EQ(wr[0].write_data[0], PMVoltageRegulator::TPS536Reg::IC_DEVICE_ID);
    ASSERT_EQ(wr[0].read_size, 2U);
}

TEST(initialize_accepts_device_id_block_count_32)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus, 32U);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &wr = bus->writeReadHistory();
    ASSERT_TRUE(wr.size() >= 1U);
    ASSERT_EQ(wr[0].write_data[0], PMVoltageRegulator::TPS536Reg::IC_DEVICE_ID);
    ASSERT_EQ(wr[0].read_size, 2U);
}

TEST(initialize_fails_after_block_count_33_retries)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    for (int i = 0; i < 6; i++)
    {
        bus->queueWriteReadResult({0U});
    }

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);

    // POR delay plus one inter-attempt delay. The outer loop is 2 attempts
    // because PMBusVRDriver already retries each transaction 3x with backoff.
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 2U);
    ASSERT_EQ(delays[0], 15U);
    for (size_t i = 1; i < delays.size(); i++)
    {
        ASSERT_EQ(delays[i], 3U);
    }
}

TEST(initialize_retries_device_id_then_succeeds)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({}, ESP_FAIL);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 3U);
    ASSERT_EQ(delays[0], 15U);
    ASSERT_EQ(delays[1], 3U);
    ASSERT_EQ(delays[2], 1U);
}

TEST(initialize_fails_on_device_id_mismatch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueDeviceIdRead(bus, 1U, 0x22U);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_accepts_tps53647_device_id_when_platform_is_tps53647)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
}

TEST(initialize_rejects_tps53647_id_for_tps53679_platform)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueDeviceIdRead(bus, 1U, 0x47U);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0", 7, "tps53679"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_rejects_tps53679_id_for_tps53647_platform)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x0079U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_tps53647_does_not_use_page_or_tps53679_only_commands)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_FALSE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::PAGE));
    ASSERT_FALSE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_02));
    ASSERT_FALSE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::VOUT_SCALE_LOOP));
    ASSERT_FALSE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::VIN_ON));

    ASSERT_TRUE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::OPERATION));
    ASSERT_TRUE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::ON_OFF_CONFIG));
    ASSERT_TRUE(hasRegisterWrite(writes, PMVoltageRegulator::TPS536Reg::VOUT_COMMAND));
}

TEST(initialize_tps53647_tolerates_frequency_switch_write_failure)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    // Single-channel initialize performs three writes before writeEntireConfig47:
    // OPERATION, CLEAR_FAULTS, ON_OFF_CONFIG. Then writeEntireConfig47 writes
    // ON_OFF_CONFIG, OPERATION, FREQUENCY_SWITCH. Fail only the last one.
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_FAIL);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
}

TEST(initialize_tps53647_recovers_from_invalid_state_write_once)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    // First write in initialize() fails once, reconnect path retries it.
    bus->queueWriteResult(ESP_ERR_INVALID_STATE);
    bus->queueWriteResult(ESP_OK);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(bus->addDeviceHistory().size(), 2U);
    ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);
}

TEST(initialize_tps53647_fails_when_invalid_state_reconnect_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    // Initial connect succeeds, reconnect after invalid-state fails.
    bus->queueAddDeviceResult(ESP_OK);
    bus->queueAddDeviceResult(ESP_FAIL);
    bus->queueWriteResult(ESP_ERR_INVALID_STATE);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_ERR_INVALID_STATE);

    ASSERT_EQ(bus->addDeviceHistory().size(), 2U);
    ASSERT_EQ(bus->removeDeviceHistory().size(), 1U);
}

TEST(initialize_fails_when_mfr_specific_13_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    queueDeviceIdRead(bus, 1U, 0x79U);
    queueInitPreClearSnapshot79(bus);
    bus->queueWriteReadResult({0x00U});        // initialize(): startup STATUS_CML
    bus->queueWriteReadResult({0x00U, 0x00U}); // initialize(): MFR_SPECIFIC_13 read

    // Writes before MFR_SPECIFIC_13 write:
    // PAGE(BOTH), OPERATION, PAGE(A), ON_OFF_CONFIG, MFR_SPECIFIC_02.
    for (int i = 0; i < 5; i++)
    {
        bus->queueWriteResult(ESP_OK);
    }
    bus->queueWriteResult(ESP_FAIL); // initialize(): MFR_SPECIFIC_13 write

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_success_programs_key_registers)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0", 7));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);

    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
    ASSERT_EQ(bus->addDeviceHistory()[0], 0x60U);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().configs[0].pin_bit_mask, (1ULL << 7));
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels[0].second, 0U);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::PAGE,
                          PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::PAGE,
                          PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::OPERATION, 0x00U));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::ON_OFF_CONFIG, 0x08U));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_02, 0x01U));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::FREQUENCY_SWITCH, 500U));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VOUT_TRANSITION_RATE, 0xE280U));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_ON, 0xF02DU));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_UV_FAULT_LIMIT, 0xF815U));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_OV_FAULT_LIMIT,
                           linear11FromVolts(14.4f, 0)));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::TON_DELAY, 0xB1ECU));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VOUT_DROOP, 0xD000U));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_20, 0x02U));
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_11,
                          static_cast<uint8_t>(expectedVid(300U))));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VOUT_COMMAND, expectedVid(300U)));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VOUT_MIN, expectedVid(250U)));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VOUT_MAX, expectedVid(350U)));
}

TEST(initialize_applies_phase_count_from_config)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7);
    cfg.phases = 4;
    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_20, 0x03U));
}

TEST(initialize_applies_tps53679_vin_threshold_overrides_from_config)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7);
    cfg.vin_on_voltage = 5250;
    cfg.vin_uv_fault_limit_voltage = 5500;
    cfg.vin_ov_fault_limit_voltage = 7000;

    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_ON, 0xF015U));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_UV_FAULT_LIMIT, 0xF80BU));
    ASSERT_TRUE(hasWrite16(writes, PMVoltageRegulator::TPS536Reg::VIN_OV_FAULT_LIMIT,
                           linear11FromVolts(7.0f, 0)));
}

TEST(initialize_fails_when_vout_droop_readback_not_zero_bin)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    queueDeviceIdRead(bus, 1U, 0x79U);
    queueInitPreClearSnapshot79(bus);
    bus->queueWriteReadResult({0x00U});        // initialize(): startup STATUS_CML
    bus->queueWriteReadResult({0x00U, 0x00U}); // initialize(): MFR_SPECIFIC_13
    bus->queueWriteReadResult(
        {PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // writeEntireConfig(): readPage
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_00 PAGE0
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_00 PAGE1
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_13
    bus->queueWriteReadResult({0x08U, 0xD0U}); // writeEntireConfig(): VOUT_DROOP readback = D008
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_06 read
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_06 readback
    bus->queueWriteReadResult({0x00U});        // writeEntireConfig(): STATUS_CML
    bus->queueWriteReadResult(
        {PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // initialize():
                                                          // cacheVidParametersFromDevice readPage
    bus->queueWriteReadResult({0x01U});                   // initialize(): VOUT_MODE
    bus->queueWriteReadResult({0x08U, 0xE8U});            // initialize(): VOUT_SCALE_LOOP

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_fails_when_mfr_specific_06_dcll_bits_remain_set)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    queueDeviceIdRead(bus, 1U, 0x79U);
    queueInitPreClearSnapshot79(bus);
    bus->queueWriteReadResult({0x00U});        // initialize(): startup STATUS_CML
    bus->queueWriteReadResult({0x00U, 0x00U}); // initialize(): MFR_SPECIFIC_13
    bus->queueWriteReadResult(
        {PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // writeEntireConfig(): readPage
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_00 PAGE0
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_00 PAGE1
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_13
    bus->queueWriteReadResult({0x00U, 0xD0U}); // writeEntireConfig(): VOUT_DROOP readback
    bus->queueWriteReadResult({0x00U, 0x00U}); // writeEntireConfig(): MFR_SPECIFIC_06 read
    bus->queueWriteReadResult(
        {0x00U, 0x01U}); // writeEntireConfig(): MFR_SPECIFIC_06 readback (0x0100 DCLL set)
    bus->queueWriteReadResult({0x00U}); // writeEntireConfig(): STATUS_CML
    bus->queueWriteReadResult(
        {PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // initialize():
                                                          // cacheVidParametersFromDevice readPage
    bus->queueWriteReadResult({0x01U});                   // initialize(): VOUT_MODE
    bus->queueWriteReadResult({0x08U, 0xE8U});            // initialize(): VOUT_SCALE_LOOP

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0"));
    ASSERT_EQ(driver.initialize(), ESP_FAIL);
}

TEST(initialize_without_enable_pin_skips_gpio_setup)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig("i2c0", GPIO_NUM_NC));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 0U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 0U);
}

TEST(set_voltage_rejects_out_of_range)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(200U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setVoltage(400U), ESP_ERR_INVALID_ARG);
}

TEST(set_voltage_writes_vid_and_restores_page)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setVoltage(300U), ESP_OK);
    ASSERT_EQ(driver.getVoltage(), 300U);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 4U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 0U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);
    ASSERT_EQ(writes[writes_before + 1U].data[0], PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05);
    ASSERT_EQ(writes[writes_before + 1U].data[1], 0x03U);
    ASSERT_EQ(writes[writes_before + 2U].data[0], PMVoltageRegulator::TPS536Reg::VOUT_COMMAND);
    ASSERT_EQ(writes[writes_before + 2U].data[1], static_cast<uint8_t>(expectedVid(300U)));
    ASSERT_EQ(writes[writes_before + 3U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 3U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(set_voltage_uses_vout_mode_and_scale_loop_mapping)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    // VOUT_MODE not in {0x01,0x05,0x07} => 10 mV table, base 0.5 V.
    // VOUT_SCALE_LOOP = 0.5 (SLINEAR11 exp=-3, mantissa=4 => 0xE804).
    queueInitSuccess(bus, 1U, 0x00U, 0xE804U);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setVoltage(300U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 4U);
    ASSERT_EQ(writes[writes_before + 2U].data[0], PMVoltageRegulator::TPS536Reg::VOUT_COMMAND);
    // (0.300 / 0.5 - 0.5) / 0.01 + 1 = 11 => VID 0x0B
    ASSERT_EQ(writes[writes_before + 2U].data[1], 0x0BU);
}

TEST(set_voltage_when_enabled_applies_configured_trim)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult(
        {PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A}); // enable()->clearFaults readPage
    test_stubs::gpio::queueGetLevelResult(1);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // setVoltage(): readPage (saved PAGE)
    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});

    ASSERT_EQ(driver.setVoltage(300U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05, 0x03U));
}

TEST(set_voltage_uses_negative_trim_from_config)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.default_trim_steps = -4;
    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setVoltage(300U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 4U);
    ASSERT_EQ(writes[writes_before + 1U].data[0], PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05);
    ASSERT_EQ(writes[writes_before + 1U].data[1], 0x3CU);
}

TEST(set_voltage_trim_steps_writes_register_and_updates_state)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    ASSERT_EQ(driver.setVoltageTrimSteps(-4), ESP_OK);
    ASSERT_EQ(driver.getVoltageTrimSteps(), -4);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05, 0x3CU));
}

TEST(input_over_voltage_limit_reports_the_board_vin_ov_limit)
{
    TestEnv env;

    // The supervisor's input-OV cap, one per input voltage: 7000 mV on a 5 V board, 13500 mV on a
    // 12 V one.
    BoardConfig::VRConfig cfg = makeConfig();
    cfg.vin_ov_fault_limit_voltage = 7000U;
    PMVoltageRegulator::TPS53679Driver from_5v(cfg);
    ASSERT_NEAR(from_5v.getInputOverVoltageLimitV(), 7.0f, 0.001f);

    cfg.vin_ov_fault_limit_voltage = 13500U;
    PMVoltageRegulator::TPS53679Driver from_12v(cfg);
    ASSERT_NEAR(from_12v.getInputOverVoltageLimitV(), 13.5f, 0.001f);

    // Unset: the supervisor keeps its fallback.
    cfg.vin_ov_fault_limit_voltage = 0U;
    PMVoltageRegulator::TPS53679Driver unset(cfg);
    ASSERT_TRUE(unset.getInputOverVoltageLimitV() < 0.0f);
}

TEST(tps53647_trim_steps_are_eight_bit_twos_complement)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // SLUSC39B D5h. The TPS53679 format wrote 0x3C for -4, which this part
    // reads as +60 steps (+300 mV in VR12.0).
    ASSERT_EQ(driver.setVoltageTrimSteps(-4), ESP_OK);
    ASSERT_EQ(driver.getVoltageTrimSteps(), -4);
    ASSERT_TRUE(hasWrite8(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05, 0xFCU));

    ASSERT_EQ(driver.setVoltageTrimSteps(40), ESP_OK);
    ASSERT_TRUE(hasWrite8(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05, 0x28U));

    ASSERT_EQ(driver.setVoltageTrimSteps(-63), ESP_OK);
    ASSERT_TRUE(hasWrite8(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_05, 0xC1U));
}

TEST(set_switching_frequency_writes_register_and_updates_state)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setSwitchingFrequencyKHz(525U), ESP_OK);
    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 550U);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 3U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 0U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);
    ASSERT_EQ(writes[writes_before + 1U].data[0], PMVoltageRegulator::TPS536Reg::FREQUENCY_SWITCH);
    ASSERT_EQ(writes[writes_before + 1U].data[1], 0x26U);
    ASSERT_EQ(writes[writes_before + 1U].data[2], 0x02U);
    ASSERT_EQ(writes[writes_before + 2U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 2U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(set_switching_frequency_tps53647_uses_mfr_specific_12)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Preserve TRISE bits from existing MFR_SPECIFIC_12 value.
    bus->queueWriteReadResult({0x01U}); // TRISE = 0b01
    const size_t writes_before = bus->writeHistory().size();

    ASSERT_EQ(driver.setSwitchingFrequencyKHz(525U), ESP_OK);
    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 550U);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 1U);
    ASSERT_EQ(writes[writes_before + 0U].data.size(), 2U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::MFR_SPECIFIC_12);
    ASSERT_EQ(writes[writes_before + 0U].data[1], 0xA1U); // 550kHz FSW code 0xA, TRISE 0x1
}

TEST(set_switching_frequency_range_reports_expected_limits)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    uint32_t min_khz = 0U;
    uint32_t max_khz = 0U;
    ASSERT_EQ(driver.getSwitchingFrequencyRangeKHz(&min_khz, &max_khz), ESP_OK);
    ASSERT_EQ(min_khz, 300U);
    ASSERT_EQ(max_khz, 1000U);
}

TEST(set_current_limit_rejects_above_max_current)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.max_current = 40000U;
    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setCurrentLimit(50000U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(bus->writeHistory().size(), writes_before);
}

TEST(set_current_limit_writes_linear11_and_restores_page)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setCurrentLimit(30000U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 3U);
    ASSERT_EQ(writes[writes_before + 1U].data[0],
              PMVoltageRegulator::TPS536Reg::IOUT_OC_FAULT_LIMIT);
    ASSERT_EQ(writes[writes_before + 1U].data[1], 0x1EU);
    ASSERT_EQ(writes[writes_before + 1U].data[2], 0x00U);
    ASSERT_EQ(writes[writes_before + 2U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 2U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(enable_retries_gpio_until_high)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    test_stubs::gpio::queueGetLevelResult(0); // enable pre-command control snapshot
    test_stubs::gpio::queueGetLevelResult(0); // enable after OPERATION ON control snapshot
    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(0);
    test_stubs::gpio::queueGetLevelResult(1);

    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_TRUE(driver.isEnabled());
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);

    ASSERT_EQ(test_stubs::gpio::state().reset_pins.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_directions.size(), 1U);
    ASSERT_EQ(test_stubs::gpio::state().set_drive_caps.size(), 2U);
    ASSERT_EQ(test_stubs::gpio::state().set_levels.size(), 4U); // init low + 3 attempts high

    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_TRUE(delays.size() >= 3U);
    ASSERT_EQ(delays[delays.size() - 1U], 1U);
    ASSERT_EQ(delays[delays.size() - 2U], 1U);

    ASSERT_TRUE(hasCommand(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::CLEAR_FAULTS));
}

TEST(enable_fails_when_gpio_stuck_low)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    for (int i = 0; i < 12; i++)
    {
        test_stubs::gpio::queueGetLevelResult(0);
    }

    ASSERT_EQ(driver.enable(), ESP_FAIL);
    ASSERT_FALSE(driver.isEnabled());
}

TEST(set_slew_rate_writes_register_and_updates_state)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.setSlewRateMvPerUs(12.0f), ESP_OK);
    ASSERT_NEAR(driver.getSlewRateMvPerUs(), 10.0f, 0.001f);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 3U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 0U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);
    ASSERT_EQ(writes[writes_before + 1U].data[0],
              PMVoltageRegulator::TPS536Reg::VOUT_TRANSITION_RATE);
    ASSERT_EQ(writes[writes_before + 1U].data[1], 0xA0U);
    ASSERT_EQ(writes[writes_before + 1U].data[2], 0xE0U);
    ASSERT_EQ(writes[writes_before + 2U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 2U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(enable_writes_operation_before_asserting_gpio_enable)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    for (int i = 0; i < 12; i++)
    {
        test_stubs::gpio::queueGetLevelResult(0);
    }

    ASSERT_EQ(driver.enable(), ESP_FAIL);
    ASSERT_FALSE(driver.isEnabled());

    // OPERATION must be written before EN pin assertion is attempted.
    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(hasWrite8(writes, PMVoltageRegulator::TPS536Reg::OPERATION, 0x80U));
}

namespace
{
/// GPIO reads for an enable() whose EN pin goes high on the first attempt.
void queueEnableSucceeds()
{
    test_stubs::gpio::queueGetLevelResult(0); // pre-command control snapshot
    test_stubs::gpio::queueGetLevelResult(0); // after OPERATION ON control snapshot
    test_stubs::gpio::queueGetLevelResult(1); // EN reads back high
}

size_t countWrites(const std::vector<PMHAL::I2CBus::WriteOp> &writes, size_t from, uint8_t reg)
{
    size_t n = 0U;
    for (size_t i = from; i < writes.size(); i++)
    {
        if (!writes[i].data.empty() && writes[i].data[0] == reg)
        {
            n++;
        }
    }
    return n;
}
} // namespace

TEST(enable_reapplies_runtime_voltage_when_it_differs_from_vboot)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    // VBOOT is programmed from default_voltage (300 mV). Periodic maintenance sets
    // the runtime voltage with the rail off and then enables; the part ramps to
    // VBOOT, so the driver has to re-issue the target once the rail is up.
    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.setVoltage(320U), ESP_OK);

    const size_t before = bus->writeHistory().size();
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    queueEnableSucceeds();
    ASSERT_EQ(driver.enable(), ESP_OK);
    ASSERT_EQ(driver.getVoltage(), 320U);

    const auto &writes = bus->writeHistory();
    size_t operation_on = writes.size();
    size_t reapplied = writes.size();
    for (size_t i = before; i < writes.size(); i++)
    {
        const auto &d = writes[i].data;
        if (d.size() == 2U && d[0] == PMVoltageRegulator::TPS536Reg::OPERATION && d[1] == 0x80U)
        {
            operation_on = i;
        }
        if (d.size() == 3U && d[0] == PMVoltageRegulator::TPS536Reg::VOUT_COMMAND &&
            d[1] == static_cast<uint8_t>(expectedVid(320U)) && d[2] == 0x00U)
        {
            reapplied = i;
        }
    }
    ASSERT_TRUE(operation_on < writes.size());
    ASSERT_TRUE(reapplied < writes.size());
    ASSERT_TRUE(reapplied > operation_on);
}

TEST(enable_leaves_vout_command_alone_when_target_matches_vboot)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t before = bus->writeHistory().size();
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    queueEnableSucceeds();
    ASSERT_EQ(driver.enable(), ESP_OK);

    ASSERT_EQ(countWrites(bus->writeHistory(), before, PMVoltageRegulator::TPS536Reg::VOUT_COMMAND),
              0U);
}

TEST(constructor_uses_board_default_switching_frequency)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.default_switching_frequency_khz = 300U;
    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 300U);
    ASSERT_TRUE(
        hasWrite16(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::FREQUENCY_SWITCH, 300U));
}

TEST(constructor_falls_back_to_500_khz_when_board_leaves_frequency_unset)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.default_switching_frequency_khz = 0U;
    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 500U);
    ASSERT_TRUE(
        hasWrite16(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::FREQUENCY_SWITCH, 500U));
}

TEST(initialize_configures_optional_pgood_gpio_monitor)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;

    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &gpio_state = test_stubs::gpio::state();
    ASSERT_TRUE(gpio_state.configs.size() >= 2U);
    const auto &pgood_cfg = gpio_state.configs.back();
    ASSERT_EQ(pgood_cfg.pin_bit_mask, (1ULL << 11U));
    ASSERT_EQ(pgood_cfg.mode, GPIO_MODE_INPUT);
    ASSERT_EQ(pgood_cfg.intr_type, GPIO_INTR_NEGEDGE);
    // AGENTS.md: no non-zero flag mask to gpio_install_isr_service() (PSRAM task stacks).
    ASSERT_EQ(gpio_state.isr_service_flags.size(), 1U);
    ASSERT_EQ(gpio_state.isr_service_flags[0], 0);
    ASSERT_TRUE(!gpio_state.isr_handlers.empty());
    ASSERT_EQ(gpio_state.isr_handlers.back().pin, 11);
    ASSERT_TRUE(!gpio_state.intr_disabled.empty());
    ASSERT_EQ(gpio_state.intr_disabled.back(), 11);
}

TEST(start_enables_optional_pgood_monitor_after_power_good)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    BoardConfig::VRConfig cfg = makeConfig();
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;

    PMVoltageRegulator::TPS53679Driver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(1); // initial PGOOD pin check after monitor start
    ASSERT_EQ(driver.start(), ESP_OK);

    const auto &task_state = test_stubs::freertos::taskState();
    ASSERT_TRUE(!task_state.created_tasks.empty());
    ASSERT_TRUE(!test_stubs::gpio::state().intr_enabled.empty());
    ASSERT_EQ(test_stubs::gpio::state().intr_enabled.back(), 11);
}

TEST(disable_fails_if_gpio_readback_wrong)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    test_stubs::gpio::queueGetLevelResult(1);
    ASSERT_EQ(driver.enable(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(1); // disable expects 0; force mismatch
    ASSERT_EQ(driver.disable(), ESP_FAIL);
    ASSERT_TRUE(driver.isEnabled());
}

TEST(wait_for_power_good_succeeds_after_polling)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B});
    bus->queueWriteReadResult({0x00U, 0x08U}); // PGOOD lost
    bus->queueWriteReadResult({0x00U, 0x00U}); // PGOOD good

    const size_t writes_before = bus->writeHistory().size();
    ASSERT_EQ(driver.waitForPowerGood(20U), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 2U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 0U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);
    ASSERT_EQ(writes[writes_before + 1U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 1U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(wait_for_power_good_times_out)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U, 0x08U});
    bus->queueWriteReadResult({0x00U, 0x08U});
    bus->queueWriteReadResult({0x00U, 0x08U});

    ASSERT_EQ(driver.waitForPowerGood(15U), ESP_ERR_TIMEOUT);

    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_TRUE(delays.size() >= 4U);
    ASSERT_EQ(delays[delays.size() - 1U], 5U);
    ASSERT_EQ(delays[delays.size() - 2U], 5U);
    ASSERT_EQ(delays[delays.size() - 3U], 5U);
}

TEST(tps53647_wait_for_power_good_accepts_the_declared_pgood_pin)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    // nerdqaxe++ wires the TPS53647's VR_RDY (open drain, pulled up) to GPIO11.
    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7, "tps53647");
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;
    auto driver = createTps53647Driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // A plain input: no interrupt, no ISR service (AGENTS.md), no pulls.
    const auto &gpio_state = test_stubs::gpio::state();
    ASSERT_TRUE(!gpio_state.configs.empty());
    const auto &pgood_cfg = gpio_state.configs.back();
    ASSERT_EQ(pgood_cfg.pin_bit_mask, (1ULL << 11U));
    ASSERT_EQ(pgood_cfg.mode, GPIO_MODE_INPUT);
    ASSERT_EQ(pgood_cfg.intr_type, GPIO_INTR_DISABLE);
    ASSERT_EQ(pgood_cfg.pull_up_en, GPIO_PULLUP_DISABLE);
    ASSERT_EQ(pgood_cfg.pull_down_en, GPIO_PULLDOWN_DISABLE);
    ASSERT_TRUE(gpio_state.isr_service_flags.empty());
    ASSERT_TRUE(gpio_state.isr_handlers.empty());

    // The pin says the rail is up: the wait ends without a STATUS_WORD poll, even
    // though PMBus would still report POWER_GOOD# here.
    test_stubs::gpio::queueGetLevelResult(1);
    for (int i = 0; i < 8; i++)
    {
        bus->queueWriteReadResult({0x00U, 0x08U});
    }
    const size_t reads_before = bus->writeReadHistory().size();
    ASSERT_EQ(driver.waitForPowerGood(15U), ESP_OK);
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before);
}

TEST(tps53647_wait_for_power_good_polls_status_word_while_the_pin_is_low)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7, "tps53647");
    cfg.power_good_pin = 11;
    cfg.power_good_active_high = true;
    auto driver = createTps53647Driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);

    test_stubs::gpio::queueGetLevelResult(0);
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD: power good
    const size_t reads_before = bus->writeReadHistory().size();
    ASSERT_EQ(driver.waitForPowerGood(15U), ESP_OK);
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before + 1U);
    ASSERT_EQ(bus->writeReadHistory()[reads_before].write_data[0],
              PMVoltageRegulator::TPS536Reg::STATUS_WORD);
}

TEST(telemetry_batch_prefers_linear_mfr_specific_04)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);

    ASSERT_NEAR(driver.getOutputVoltage(), 0.300f, 0.003f);
    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);
    ASSERT_NEAR(driver.getOutputCurrent(), 12.5f, 0.001f);
    ASSERT_NEAR(driver.getOutputPower(), 104.5f, 0.01f);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
}

TEST(telemetry_getters_share_one_cached_batch)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);
    const size_t reads_before = bus->writeReadHistory().size();

    // The getters share one batch.
    (void)driver.getInputVoltage();
    (void)driver.getOutputVoltage();
    (void)driver.getOutputCurrent();
    (void)driver.getOutputPower();
    (void)driver.getTemperature();
    (void)driver.getStatus();

    // One telemetry batch plus one fault decode, not six independent sequences.
    ASSERT_EQ(bus->writeReadHistory().size(), reads_before + K_BATCH_READS_79 + 3U);
}

TEST(telemetry_batch_selects_page_a_once_and_restores_page)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus, PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
    queueCleanFaultDecode79(bus, PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);

    const size_t writes_before = bus->writeHistory().size();
    ASSERT_NEAR(driver.getInputVoltage(), 12.0f, 0.001f);

    // The batch must open on PAGE A and leave PAGE as it found it. Holding the
    // driver lock across the sequence is what makes this safe against another
    // task selecting a different page mid-read.
    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(writes.size() >= writes_before + 2U);
    ASSERT_EQ(writes[writes_before + 0U].data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(writes[writes_before + 0U].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);

    size_t last_page_write = writes_before;
    for (size_t i = writes_before; i < writes.size(); i++)
    {
        if (!writes[i].data.empty() && writes[i].data[0] == PMVoltageRegulator::TPS536Reg::PAGE)
        {
            last_page_write = i;
        }
    }
    ASSERT_EQ(writes[last_page_write].data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_B);
}

TEST(telemetry_batch_restores_phase_after_iout_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);

    const size_t writes_before = bus->writeHistory().size();
    ASSERT_NEAR(driver.getOutputCurrent(), 12.5f, 0.001f);

    const auto &writes = bus->writeHistory();
    bool saw_total = false;
    bool saw_restore = false;
    for (size_t i = writes_before; i < writes.size(); i++)
    {
        if (writes[i].data.size() < 2U ||
            writes[i].data[0] != PMVoltageRegulator::TPS536Reg::PHASE)
        {
            continue;
        }
        if (writes[i].data[1] == PMVoltageRegulator::TPS536Reg::PHASE_TOTAL_CURRENT)
        {
            saw_total = true;
        }
        else if (writes[i].data[1] == 0x05U)
        {
            saw_restore = true;
        }
    }
    ASSERT_TRUE(saw_total);
    ASSERT_TRUE(saw_restore);
}

TEST(telemetry_cache_expires_and_resamples)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);
    const size_t reads_before = bus->writeReadHistory().size();
    (void)driver.getTemperature();
    const size_t after_first = bus->writeReadHistory().size();
    ASSERT_TRUE(after_first > reads_before);

    // Inside the cache window: no new traffic.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS53679Driver::K_TELEMETRY_CACHE_MS / 2U);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), after_first);

    // Past the window: exactly one more batch.
    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS53679Driver::K_TELEMETRY_CACHE_MS);
    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);
    (void)driver.getTemperature();
    ASSERT_EQ(bus->writeReadHistory().size(), after_first + (after_first - reads_before));
}

TEST(telemetry_rejects_implausible_readings)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    const uint32_t implausible_before = driver.getBusStats().implausible;

    // 0x2864 is exponent +5, mantissa 100 -> 3200 C, far outside the TJ range.
    const uint16_t vout = linear11FromVolts(0.300f, -9);
    const uint16_t pout = linear11FromVolts(104.5f, -1);
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x18U, 0xF8U});
    bus->queueWriteReadResult({static_cast<uint8_t>(vout & 0xFFU), static_cast<uint8_t>(vout >> 8)});
    bus->queueWriteReadResult({0x05U});
    bus->queueWriteReadResult({0x32U, 0xF0U});
    bus->queueWriteReadResult({static_cast<uint8_t>(pout & 0xFFU), static_cast<uint8_t>(pout >> 8)});
    bus->queueWriteReadResult({0x64U, 0x28U}); // 3200 C
    bus->queueWriteReadResult({0x00U, 0x00U});
    queueCleanFaultDecode79(bus);

    hostTickCount() += pdMS_TO_TICKS(PMVoltageRegulator::TPS53679Driver::K_TELEMETRY_CACHE_MS + 1U);

    // The garbage value is counted and discarded; the last good one survives.
    ASSERT_NEAR(driver.getTemperature(), 25.0f, 0.001f);
    ASSERT_EQ(driver.getBusStats().implausible, implausible_before + 1U);
}

TEST(retry_exhaustion_never_writes_clear_faults)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t writes_before = bus->writeHistory().size();
    for (int i = 0; i < 400; i++)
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
                    writes[i].data[0] != PMVoltageRegulator::TPS536Reg::CLEAR_FAULTS);
    }
}

TEST(get_output_voltage_tps53647_reads_vout_vid_directly)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t reads_before = bus->writeReadHistory().size();
    queueTelemetryBatch47(bus);
    queueCleanFaultDecode47(bus);

    ASSERT_NEAR(driver.getOutputVoltage(), 0.300f, 0.001f);

    // Single-channel: the batch does no PAGE traffic at all.
    const auto &reads = bus->writeReadHistory();
    ASSERT_EQ(reads.size(), reads_before + K_BATCH_READS_47 + 1U);
    ASSERT_EQ(reads[reads_before].write_data[0], PMVoltageRegulator::TPS536Reg::READ_VIN);
    ASSERT_EQ(reads[reads_before + 1U].write_data[0], PMVoltageRegulator::TPS536Reg::READ_VOUT);
    ASSERT_FALSE(hasRegisterWrite(bus->writeHistory(), PMVoltageRegulator::TPS536Reg::PAGE));
}

TEST(get_output_power_tps53647_prefers_direct_read_pout)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch47(bus);
    queueCleanFaultDecode47(bus);

    ASSERT_NEAR(driver.getOutputPower(), 104.5f, 0.01f);
}

TEST(get_output_power_tps53647_falls_back_to_voltage_times_current_when_pout_unavailable)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x18U, 0xF8U}); // READ_VIN
    bus->queueWriteReadResult({0x0BU, 0x00U}); // READ_VOUT 0.300 V
    bus->queueWriteReadResult({0x32U, 0xF0U}); // READ_IOUT 12.5 A
    bus->queueWriteReadResult({}, ESP_FAIL);   // READ_POUT unavailable
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE_1
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD
    queueCleanFaultDecode47(bus);

    // Derived from the same sample rather than from two fresh reads.
    ASSERT_NEAR(driver.getOutputPower(), 3.75f, 0.01f);
}

TEST(telemetry_returns_negative_on_read_error)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Every register in the batch fails, so the sample is not valid at all.
    for (int i = 0; i < 40; i++)
    {
        bus->queueWriteReadResult({}, ESP_FAIL);
    }
    ASSERT_TRUE(driver.getOutputVoltage() < 0.0f);
    ASSERT_TRUE(driver.getOutputCurrent() < 0.0f);
    ASSERT_TRUE(driver.getTemperature() < 0.0f);
}

TEST(get_status_maps_fault_summary_bits)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // POWER_GOOD# only counts as a fault once the output is on.
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage during enable()
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x06U, 0xC8U}); // STATUS_WORD (PAGE A)
    bus->queueWriteReadResult({0xF0U});        // STATUS_VOUT
    bus->queueWriteReadResult({0xA0U});        // STATUS_IOUT
    bus->queueWriteReadResult({0xC0U});        // STATUS_TEMPERATURE
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE B, ignored)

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

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage during enable()
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x00U, 0x88U}); // STATUS_WORD (PAGE A): VOUT + POWER_GOOD#
    bus->queueWriteReadResult({0x40U});        // STATUS_VOUT: OV warning only
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE B)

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

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage during enable()
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x00U, 0x80U}); // STATUS_WORD (PAGE A): VOUT summary only
    bus->queueWriteReadResult({0x20U});        // STATUS_VOUT: UV warning only
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE B)

    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) == 0U);
}

TEST(get_status_sets_comm_fault_when_status_word_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    for (int i = 0; i < 40; i++)
    {
        bus->queueWriteReadResult({}, ESP_FAIL);
    }

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) != 0U);
}

TEST(get_status_ignores_faults_on_page_b)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE A clean)
    bus->queueWriteReadResult({0x06U, 0xC8U}); // STATUS_WORD (PAGE B fault summary)
    bus->queueWriteReadResult({0xF0U});        // STATUS_VOUT
    bus->queueWriteReadResult({0xA0U});        // STATUS_IOUT
    bus->queueWriteReadResult({0xC0U});        // STATUS_TEMPERATURE

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);
    ASSERT_EQ(driver.getFaults(), 0U);
}

TEST(get_status_ignores_power_good_while_output_off)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // What the hardware reports between initialize() and start(): OFF plus
    // POWER_GOOD# on both pages. The physical UI polls in that window, and a
    // FAULTED status here makes start() refuse to run.
    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x40U, 0x08U}); // STATUS_WORD 0x0840 (PAGE A)
    bus->queueWriteReadResult({0x40U, 0x08U}); // STATUS_WORD 0x0840 (PAGE B)

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);
    ASSERT_EQ(driver.getFaults(), 0U);
}

TEST(get_status_ignores_page_b_power_good_while_a_enabled)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    queueEnableSucceeds();
    ASSERT_EQ(driver.enable(), ESP_OK);

    // A TPS53679 with PAGE B held off reports it on every refresh: PAGE A clean, PAGE B with OFF +
    // POWER_GOOD# + CML (0x0842). PAGE B is off on purpose, so its POWER_GOOD# must not reach the
    // state.
    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE A clean)
    bus->queueWriteReadResult({0x42U, 0x08U}); // STATUS_WORD 0x0842 (PAGE B)

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
    ASSERT_EQ(driver.getFaults(), 0U);
}

TEST(get_status_still_flags_page_a_power_good_loss_while_enabled)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    queueEnableSucceeds();
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x00U, 0x08U}); // STATUS_WORD 0x0800 (PAGE A lost PGOOD)
    bus->queueWriteReadResult({0x42U, 0x08U}); // STATUS_WORD 0x0842 (PAGE B)

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) != 0U);
}

TEST(telemetry_before_initialize_touches_no_bus_and_sets_no_fault)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());

    ASSERT_TRUE(driver.getTemperature() < 0.0f);
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::UNINITIALIZED);
    ASSERT_EQ(driver.getFaults(), 0U);
    ASSERT_EQ(bus->writeReadHistory().size(), 0U);
    ASSERT_EQ(bus->writeHistory().size(), 0U);
}

TEST(tps53647_enable_reapplies_runtime_voltage_when_it_differs_from_vboot)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    // VBOOT is programmed from default_voltage (300 mV); a voltage set with the
    // rail off does not survive the ramp to VBOOT on enable.
    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    const size_t before_set = bus->writeHistory().size();
    ASSERT_EQ(driver.setVoltage(320U), ESP_OK);
    ASSERT_EQ(countWrites(bus->writeHistory(), before_set,
                          PMVoltageRegulator::TPS536Reg::VOUT_COMMAND),
              1U);
    std::vector<uint8_t> set_write;
    for (size_t i = before_set; i < bus->writeHistory().size(); i++)
    {
        if (bus->writeHistory()[i].data[0] == PMVoltageRegulator::TPS536Reg::VOUT_COMMAND)
        {
            set_write = bus->writeHistory()[i].data;
        }
    }

    const size_t before = bus->writeHistory().size();
    ASSERT_EQ(driver.enable(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(countWrites(writes, before, PMVoltageRegulator::TPS536Reg::VOUT_COMMAND), 1U);
    for (size_t i = before; i < writes.size(); i++)
    {
        if (writes[i].data[0] == PMVoltageRegulator::TPS536Reg::VOUT_COMMAND)
        {
            ASSERT_TRUE(writes[i].data == set_write);
        }
    }
}

TEST(tps53647_enable_leaves_vout_command_alone_when_target_matches_vboot)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const size_t before = bus->writeHistory().size();
    ASSERT_EQ(driver.enable(), ESP_OK);

    ASSERT_EQ(countWrites(bus->writeHistory(), before, PMVoltageRegulator::TPS536Reg::VOUT_COMMAND),
              0U);
}

TEST(tps53647_constructor_uses_board_default_switching_frequency)
{
    TestEnv env;

    BoardConfig::VRConfig cfg = makeConfig("i2c0", 7, "tps53647");
    cfg.default_switching_frequency_khz = 600U;
    auto driver = createTps53647Driver(cfg);
    ASSERT_EQ(driver.getSwitchingFrequencyKHz(), 600U);

    cfg.default_switching_frequency_khz = 0U;
    auto fallback = createTps53647Driver(cfg);
    ASSERT_EQ(fallback.getSwitchingFrequencyKHz(), 500U);
}

TEST(tps53647_get_status_ignores_power_good_while_output_off)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // Between initialize() and start() the part reports OFF plus POWER_GOOD#.
    queueTelemetryBatch47(bus);
    bus->queueWriteReadResult({0x40U, 0x08U}); // STATUS_WORD 0x0840

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::READY);
    ASSERT_EQ(driver.getFaults(), 0U);
}

TEST(tps53647_get_status_flags_power_good_loss_while_enabled)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch47(bus);
    bus->queueWriteReadResult({0x00U, 0x08U}); // STATUS_WORD 0x0800 (lost PGOOD)

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) != 0U);
}

TEST(tps53647_get_status_does_not_count_a_latched_ov_warning_as_over_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch47(bus);
    bus->queueWriteReadResult({0x00U, 0x88U}); // STATUS_WORD 0x8800: VOUT + PGOOD#
    bus->queueWriteReadResult({0x40U});        // STATUS_VOUT: OV warning only

    const uint16_t faults = driver.getFaults();
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST)) !=
                0U);
    ASSERT_TRUE((faults & static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE)) == 0U);
}

TEST(tps53647_get_status_does_not_count_a_latched_uv_warning_as_under_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch47(bus);
    bus->queueWriteReadResult({0x00U, 0x80U}); // STATUS_WORD 0x8000: VOUT summary only
    bus->queueWriteReadResult({0x20U});        // STATUS_VOUT: UV warning only

    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::UNDER_VOLTAGE)) == 0U);
}

TEST(tps53647_get_status_ignores_a_latched_cml_bit_on_a_healthy_bus)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // STATUS_WORD bit 1 (CML) with STATUS_CML IV_CMD latched from some earlier
    // transaction. The bus is fine now, so it is history, not a communication
    // fault: the SiC450, TPS546 and TPS53679 drivers gate it the same way.
    queueTelemetryBatch47(bus);
    const size_t reads_before = bus->writeReadHistory().size();
    bus->queueWriteReadResult({0x02U, 0x00U}); // STATUS_WORD 0x0002 (CML)
    bus->queueWriteReadResult({0x80U});        // STATUS_CML, if anyone reads it

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
    ASSERT_EQ(driver.getFaults(), 0U);
    const auto &reads = bus->writeReadHistory();
    for (size_t i = reads_before; i < reads.size(); i++)
    {
        ASSERT_TRUE(reads[i].write_data[0] != PMVoltageRegulator::TPS536Reg::STATUS_CML);
    }
}

TEST(tps53647_get_status_reports_cml_after_a_recent_transport_failure)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess47(bus, 0x01F0U, 0x01U);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.enable(), ESP_OK);

    // READ_VIN times out on all three attempts (a real transport failure), then
    // the driver's one diagnostic STATUS_CML capture; the rest of the batch works.
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({0x80U});        // STATUS_CML capture
    bus->queueWriteReadResult({0x0BU, 0x00U}); // READ_VOUT
    bus->queueWriteReadResult({0x32U, 0xF0U}); // READ_IOUT
    bus->queueWriteReadResult({0x00U, 0x00U}); // READ_POUT
    bus->queueWriteReadResult({0x32U, 0xF8U}); // READ_TEMPERATURE_1
    bus->queueWriteReadResult({0x02U, 0x00U}); // STATUS_WORD (telemetry pass)
    bus->queueWriteReadResult({0x02U, 0x00U}); // STATUS_WORD 0x0002 (fault decode)
    bus->queueWriteReadResult({0x80U});        // STATUS_CML

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);
    ASSERT_TRUE((driver.getFaults() &
                 static_cast<uint16_t>(PMVoltageRegulator::VRFault::COMMUNICATION)) != 0U);
}

TEST(tps53647_telemetry_before_initialize_touches_no_bus_and_sets_no_fault)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    auto driver = createTps53647Driver(makeConfig("i2c0", 7, "tps53647"));

    ASSERT_TRUE(driver.getTemperature() < 0.0f);
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::UNINITIALIZED);
    ASSERT_EQ(driver.getFaults(), 0U);
    ASSERT_EQ(bus->writeReadHistory().size(), 0U);
    ASSERT_EQ(bus->writeHistory().size(), 0U);
}

TEST(clear_faults_resets_fault_state_and_status)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U}); // clearFaults readPage during enable()
    ASSERT_EQ(driver.enable(), ESP_OK);

    queueTelemetryBatch79(bus);
    bus->queueWriteReadResult({0x00U});        // fault decode readPage
    bus->queueWriteReadResult({0x06U, 0xC8U}); // STATUS_WORD (PAGE A)
    bus->queueWriteReadResult({0xF0U});        // STATUS_VOUT
    bus->queueWriteReadResult({0xA0U});        // STATUS_IOUT
    bus->queueWriteReadResult({0xC0U});        // STATUS_TEMPERATURE
    bus->queueWriteReadResult({0x00U, 0x00U}); // STATUS_WORD (PAGE B, ignored)
    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::FAULTED);

    // clearFaults() invalidates the cache, so the next read resamples.
    bus->queueWriteReadResult({0x00U}); // clearFaults readPage
    queueTelemetryBatch79(bus);
    queueCleanFaultDecode79(bus);
    ASSERT_EQ(driver.clearFaults(), ESP_OK);
    ASSERT_FALSE(driver.isFaulted());
    ASSERT_EQ(driver.getFaults(), 0U);

    ASSERT_EQ(driver.getStatus(), PMVoltageRegulator::VRStatus::ENABLED);
}

TEST(clear_faults_propagates_command_error)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // readPage succeeds, setPage(BOTH) succeeds, CLEAR_FAULTS command fails.
    bus->queueWriteReadResult({PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A});
    bus->queueWriteResult(ESP_OK);
    bus->queueWriteResult(ESP_FAIL);

    ASSERT_EQ(driver.clearFaults(), ESP_FAIL);
}

TEST(start_requires_ready_state)
{
    TestEnv env;
    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.start(), ESP_ERR_INVALID_STATE);
}

TEST(start_and_stop_lifecycle)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    bus->queueWriteReadResult({0x00U}); // clearFaults readPage during start()->enable()
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());
    ASSERT_TRUE(driver.isEnabled());

    ASSERT_EQ(driver.stop(), ESP_OK);
    ASSERT_FALSE(driver.isRunning());
    ASSERT_FALSE(driver.isEnabled());

    const auto &write = lastWrite(bus);
    ASSERT_EQ(write.data.size(), 2U);
    ASSERT_EQ(write.data[0], PMVoltageRegulator::TPS536Reg::PAGE);
    ASSERT_EQ(write.data[1], PMVoltageRegulator::TPS536Reg::PAGE_CHANNEL_A);
}

TEST(start_fails_when_enable_pin_stuck_low)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueInitSuccess(bus);

    PMVoltageRegulator::TPS53679Driver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // start() -> enable() -> clearFaults(readPage), control snapshots, then setEnablePin retries.
    bus->queueWriteReadResult({0x00U});
    for (int i = 0; i < 12; i++)
    {
        test_stubs::gpio::queueGetLevelResult(0);
    }

    ASSERT_EQ(driver.start(), ESP_FAIL);
    ASSERT_FALSE(driver.isRunning());
    ASSERT_FALSE(driver.isEnabled());
}

PM_HOST_TEST_MAIN()
