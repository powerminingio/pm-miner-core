// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file thermal_settings.h
 * @brief Persisted thermal settings: fan bounds, PID gains and per-zone thresholds
 *
 * The one owner of the thermal NVS keys and of the per-zone key scheme. Boot
 * (system_init) loads the controller's configuration through it, repairing
 * invalid values in NVS; the gateway reads the same view when no controller
 * exists and persists what POST /api/config changes.
 *
 * The key strings are stored on devices in use: they never change.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "thermal/thermal_controller.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMThermal
{

// ===== NVS keys owned here =====
static constexpr const char *kNvsKeyFanMinSpeed = "fan_min_spd";  ///< percent
static constexpr const char *kNvsKeyFanMaxSpeed = "fan_max_spd";  ///< percent
static constexpr const char *kNvsKeyPidTarget = "pid_tgt_temp";   ///< degrees C
static constexpr const char *kNvsKeyPidKp = "pid_kp";
static constexpr const char *kNvsKeyPidKi = "pid_ki";
static constexpr const char *kNvsKeyPidKd = "pid_kd";

/// Buffer size for a per-zone threshold key ("tzw_1234abcd" plus NUL fits).
static constexpr size_t kZoneThresholdNvsKeySize = 16U;

/// Which of a zone's three thresholds a key names (the letter is part of the key).
enum class ZoneMetric : char
{
    WARNING = 'w',
    CRITICAL = 'c',
    SHUTDOWN = 's'
};

/**
 * @brief Per-zone threshold key: "tz<metric>_<FNV-1a 32 of the zone name, 8 hex digits>"
 *
 * @return false when @p zone is empty or the buffer is too small
 */
bool makeZoneThresholdNvsKey(char *out_key, size_t out_key_size, const char *zone,
                             ZoneMetric metric);

/**
 * @brief The board's fan speed bounds: the highest min_speed and lowest max_speed over every fan
 *
 * @return false when the board has no fans (outputs untouched)
 */
bool boardFanSpeedBounds(uint8_t *out_min_speed, uint8_t *out_max_speed);

/**
 * @brief The cooling configuration to run: defaults, then board config, then NVS
 *
 * Fan bounds come from NVS only on a board with fans, and fall back to the board's
 * when the saved pair is inverted. A saved PID target outside
 * [kPidTargetTempMinC, kPidTargetTempMaxC], or a negative or non-finite gain, is
 * ignored for the board value.
 *
 * Either way a missing key is seeded with the value loaded for it (ConfigManager's
 * persist_if_missing default), as both former copies did.
 *
 * @param repair Boot: log each ignored value and write the fallback back to NVS.
 *               The gateway's no-controller view passes false.
 */
ThermalConfig loadThermalConfig(PMCore::ConfigManager &cfg, bool repair);

/// A zone's thresholds: the board entry, overridden per value by NVS.
ZoneThresholdConfig loadZoneThreshold(PMCore::ConfigManager &cfg,
                                      const BoardConfig::ThermalZoneThresholdConfig &entry);

/**
 * @brief Persist one threshold of @p zone
 *
 * @param[out] out_key The key written (at least kZoneThresholdNvsKeySize), for error reports
 * @return ESP_ERR_INVALID_ARG when no key can be built; otherwise the NVS result
 */
esp_err_t persistZoneThreshold(PMCore::ConfigManager &cfg, const char *zone, ZoneMetric metric,
                               float value_c, char *out_key, size_t out_key_size);

/// Persist all three thresholds of @p zone; failures are logged, not returned.
void persistZoneThresholds(PMCore::ConfigManager &cfg, const char *zone,
                           const ZoneThresholdConfig &zone_cfg);

} // namespace PMThermal
