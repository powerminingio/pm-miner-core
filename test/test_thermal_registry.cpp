// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_thermal_registry.cpp
 * @brief Host tests for the thermal device factories' facet decisions
 *
 * Each driver's factory owns the facet shape per configuration, and these tests pin the rules -
 * above all that a fan-only EMC2101 never exposes its sensor facet (an absent external diode reads
 * invalid and would trip the all-sensors fail-safe).
 */

#include "thermal/thermal_registry.h"
#include "host_test.h"

namespace
{

BoardConfig::TempSensorConfig makeSensorConfig(const char *platform, const char *name)
{
    BoardConfig::TempSensorConfig cfg = {};
    cfg.platform = platform;
    cfg.name = name;
    cfg.zone = "asic";
    cfg.i2c_bus = "i2c0";
    cfg.i2c_address = 0x4CU;
    cfg.update_interval = 1000U;
    return cfg;
}

BoardConfig::FanConfig makeFanConfig(const char *platform, const char *name)
{
    BoardConfig::FanConfig cfg = {};
    cfg.platform = platform;
    cfg.name = name;
    cfg.i2c_bus = "i2c0";
    cfg.i2c_address = 0x4CU;
    cfg.default_speed = 50U;
    cfg.min_speed = 20U;
    cfg.max_speed = 100U;
    cfg.pwm_pin = GPIO_NUM_NC;
    cfg.tach_pin = GPIO_NUM_NC;
    cfg.tach_pin_2 = GPIO_NUM_NC;
    return cfg;
}

} // namespace

TEST(unknown_platform_returns_empty_facets)
{
    BoardConfig::ThermalDeviceConfig cfg = {};
    cfg.platform = "no_such_chip";
    auto facets = PMThermal::ThermalRegistry::instance().createDriver("no_such_chip", cfg);
    ASSERT_TRUE(facets.component == nullptr);
    ASSERT_TRUE(facets.sensor == nullptr);
    ASSERT_TRUE(facets.fan == nullptr);
}

TEST(tmp1075_is_sensor_only)
{
    static const BoardConfig::TempSensorConfig sensor = makeSensorConfig("tmp1075", "board_temp");
    BoardConfig::ThermalDeviceConfig cfg = {"tmp1075", &sensor, nullptr};
    auto facets = PMThermal::ThermalRegistry::instance().createDriver("tmp1075", cfg);
    ASSERT_TRUE(facets.component != nullptr);
    ASSERT_TRUE(facets.sensor != nullptr);
    ASSERT_TRUE(facets.fan == nullptr);

    // A tmp1075 row without a sensor config is malformed.
    BoardConfig::ThermalDeviceConfig bad = {"tmp1075", nullptr, nullptr};
    auto empty = PMThermal::ThermalRegistry::instance().createDriver("tmp1075", bad);
    ASSERT_TRUE(empty.component == nullptr);
}

TEST(emc2101_combo_exposes_both_facets_from_one_device)
{
    static const BoardConfig::TempSensorConfig sensor = makeSensorConfig("emc2101", "asic_temp");
    static const BoardConfig::FanConfig fan = makeFanConfig("emc2101", "main_fan");
    BoardConfig::ThermalDeviceConfig cfg = {"emc2101", &sensor, &fan};
    auto facets = PMThermal::ThermalRegistry::instance().createDriver("emc2101", cfg);
    ASSERT_TRUE(facets.component != nullptr);
    ASSERT_TRUE(facets.sensor != nullptr);
    ASSERT_TRUE(facets.fan != nullptr);
}

TEST(emc2101_sensor_only_still_exposes_its_fan)
{
    // The part always drives a fan; createThermal() always called addFan()
    // for a sensor-configured EMC2101, with or without a fan entry.
    static const BoardConfig::TempSensorConfig sensor = makeSensorConfig("emc2101", "asic_temp2");
    BoardConfig::ThermalDeviceConfig cfg = {"emc2101", &sensor, nullptr};
    auto facets = PMThermal::ThermalRegistry::instance().createDriver("emc2101", cfg);
    ASSERT_TRUE(facets.component != nullptr);
    ASSERT_TRUE(facets.sensor != nullptr);
    ASSERT_TRUE(facets.fan != nullptr);
}

TEST(emc2101_fan_only_never_exposes_a_sensor)
{
    static const BoardConfig::FanConfig fan = makeFanConfig("emc2101", "fan_only");
    BoardConfig::ThermalDeviceConfig cfg = {"emc2101", nullptr, &fan};
    auto facets = PMThermal::ThermalRegistry::instance().createDriver("emc2101", cfg);
    ASSERT_TRUE(facets.component != nullptr);
    ASSERT_TRUE(facets.sensor == nullptr);
    ASSERT_TRUE(facets.fan != nullptr);
}

TEST(pwm_and_emc2302_are_fan_only)
{
    static const BoardConfig::FanConfig pwm_fan = makeFanConfig("pwm", "pwm_fan");
    BoardConfig::ThermalDeviceConfig pwm_cfg = {"pwm", nullptr, &pwm_fan};
    auto pwm_facets = PMThermal::ThermalRegistry::instance().createDriver("pwm", pwm_cfg);
    ASSERT_TRUE(pwm_facets.component != nullptr);
    ASSERT_TRUE(pwm_facets.sensor == nullptr);
    ASSERT_TRUE(pwm_facets.fan != nullptr);

    static const BoardConfig::FanConfig emc_fan = makeFanConfig("emc2302", "case_fan");
    BoardConfig::ThermalDeviceConfig emc_cfg = {"emc2302", nullptr, &emc_fan};
    auto emc_facets = PMThermal::ThermalRegistry::instance().createDriver("emc2302", emc_cfg);
    ASSERT_TRUE(emc_facets.component != nullptr);
    ASSERT_TRUE(emc_facets.sensor == nullptr);
    ASSERT_TRUE(emc_facets.fan != nullptr);
}

PM_HOST_TEST_MAIN()
