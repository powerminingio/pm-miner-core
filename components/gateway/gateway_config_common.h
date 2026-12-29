// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_common.h
 * @brief What the gateway's config parts share: the trim-step bounds and the zone thresholds
 *
 * Internal to the gateway: GatewayConfigJson, the config validator and the applier
 * include it; nothing outside components/gateway does.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "gateway/config_request.h"
#include "gateway/device_gateway.h"
#include "core/generated/board_config.h"
#include "mining/dvfs_controller.h"
#include "thermal/thermal_controller.h"
#include <cstdint>
#include <cstring>

namespace PMGateway
{

/// Trim-step range GET /api/config reports and POST enforces (DvfsController owns it).
inline constexpr int32_t kAsicTrimStepsMin = PMMining::DvfsController::kTrimStepsMin;
inline constexpr int32_t kAsicTrimStepsMax = PMMining::DvfsController::kTrimStepsMax;

/// The board's threshold entry for @p zone; nullptr when the board has none.
inline const BoardConfig::ThermalZoneThresholdConfig *findBoardZoneThreshold(const char *zone)
{
    if (zone == nullptr || zone[0] == '\0')
    {
        return nullptr;
    }

    size_t threshold_count = BoardConfig::getThermalZoneThresholdCount();
    const BoardConfig::ThermalZoneThresholdConfig *thresholds =
        BoardConfig::getThermalZoneThresholds();
    if (threshold_count == 0U || thresholds == nullptr)
    {
        return nullptr;
    }

    for (size_t i = 0; i < threshold_count; i++)
    {
        if (std::strcmp(thresholds[i].zone, zone) == 0)
        {
            return &thresholds[i];
        }
    }

    return nullptr;
}

inline bool isConfiguredThermalZone(const char *zone)
{
    return findBoardZoneThreshold(zone) != nullptr;
}

/// The thresholds @p zone has now: the controller's, else the board's (what a POST of some of
/// its fields merges onto). Returns the controller's read error when the board has no such
/// zone either.
inline esp_err_t currentZoneThreshold(const PMThermal::ThermalController &thermal,
                                      const char *zone, PMThermal::ZoneThresholdConfig *out)
{
    const esp_err_t read_err = thermal.getZoneThreshold(zone, out);
    if (read_err == ESP_OK)
    {
        return ESP_OK;
    }
    const BoardConfig::ThermalZoneThresholdConfig *board_zone = findBoardZoneThreshold(zone);
    if (board_zone == nullptr)
    {
        return read_err;
    }
    out->warning_temp_c = board_zone->warning_temp_c;
    out->critical_temp_c = board_zone->critical_temp_c;
    out->shutdown_temp_c = board_zone->shutdown_temp_c;
    return ESP_OK;
}

} // namespace PMGateway
