// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_thermal_config.cpp
 * @brief Gateway cooling fields (see gateway_thermal_config.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_thermal_config.h"

#include <cmath>

namespace PMGateway
{

namespace
{

/// A fan bound in range, or a message.
const char *readFanBound(const cJSON *item, const char *range_message, uint8_t *out)
{
    const int32_t val = static_cast<int32_t>(item->valuedouble);
    if ((val < static_cast<int32_t>(FAN_SPEED_MIN)) || (val > static_cast<int32_t>(FAN_SPEED_MAX)))
    {
        return range_message;
    }
    *out = static_cast<uint8_t>(val);
    return nullptr;
}

/// A PID gain that is finite and >= 0, or a message.
const char *readGain(const cJSON *item, const char *message, float *out)
{
    const float val = static_cast<float>(item->valuedouble);
    if (!std::isfinite(static_cast<double>(val)) || (val < 0.0f))
    {
        return message;
    }
    *out = val;
    return nullptr;
}

} // namespace

bool hasCoolingFields(const cJSON *thermal_json)
{
    return cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "fan_min_speed")) ||
           cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "fan_max_speed")) ||
           cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "pid_target_temp_c")) ||
           cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "pid_kp")) ||
           cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "pid_ki")) ||
           cJSON_IsNumber(cJSON_GetObjectItem(thermal_json, "pid_kd"));
}

const char *mergeCoolingConfig(const cJSON *thermal_json, const PMThermal::ThermalConfig &base,
                               PMThermal::ThermalConfig *out)
{
    *out = base;
    const char *error = nullptr;

    const cJSON *fan_min = cJSON_GetObjectItem(thermal_json, "fan_min_speed");
    if ((error == nullptr) && cJSON_IsNumber(fan_min))
    {
        error = readFanBound(fan_min, "fan_min_speed out of range [0,100]", &out->min_fan_speed);
    }
    const cJSON *fan_max = cJSON_GetObjectItem(thermal_json, "fan_max_speed");
    if ((error == nullptr) && cJSON_IsNumber(fan_max))
    {
        error = readFanBound(fan_max, "fan_max_speed out of range [0,100]", &out->max_fan_speed);
    }
    const cJSON *pid_target = cJSON_GetObjectItem(thermal_json, "pid_target_temp_c");
    if ((error == nullptr) && cJSON_IsNumber(pid_target))
    {
        const float val = static_cast<float>(pid_target->valuedouble);
        if (!((val >= PMThermal::kPidTargetTempMinC) && (val <= PMThermal::kPidTargetTempMaxC)))
        {
            error = "pid_target_temp_c out of range [20.0,120.0]";
        }
        else
        {
            out->pid_target_temp_c = val;
        }
    }
    const cJSON *kp = cJSON_GetObjectItem(thermal_json, "pid_kp");
    if ((error == nullptr) && cJSON_IsNumber(kp))
    {
        error = readGain(kp, "pid_kp must be finite and >= 0", &out->pid_kp);
    }
    const cJSON *ki = cJSON_GetObjectItem(thermal_json, "pid_ki");
    if ((error == nullptr) && cJSON_IsNumber(ki))
    {
        error = readGain(ki, "pid_ki must be finite and >= 0", &out->pid_ki);
    }
    const cJSON *kd = cJSON_GetObjectItem(thermal_json, "pid_kd");
    if ((error == nullptr) && cJSON_IsNumber(kd))
    {
        error = readGain(kd, "pid_kd must be finite and >= 0", &out->pid_kd);
    }

    if ((error == nullptr) && (out->min_fan_speed > out->max_fan_speed))
    {
        error = "fan_min_speed must be <= fan_max_speed";
    }
    return error;
}

void mergeZoneThresholdFields(const cJSON *zone_json, PMThermal::ZoneThresholdConfig *cfg)
{
    const cJSON *warning_temp = cJSON_GetObjectItem(zone_json, "warning_temp");
    const cJSON *critical_temp = cJSON_GetObjectItem(zone_json, "critical_temp");
    const cJSON *shutdown_temp = cJSON_GetObjectItem(zone_json, "shutdown_temp");
    if (cJSON_IsNumber(warning_temp))
    {
        cfg->warning_temp_c = static_cast<float>(warning_temp->valuedouble);
    }
    if (cJSON_IsNumber(critical_temp))
    {
        cfg->critical_temp_c = static_cast<float>(critical_temp->valuedouble);
    }
    if (cJSON_IsNumber(shutdown_temp))
    {
        cfg->shutdown_temp_c = static_cast<float>(shutdown_temp->valuedouble);
    }
}

void addFanSpeedJson(cJSON *thermal_json, uint8_t fan_min_speed, uint8_t fan_max_speed)
{
    cJSON_AddNumberToObject(thermal_json, "fan_min_speed", fan_min_speed);
    cJSON_AddNumberToObject(thermal_json, "fan_max_speed", fan_max_speed);
    cJSON_AddNumberToObject(thermal_json, "min_fan_speed", FAN_SPEED_MIN);
    cJSON_AddNumberToObject(thermal_json, "max_fan_speed", FAN_SPEED_MAX);
}

} // namespace PMGateway
