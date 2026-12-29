// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_gateway_thermal_config.cpp
 * @brief Host tests for the cooling fields of POST/GET /api/gateway "thermal"
 *
 * Pins a key asymmetry: POST takes fan_min_speed / fan_max_speed; min_fan_speed / max_fan_speed in
 * GET are the allowed range, and a POST using them is accepted (200) but changes nothing.
 */

#include "cJSON.h"
#include "gateway/gateway_thermal_config.h"
#include "host_test.h"

using namespace PMGateway;

namespace
{

struct Json
{
    explicit Json(const char *text) : root(cJSON_Parse(text))
    {
        if (root == nullptr)
        {
            throw 1;
        }
    }
    ~Json()
    {
        cJSON_Delete(root);
    }
    cJSON *root;
};

PMThermal::ThermalConfig base()
{
    PMThermal::ThermalConfig cfg = PMThermal::DEFAULT_THERMAL_CONFIG;
    cfg.min_fan_speed = 25U;
    cfg.max_fan_speed = 90U;
    return cfg;
}

} // namespace

TEST(fan_min_speed_is_the_key_post_takes)
{
    Json json(R"({"fan_min_speed":40,"fan_max_speed":80})");
    PMThermal::ThermalConfig out = {};
    ASSERT_TRUE(hasCoolingFields(json.root));
    ASSERT_TRUE(mergeCoolingConfig(json.root, base(), &out) == nullptr);
    ASSERT_EQ(out.min_fan_speed, 40U);
    ASSERT_EQ(out.max_fan_speed, 80U);
}

TEST(range_keys_from_get_change_nothing)
{
    Json json(R"({"min_fan_speed":40,"max_fan_speed":80})");
    ASSERT_FALSE(hasCoolingFields(json.root));
    PMThermal::ThermalConfig out = {};
    ASSERT_TRUE(mergeCoolingConfig(json.root, base(), &out) == nullptr);
    ASSERT_EQ(out.min_fan_speed, 25U);
    ASSERT_EQ(out.max_fan_speed, 90U);
}

TEST(min_above_max_is_refused_after_the_merge)
{
    Json json(R"({"fan_min_speed":95})"); // against the configured max of 90
    PMThermal::ThermalConfig out = {};
    ASSERT_STREQ(mergeCoolingConfig(json.root, base(), &out), "fan_min_speed must be <= fan_max_speed");
}

TEST(out_of_range_values_are_refused_in_field_order)
{
    PMThermal::ThermalConfig out = {};
    Json fan(R"({"fan_min_speed":101,"pid_kp":-1})");
    ASSERT_STREQ(mergeCoolingConfig(fan.root, base(), &out), "fan_min_speed out of range [0,100]");
    Json max(R"({"fan_max_speed":-5})");
    ASSERT_STREQ(mergeCoolingConfig(max.root, base(), &out), "fan_max_speed out of range [0,100]");
    Json target(R"({"pid_target_temp_c":15})");
    ASSERT_STREQ(mergeCoolingConfig(target.root, base(), &out),
                 "pid_target_temp_c out of range [20.0,120.0]");
    Json kd(R"({"pid_kd":-0.5})");
    ASSERT_STREQ(mergeCoolingConfig(kd.root, base(), &out), "pid_kd must be finite and >= 0");
}

TEST(pid_fields_merge_onto_the_base)
{
    Json json(R"({"pid_target_temp_c":60.5,"pid_kp":4,"pid_ki":0.2,"pid_kd":8})");
    PMThermal::ThermalConfig out = {};
    ASSERT_TRUE(mergeCoolingConfig(json.root, base(), &out) == nullptr);
    ASSERT_NEAR(out.pid_target_temp_c, 60.5f, 0.001f);
    ASSERT_NEAR(out.pid_kp, 4.0f, 0.001f);
    ASSERT_NEAR(out.pid_ki, 0.2f, 0.001f);
    ASSERT_NEAR(out.pid_kd, 8.0f, 0.001f);
    ASSERT_EQ(out.min_fan_speed, 25U);
}

TEST(non_numbers_are_ignored)
{
    Json json(R"({"fan_min_speed":"40","pid_kp":null})");
    ASSERT_FALSE(hasCoolingFields(json.root));
    PMThermal::ThermalConfig out = {};
    ASSERT_TRUE(mergeCoolingConfig(json.root, base(), &out) == nullptr);
    ASSERT_EQ(out.min_fan_speed, 25U);
}

TEST(get_reports_both_spellings_with_different_meanings)
{
    cJSON *thermal = cJSON_CreateObject();
    addFanSpeedJson(thermal, 30U, 85U);
    ASSERT_EQ(cJSON_GetObjectItem(thermal, "fan_min_speed")->valueint, 30);
    ASSERT_EQ(cJSON_GetObjectItem(thermal, "fan_max_speed")->valueint, 85);
    ASSERT_EQ(cJSON_GetObjectItem(thermal, "min_fan_speed")->valueint, 0);   // range, not config
    ASSERT_EQ(cJSON_GetObjectItem(thermal, "max_fan_speed")->valueint, 100); // range, not config
    cJSON_Delete(thermal);
}

// thermal.asic / thermal.voltage_regulator: numbers replace, anything else keeps the base (one
// merge for the validator and the apply).
TEST(zone_threshold_fields_merge_numbers_only)
{
    Json json(R"({"warning_temp":71.5,"critical_temp":"90","shutdown_temp":110})");
    PMThermal::ZoneThresholdConfig cfg = {60.0f, 80.0f, 95.0f};
    mergeZoneThresholdFields(json.root, &cfg);
    ASSERT_NEAR(cfg.warning_temp_c, 71.5f, 0.0f);
    ASSERT_NEAR(cfg.critical_temp_c, 80.0f, 0.0f);
    ASSERT_NEAR(cfg.shutdown_temp_c, 110.0f, 0.0f);

    Json empty("{}");
    mergeZoneThresholdFields(empty.root, &cfg);
    ASSERT_NEAR(cfg.warning_temp_c, 71.5f, 0.0f);
    ASSERT_NEAR(cfg.shutdown_temp_c, 110.0f, 0.0f);
}

PM_HOST_TEST_MAIN()
