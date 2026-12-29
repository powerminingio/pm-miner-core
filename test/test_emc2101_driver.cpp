// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_emc2101_driver.cpp
 * @brief Host-based tests for EMC2101 combo temperature/fan driver behavior
 *
 * The two things pinned hardest here fail silently on hardware: the ALERT/TACH pin must be switched
 * to tachometer input at init (CONFIGURATION 0x03h bit 2), without disturbing the DAC bit in the
 * same register, or fan RPM reads 0 forever; and FAN_SETTING full scale is 2 x PWM_F rather than
 * the register's 6-bit ceiling, so a 0..63 duty mapping overdrives every commanded percentage.
 */

#include "thermal/emc2101/emc2101_driver.h"
#include "pm_hal/i2c_bus.h"
#include <cstdint>
#include <cstdio>

#include <cstring>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;

namespace
{

// Register addresses under test, named locally so the expectations read explicitly.
constexpr uint8_t REG_CONFIGURATION = 0x03U;
constexpr uint8_t REG_CONVERSION_RATE = 0x04U;
constexpr uint8_t REG_FAN_CONFIG = 0x4AU;
constexpr uint8_t REG_FAN_SPIN_UP = 0x4BU;
constexpr uint8_t REG_FAN_SETTING = 0x4CU;

/// POR default of the PWM Frequency register: 0x17 (23), so full scale is 46.
constexpr uint8_t PWM_FREQ_DEFAULT = 0x17U;
/// The value the datasheet recommends for maximum resolution: 0x1F (31), full scale 62.
constexpr uint8_t PWM_FREQ_MAX_RES = 0x1FU;

BoardConfig::TempSensorConfig makeTempConfig()
{
    BoardConfig::TempSensorConfig cfg = {};
    cfg.platform = "emc2101";
    cfg.name = "asic_temp";
    cfg.zone = "asic";
    cfg.i2c_bus = "i2c0";
    cfg.i2c_address = 0x4CU;
    cfg.update_interval = 1000U;
    return cfg;
}

BoardConfig::FanConfig makeFanConfig()
{
    BoardConfig::FanConfig cfg = {};
    cfg.platform = "emc2101";
    cfg.name = "main_fan";
    cfg.i2c_bus = "i2c0";
    cfg.i2c_address = 0x4CU;
    cfg.pwm_channel = 0U;
    cfg.default_speed = 50U;
    cfg.min_speed = 50U;
    cfg.max_speed = 100U;
    cfg.pwm_pin = GPIO_NUM_NC;
    cfg.tach_pin = GPIO_NUM_NC;
    cfg.tach_pin_2 = GPIO_NUM_NC;
    return cfg;
}

/**
 * @brief Queue the reads a combo (temp+fan) initialize() performs, in order.
 *
 * verifyChipId reads PRODUCT_ID then MANUFACTURER_ID; configureChip then reads
 * CONFIGURATION (for the ALT_TCH read-modify-write) and PWM_FREQ (for the duty scale).
 */
void queueComboInit(PMHAL::I2CBus *bus, uint8_t config_before = 0x00U,
                    uint8_t pwm_f = PWM_FREQ_DEFAULT)
{
    bus->queueWriteReadResult({PMThermal::EMC2101ID::PRODUCT_ID});
    bus->queueWriteReadResult({PMThermal::EMC2101ID::MANUFACTURER_ID});
    bus->queueWriteReadResult({config_before});
    bus->queueWriteReadResult({pwm_f});
}

/// Most recent value written to @p reg, or throw if it was never written. Scans backwards
/// because start() already writes FAN_SETTING once, and callers mean "the latest".
uint8_t writtenValue(const PMHAL::I2CBus *bus, uint8_t reg)
{
    const auto &writes = bus->writeHistory();
    for (auto it = writes.rbegin(); it != writes.rend(); ++it)
    {
        if (it->data.size() == 2U && it->data[0] == reg)
        {
            return it->data[1];
        }
    }
    fprintf(stderr, "  FAIL: register 0x%02X was never written\n", reg);
    throw 1;
}

bool wasWritten(const PMHAL::I2CBus *bus, uint8_t reg)
{
    for (const auto &op : bus->writeHistory())
    {
        if (op.data.size() == 2U && op.data[0] == reg)
        {
            return true;
        }
    }
    return false;
}

/// Queue a tachometer reading; the driver reads TACH_LSB first, then TACH_MSB.
void queueTach(PMHAL::I2CBus *bus, uint16_t tach_count)
{
    bus->queueWriteReadResult({static_cast<uint8_t>(tach_count & 0xFFU)});
    bus->queueWriteReadResult({static_cast<uint8_t>((tach_count >> 8) & 0xFFU)});
}

PMThermal::EMC2101Driver *makeStartedCombo(PMHAL::I2CBus *bus, uint8_t pwm_f = PWM_FREQ_DEFAULT)
{
    queueComboInit(bus, 0x00U, pwm_f);
    auto *driver = new PMThermal::EMC2101Driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver->initialize(), ESP_OK);
    ASSERT_EQ(driver->start(), ESP_OK);
    return driver;
}

} // namespace

// ============================================================================
// Tachometer input enable -- the fan-RPM-reads-zero bug
// ============================================================================

TEST(initialize_enables_the_tachometer_input)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // ALT_TCH set: the ALERT/TACH pin is now a high-impedance tachometer input.
    ASSERT_EQ(writtenValue(bus, REG_CONFIGURATION), 0x04U);
}

// A blind write would clobber bit 4 (DAC), switching the FAN pin from PWM to an analog
// DAC output and breaking fan control outright.
TEST(tachometer_enable_preserves_other_configuration_bits)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus, 0x18U); // DAC (bit 4) and DIS_TO (bit 3) already set

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(writtenValue(bus, REG_CONFIGURATION), 0x1CU); // 0x18 | 0x04
}

TEST(tachometer_enable_is_idempotent)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus, 0x04U); // already enabled

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(writtenValue(bus, REG_CONFIGURATION), 0x04U);
}

TEST(fan_config_selects_direct_drive_and_not_dac)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // PROG (bit 5) only: bypass the look-up table so FAN_SETTING drives the output.
    // POLARITY stays 0, which is what a 10k ALERT/TACH pull-up selects on the -R part.
    ASSERT_EQ(writtenValue(bus, REG_FAN_CONFIG), 0x20U);
}

// A temperature-only instantiation shares the pin with nothing, so it must not take the
// ALERT output away from a board that relies on it.
TEST(temp_only_configuration_leaves_the_alert_pin_alone)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({PMThermal::EMC2101ID::PRODUCT_ID});
    bus->queueWriteReadResult({PMThermal::EMC2101ID::MANUFACTURER_ID});

    PMThermal::EMC2101Driver driver(makeTempConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_TRUE(wasWritten(bus, REG_CONVERSION_RATE));
    ASSERT_FALSE(wasWritten(bus, REG_CONFIGURATION));
    ASSERT_FALSE(wasWritten(bus, REG_FAN_CONFIG));
    ASSERT_FALSE(wasWritten(bus, REG_FAN_SPIN_UP));
}

// ============================================================================
// Spin-up routine -- the 100 % kick on every cold boot
// ============================================================================

// The POR spin-up value (3Fh) drives the fan at 100 % for up to 3.2 s whenever FAN_SETTING
// leaves 00h, which is exactly what start()'s first duty write does after power-on.
TEST(initialize_bypasses_the_spin_up_routine)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(writtenValue(bus, REG_FAN_SPIN_UP), 0x00U); // SPIN_TIME 000b: bypassed
}

TEST(spin_up_is_bypassed_before_the_first_duty_write)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    const auto &writes = bus->writeHistory();
    size_t spin_up_at = writes.size();
    size_t first_duty_at = writes.size();
    for (size_t i = 0U; i < writes.size(); ++i)
    {
        if (writes[i].data.size() != 2U)
        {
            continue;
        }
        if ((writes[i].data[0] == REG_FAN_SPIN_UP) && (spin_up_at == writes.size()))
        {
            spin_up_at = i;
        }
        if ((writes[i].data[0] == REG_FAN_SETTING) && (first_duty_at == writes.size()))
        {
            first_duty_at = i;
        }
    }
    delete driver;

    ASSERT_TRUE(first_duty_at < writes.size()); // start() did write a duty
    ASSERT_TRUE(spin_up_at < first_duty_at);
}

TEST(initialize_fails_when_the_spin_up_write_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);
    bus->queueWriteResult(ESP_OK);          // CONVERSION_RATE
    bus->queueWriteResult(ESP_OK);          // FAN_CONFIG
    bus->queueWriteResult(ESP_ERR_TIMEOUT); // FAN_SPIN_UP

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
    ASSERT_EQ(bus->writeHistory().back().data[0], REG_FAN_SPIN_UP);
    ASSERT_FALSE(wasWritten(bus, REG_FAN_SETTING)); // no duty after a failed init
}

TEST(initialize_fails_when_the_configuration_read_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({PMThermal::EMC2101ID::PRODUCT_ID});
    bus->queueWriteReadResult({PMThermal::EMC2101ID::MANUFACTURER_ID});
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

// ============================================================================
// RPM decode
// ============================================================================

TEST(get_rpm_decodes_the_tach_count)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    queueTach(bus, 1000U); // 5400000 / 1000
    ASSERT_EQ(driver->getRPM(), 5400U);

    queueTach(bus, 900U); // 5400000 / 900
    ASSERT_EQ(driver->getRPM(), 6000U);

    delete driver;
}

TEST(get_rpm_reports_zero_for_a_disconnected_fan)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    queueTach(bus, 0xFFFFU); // TACH reset value / no fan detected
    ASSERT_EQ(driver->getRPM(), 0U);

    queueTach(bus, 0x0000U);
    ASSERT_EQ(driver->getRPM(), 0U);

    delete driver;
}

TEST(get_rpm_reports_zero_on_a_transport_error)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT); // LSB read fails
    ASSERT_EQ(driver->getRPM(), 0U);

    bus->queueWriteReadResult({0xE8U});
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT); // MSB read fails
    ASSERT_EQ(driver->getRPM(), 0U);

    delete driver;
}

TEST(get_rpm_reports_zero_before_start)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(driver.getRPM(), 0U);
    ASSERT_FALSE(driver.isPresent());
    ASSERT_FALSE(driver.isStalled());
}

TEST(presence_and_stall_track_the_tach_reading)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    queueTach(bus, 0xFFFFU);
    ASSERT_FALSE(driver->isPresent());

    queueTach(bus, 1000U);
    ASSERT_TRUE(driver->isPresent());

    // Commanded to spin (start() applied the 50% default) but barely turning.
    queueTach(bus, 0xF000U); // 5400000 / 61440 = 87 RPM
    ASSERT_TRUE(driver->isStalled());

    queueTach(bus, 1000U); // 5400 RPM
    ASSERT_FALSE(driver->isStalled());

    delete driver;
}

TEST(get_status_reports_the_fan_snapshot)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    PMThermal::FanStatus status = {};
    queueTach(bus, 1000U); // getRPM()
    queueTach(bus, 1000U); // isStalled()
    queueTach(bus, 1000U); // isPresent()
    ASSERT_EQ(driver->getStatus(&status), ESP_OK);
    ASSERT_EQ(status.rpm, 5400U);
    ASSERT_EQ(status.speed_percent, 50U);
    ASSERT_FALSE(status.stalled);
    ASSERT_TRUE(status.present);

    ASSERT_EQ(driver->getStatus(nullptr), ESP_ERR_INVALID_ARG);

    delete driver;
}

// ============================================================================
// Duty cycle full scale -- FAN_SETTING is scaled by 2 x PWM_F, not by 63
// ============================================================================

TEST(set_speed_scales_against_the_por_pwm_frequency)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    // PWM_F 0x17 (23) -> full scale 46. The old 0..63 mapping wrote 31 for 50%, which is
    // 31/46 = 67% duty on the real part.
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus, PWM_FREQ_DEFAULT);

    ASSERT_EQ(driver->setSpeed(50U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 23U);

    ASSERT_EQ(driver->setSpeed(100U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 46U);

    ASSERT_EQ(driver->setSpeed(0U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 0U);

    delete driver;
}

TEST(set_speed_scales_against_a_reprogrammed_pwm_frequency)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    // PWM_F 0x1F (31) -> full scale 62, the datasheet's maximum-resolution setting.
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus, PWM_FREQ_MAX_RES);

    ASSERT_EQ(driver->setSpeed(50U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 31U);

    ASSERT_EQ(driver->setSpeed(100U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 62U);

    delete driver;
}

// A PWM_F of 0 would make the duty ratio undefined; fall back to the register ceiling
// rather than dividing by zero or writing 0 for every speed.
TEST(zero_pwm_frequency_falls_back_to_the_register_ceiling)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus, 0x00U);

    ASSERT_EQ(driver->setSpeed(100U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 63U);

    delete driver;
}

// Only the low 5 bits of 0x4D are PWM_F, and 2 x PWM_F can exceed the 6-bit FAN_SETTING.
TEST(pwm_frequency_is_masked_and_clamped)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    // 0xF7: the high bits are not part of PWM_F, so this is still 0x17 (23) -> 46.
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus, 0xF7U);

    ASSERT_EQ(driver->setSpeed(100U), ESP_OK);
    ASSERT_EQ(writtenValue(bus, REG_FAN_SETTING), 46U);

    delete driver;
}

TEST(set_speed_rejects_out_of_range_percentages)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    ASSERT_EQ(driver->setSpeed(101U), ESP_ERR_INVALID_ARG);

    delete driver;
}

TEST(get_speed_returns_the_commanded_percentage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    PMThermal::EMC2101Driver *driver = makeStartedCombo(bus);

    ASSERT_EQ(driver->getSpeed(), 50U); // start() applied default_speed
    ASSERT_EQ(driver->setSpeed(75U), ESP_OK);
    ASSERT_EQ(driver->getSpeed(), 75U);

    delete driver;
}

// ============================================================================
// Fan naming: the component identity and the fan's own name differ on a combo part
// ============================================================================

TEST(combo_driver_reports_the_board_fan_name)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    queueComboInit(bus);

    PMThermal::EMC2101Driver driver(makeTempConfig(), makeFanConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    // getName() stays the registry identity, which for a combo part is the temp sensor.
    ASSERT_STREQ(driver.getName(), "asic_temp");
    // Fan telemetry must not be labelled with the temperature sensor's name.
    ASSERT_STREQ(driver.getFanName(), "main_fan");
}

TEST(fan_only_driver_reports_the_same_name_either_way)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::EMC2101Driver driver(makeFanConfig());
    ASSERT_STREQ(driver.getName(), "main_fan");
    ASSERT_STREQ(driver.getFanName(), "main_fan");
}

TEST(temp_only_driver_falls_back_to_the_component_name)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    PMThermal::EMC2101Driver driver(makeTempConfig());
    ASSERT_STREQ(driver.getName(), "asic_temp");
    ASSERT_STREQ(driver.getFanName(), "asic_temp");
}

PM_HOST_TEST_MAIN()
