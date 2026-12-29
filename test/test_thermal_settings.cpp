// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_thermal_settings.cpp
 * @brief Host tests for PMThermal's persisted settings
 *
 * Boot (system_init) and the gateway share the thermal NVS keys, the per-zone key scheme and the
 * load/repair rules. The keys are on devices in use, so the strings are pinned here.
 */

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "host_test.h"
#include "nvs.h"
#include "thermal/thermal_settings.h"

#include <cstring>

namespace
{

BoardConfig::FanConfig g_fans[2] = {};
size_t g_fan_count = 0U;
BoardConfig::ThermalPidConfig g_pid = {};
bool g_has_pid = false;

PMCore::ConfigManager &cfg()
{
    return PMCore::ConfigManager::instance();
}

/// Two fans (min 30/25, max 90/100 -> board 30..90) and a board PID.
void fresh()
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
    g_fans[0] = {};
    g_fans[0].min_speed = 30U;
    g_fans[0].max_speed = 90U;
    g_fans[1] = {};
    g_fans[1].min_speed = 25U;
    g_fans[1].max_speed = 100U;
    g_fan_count = 2U;
    g_pid = {60.0f, 4.0f, 0.2f, 8.0f};
    g_has_pid = true;
}

float nvsFloat(const char *key, float missing = -1000.0f)
{
    float value = missing;
    (void)cfg().getFloat(key, &value, missing, false);
    return value;
}

} // namespace

namespace BoardConfig
{
size_t getFanCount()
{
    return g_fan_count;
}
const FanConfig *getFanConfigs()
{
    return (g_fan_count > 0U) ? g_fans : nullptr;
}
const ThermalPidConfig *getThermalPidConfig()
{
    return g_has_pid ? &g_pid : nullptr;
}
} // namespace BoardConfig

TEST(nvs_key_strings_are_the_ones_on_devices)
{
    ASSERT_STREQ(PMThermal::kNvsKeyFanMinSpeed, "fan_min_spd");
    ASSERT_STREQ(PMThermal::kNvsKeyFanMaxSpeed, "fan_max_spd");
    ASSERT_STREQ(PMThermal::kNvsKeyPidTarget, "pid_tgt_temp");
    ASSERT_STREQ(PMThermal::kNvsKeyPidKp, "pid_kp");
    ASSERT_STREQ(PMThermal::kNvsKeyPidKi, "pid_ki");
    ASSERT_STREQ(PMThermal::kNvsKeyPidKd, "pid_kd");

    // "tz<metric>_<FNV-1a 32 of the zone name>": the hashes of the two board zones.
    char key[PMThermal::kZoneThresholdNvsKeySize] = {};
    ASSERT_TRUE(PMThermal::makeZoneThresholdNvsKey(key, sizeof(key), "asic",
                                                   PMThermal::ZoneMetric::WARNING));
    ASSERT_STREQ(key, "tzw_0bae931d");
    ASSERT_TRUE(PMThermal::makeZoneThresholdNvsKey(key, sizeof(key), "voltage_regulator",
                                                   PMThermal::ZoneMetric::SHUTDOWN));
    ASSERT_STREQ(key, "tzs_c3bef3c5");
    ASSERT_TRUE(PMThermal::makeZoneThresholdNvsKey(key, sizeof(key), "asic",
                                                   PMThermal::ZoneMetric::CRITICAL));
    ASSERT_STREQ(key, "tzc_0bae931d");
    ASSERT_FALSE(PMThermal::makeZoneThresholdNvsKey(key, sizeof(key), "",
                                                    PMThermal::ZoneMetric::WARNING));
}

TEST(empty_nvs_loads_board_fan_bounds_and_pid)
{
    fresh();
    const PMThermal::ThermalConfig c = PMThermal::loadThermalConfig(cfg(), true);
    ASSERT_EQ(c.min_fan_speed, 30U);
    ASSERT_EQ(c.max_fan_speed, 90U);
    ASSERT_NEAR(c.pid_target_temp_c, 60.0f, 1e-6);
    ASSERT_NEAR(c.pid_kp, 4.0f, 1e-6);
    ASSERT_NEAR(c.pid_ki, 0.2f, 1e-6);
    ASSERT_NEAR(c.pid_kd, 8.0f, 1e-6);
    ASSERT_NEAR(c.hysteresis_c, PMThermal::DEFAULT_THERMAL_CONFIG.hysteresis_c, 1e-6);
    // A missing key is seeded with what was loaded (ConfigManager's persist_if_missing).
    ASSERT_NEAR(nvsFloat(PMThermal::kNvsKeyPidTarget), 60.0f, 1e-6);
}

TEST(saved_values_win_and_an_inverted_fan_pair_falls_back_to_the_board)
{
    fresh();
    (void)cfg().setFloat(PMThermal::kNvsKeyPidTarget, 70.0f);
    (void)cfg().setFloat(PMThermal::kNvsKeyPidKd, 3.0f);
    (void)cfg().setUint8(PMThermal::kNvsKeyFanMinSpeed, 80U);
    (void)cfg().setUint8(PMThermal::kNvsKeyFanMaxSpeed, 40U);
    const PMThermal::ThermalConfig c = PMThermal::loadThermalConfig(cfg(), true);
    ASSERT_NEAR(c.pid_target_temp_c, 70.0f, 1e-6);
    ASSERT_NEAR(c.pid_kd, 3.0f, 1e-6);
    ASSERT_EQ(c.min_fan_speed, 30U);
    ASSERT_EQ(c.max_fan_speed, 90U);
}

TEST(boot_repairs_an_invalid_pid_target_and_gain_in_nvs)
{
    fresh();
    (void)cfg().setFloat(PMThermal::kNvsKeyPidTarget, 150.0f);
    (void)cfg().setFloat(PMThermal::kNvsKeyPidKi, -1.0f);
    const PMThermal::ThermalConfig c = PMThermal::loadThermalConfig(cfg(), true);
    ASSERT_NEAR(c.pid_target_temp_c, 60.0f, 1e-6);
    ASSERT_NEAR(c.pid_ki, 0.2f, 1e-6);
    ASSERT_NEAR(nvsFloat(PMThermal::kNvsKeyPidTarget), 60.0f, 1e-6);
    ASSERT_NEAR(nvsFloat(PMThermal::kNvsKeyPidKi), 0.2f, 1e-6);
}

TEST(read_only_load_ignores_invalid_values_without_writing)
{
    fresh();
    (void)cfg().setFloat(PMThermal::kNvsKeyPidTarget, 150.0f);
    const PMThermal::ThermalConfig c = PMThermal::loadThermalConfig(cfg(), false);
    ASSERT_NEAR(c.pid_target_temp_c, 60.0f, 1e-6);
    ASSERT_NEAR(nvsFloat(PMThermal::kNvsKeyPidTarget), 150.0f, 1e-6);
}

TEST(fanless_board_keeps_the_default_fan_bounds)
{
    fresh();
    g_fan_count = 0U;
    g_has_pid = false;
    (void)cfg().setUint8(PMThermal::kNvsKeyFanMinSpeed, 50U);
    const PMThermal::ThermalConfig c = PMThermal::loadThermalConfig(cfg(), true);
    ASSERT_EQ(c.min_fan_speed, PMThermal::DEFAULT_THERMAL_CONFIG.min_fan_speed);
    ASSERT_EQ(c.max_fan_speed, PMThermal::DEFAULT_THERMAL_CONFIG.max_fan_speed);
    ASSERT_NEAR(c.pid_kp, PMThermal::DEFAULT_THERMAL_CONFIG.pid_kp, 1e-6);
}

TEST(zone_thresholds_round_trip_through_the_zone_keys)
{
    fresh();
    const BoardConfig::ThermalZoneThresholdConfig entry = {"asic", 70.0f, 80.0f, 90.0f};
    PMThermal::ZoneThresholdConfig z = PMThermal::loadZoneThreshold(cfg(), entry);
    ASSERT_NEAR(z.warning_temp_c, 70.0f, 1e-6);
    ASSERT_NEAR(z.shutdown_temp_c, 90.0f, 1e-6);

    char key[PMThermal::kZoneThresholdNvsKeySize] = {};
    ASSERT_EQ(PMThermal::persistZoneThreshold(cfg(), "asic", PMThermal::ZoneMetric::CRITICAL,
                                              82.5f, key, sizeof(key)),
              ESP_OK);
    ASSERT_STREQ(key, "tzc_0bae931d");
    z = PMThermal::loadZoneThreshold(cfg(), entry);
    ASSERT_NEAR(z.warning_temp_c, 70.0f, 1e-6);
    ASSERT_NEAR(z.critical_temp_c, 82.5f, 1e-6);

    PMThermal::persistZoneThresholds(cfg(), "asic", {71.0f, 81.0f, 91.0f});
    ASSERT_NEAR(nvsFloat("tzw_0bae931d"), 71.0f, 1e-6);
    ASSERT_NEAR(nvsFloat("tzc_0bae931d"), 81.0f, 1e-6);
    ASSERT_NEAR(nvsFloat("tzs_0bae931d"), 91.0f, 1e-6);
    ASSERT_EQ(PMThermal::persistZoneThreshold(cfg(), "", PMThermal::ZoneMetric::WARNING, 1.0f, key,
                                              sizeof(key)),
              ESP_ERR_INVALID_ARG);
}

PM_HOST_TEST_MAIN()
