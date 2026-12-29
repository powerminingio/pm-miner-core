// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_thermal_config.h
 * @brief The cooling fields of the gateway's "thermal" object: validate, merge, report
 *
 * POST /api/gateway takes `fan_min_speed` / `fan_max_speed` (the configured bounds). GET
 * returns those plus `min_fan_speed` / `max_fan_speed`, which are the allowed range
 * (0..100), not the configuration. Sending the range keys in a POST does nothing.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

#include "cJSON.h"
#include "thermal/thermal_controller.h"

namespace PMGateway
{

/// Allowed range for the configured fan bounds, in percent.
static constexpr uint8_t FAN_SPEED_MIN = 0U;
static constexpr uint8_t FAN_SPEED_MAX = 100U;

/// Whether @p thermal_json carries any cooling field (fan bounds or PID).
bool hasCoolingFields(const cJSON *thermal_json);

/**
 * @brief Validate the cooling fields of @p thermal_json and merge them onto @p base
 *
 * Checked in order: fan_min_speed, fan_max_speed (0..100), pid_target_temp_c (20..120),
 * pid_kp / pid_ki / pid_kd (finite, >= 0), then fan_min_speed <= fan_max_speed on the
 * merged result. Fields that are absent or not numbers keep their @p base value.
 *
 * @param out Merged configuration (written even on failure)
 * @return nullptr when valid, otherwise the message for the 400 response
 */
const char *mergeCoolingConfig(const cJSON *thermal_json, const PMThermal::ThermalConfig &base,
                               PMThermal::ThermalConfig *out);

/// thermal.asic / thermal.voltage_regulator: the thresholds @p zone_json sends as numbers
/// (warning_temp, critical_temp, shutdown_temp) replace those in @p cfg; the rest stay.
void mergeZoneThresholdFields(const cJSON *zone_json, PMThermal::ZoneThresholdConfig *cfg);

/// GET: the configured bounds and the allowed range (see the file comment).
void addFanSpeedJson(cJSON *thermal_json, uint8_t fan_min_speed, uint8_t fan_max_speed);

} // namespace PMGateway
