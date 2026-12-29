// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file thermal_settings.cpp
 * @brief Persisted thermal settings: fan bounds, PID gains and per-zone thresholds
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "thermal/thermal_settings.h"
#include "esp_log.h"
#include <cmath>
#include <cstdio>

static const char *const TAG = "ThermalSettings";

namespace PMThermal
{

namespace
{

uint32_t fnv1a32(const char *text)
{
    uint32_t hash = 2166136261UL;
    if (text == nullptr)
    {
        return hash;
    }

    for (size_t i = 0U; text[i] != '\0'; i++)
    {
        hash ^= static_cast<uint8_t>(text[i]);
        hash *= 16777619UL;
    }
    return hash;
}

/// A saved gain, unless it is negative or not finite; @p label names it in the log.
void loadGain(PMCore::ConfigManager &cfg, const char *key, const char *label, bool repair,
              float *in_out_gain)
{
    float saved = *in_out_gain;
    cfg.getFloat(key, &saved, *in_out_gain);
    if (std::isfinite(static_cast<double>(saved)) && (saved >= 0.0f))
    {
        *in_out_gain = saved;
        return;
    }
    if (!repair)
    {
        return;
    }
    ESP_LOGW(TAG, "Ignoring invalid persisted PID %s %.4f, using %.4f", label,
             static_cast<double>(saved), static_cast<double>(*in_out_gain));
    const esp_err_t persist_err = cfg.setFloat(key, *in_out_gain);
    if (persist_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to persist fallback PID %s: %s", label, esp_err_to_name(persist_err));
    }
}

const char *metricName(ZoneMetric metric)
{
    if (metric == ZoneMetric::WARNING)
    {
        return "warning";
    }
    if (metric == ZoneMetric::CRITICAL)
    {
        return "critical";
    }
    return "shutdown";
}

} // namespace

bool makeZoneThresholdNvsKey(char *out_key, size_t out_key_size, const char *zone,
                             ZoneMetric metric)
{
    if ((out_key == nullptr) || (out_key_size == 0U) || (zone == nullptr) || (zone[0] == '\0'))
    {
        return false;
    }

    const uint32_t zone_hash = fnv1a32(zone);
    const int written =
        std::snprintf(out_key, out_key_size, "tz%c_%08lx", static_cast<char>(metric),
                      static_cast<unsigned long>(zone_hash));
    return (written > 0) && (static_cast<size_t>(written) < out_key_size);
}

bool boardFanSpeedBounds(uint8_t *out_min_speed, uint8_t *out_max_speed)
{
    const size_t fan_count = BoardConfig::getFanCount();
    const BoardConfig::FanConfig *fans = BoardConfig::getFanConfigs();
    if ((fan_count == 0U) || (fans == nullptr) || (out_min_speed == nullptr) ||
        (out_max_speed == nullptr))
    {
        return false;
    }

    uint8_t board_min_speed = fans[0].min_speed;
    uint8_t board_max_speed = fans[0].max_speed;
    for (size_t i = 1U; i < fan_count; i++)
    {
        if (fans[i].min_speed > board_min_speed)
        {
            board_min_speed = fans[i].min_speed;
        }
        if (fans[i].max_speed < board_max_speed)
        {
            board_max_speed = fans[i].max_speed;
        }
    }
    if (board_min_speed > board_max_speed)
    {
        board_min_speed = board_max_speed;
    }
    *out_min_speed = board_min_speed;
    *out_max_speed = board_max_speed;
    return true;
}

ThermalConfig loadThermalConfig(PMCore::ConfigManager &cfg, bool repair)
{
    ThermalConfig thermal_cfg = DEFAULT_THERMAL_CONFIG;

    uint8_t board_min_speed = 0U;
    uint8_t board_max_speed = 0U;
    if (boardFanSpeedBounds(&board_min_speed, &board_max_speed))
    {
        thermal_cfg.min_fan_speed = board_min_speed;
        thermal_cfg.max_fan_speed = board_max_speed;
        cfg.getUint8(kNvsKeyFanMinSpeed, &thermal_cfg.min_fan_speed, board_min_speed);
        cfg.getUint8(kNvsKeyFanMaxSpeed, &thermal_cfg.max_fan_speed, board_max_speed);
        if (thermal_cfg.min_fan_speed > thermal_cfg.max_fan_speed)
        {
            thermal_cfg.min_fan_speed = board_min_speed;
            thermal_cfg.max_fan_speed = board_max_speed;
        }
    }

    const BoardConfig::ThermalPidConfig *pid_cfg = BoardConfig::getThermalPidConfig();
    if (pid_cfg != nullptr)
    {
        thermal_cfg.pid_target_temp_c = pid_cfg->target_temp_c;
        thermal_cfg.pid_kp = pid_cfg->kp;
        thermal_cfg.pid_ki = pid_cfg->ki;
        thermal_cfg.pid_kd = pid_cfg->kd;
    }

    float pid_target_nvs = thermal_cfg.pid_target_temp_c;
    cfg.getFloat(kNvsKeyPidTarget, &pid_target_nvs, thermal_cfg.pid_target_temp_c);
    if ((pid_target_nvs >= kPidTargetTempMinC) && (pid_target_nvs <= kPidTargetTempMaxC))
    {
        thermal_cfg.pid_target_temp_c = pid_target_nvs;
    }
    else if (repair)
    {
        ESP_LOGW(TAG,
                 "Ignoring invalid persisted PID target %.2f C (allowed %.1f..%.1f C), using %.2f "
                 "C",
                 static_cast<double>(pid_target_nvs), static_cast<double>(kPidTargetTempMinC),
                 static_cast<double>(kPidTargetTempMaxC),
                 static_cast<double>(thermal_cfg.pid_target_temp_c));
        const esp_err_t persist_err = cfg.setFloat(kNvsKeyPidTarget, thermal_cfg.pid_target_temp_c);
        if (persist_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to persist fallback PID target: %s",
                     esp_err_to_name(persist_err));
        }
    }
    else
    {
        // Read-only caller: report the value the next boot would run.
    }

    loadGain(cfg, kNvsKeyPidKp, "Kp", repair, &thermal_cfg.pid_kp);
    loadGain(cfg, kNvsKeyPidKi, "Ki", repair, &thermal_cfg.pid_ki);
    loadGain(cfg, kNvsKeyPidKd, "Kd", repair, &thermal_cfg.pid_kd);
    return thermal_cfg;
}

ZoneThresholdConfig loadZoneThreshold(PMCore::ConfigManager &cfg,
                                      const BoardConfig::ThermalZoneThresholdConfig &entry)
{
    ZoneThresholdConfig zone_cfg = {};
    zone_cfg.warning_temp_c = entry.warning_temp_c;
    zone_cfg.critical_temp_c = entry.critical_temp_c;
    zone_cfg.shutdown_temp_c = entry.shutdown_temp_c;

    char key[kZoneThresholdNvsKeySize] = {};
    if (makeZoneThresholdNvsKey(key, sizeof(key), entry.zone, ZoneMetric::WARNING))
    {
        cfg.getFloat(key, &zone_cfg.warning_temp_c, entry.warning_temp_c);
    }
    if (makeZoneThresholdNvsKey(key, sizeof(key), entry.zone, ZoneMetric::CRITICAL))
    {
        cfg.getFloat(key, &zone_cfg.critical_temp_c, entry.critical_temp_c);
    }
    if (makeZoneThresholdNvsKey(key, sizeof(key), entry.zone, ZoneMetric::SHUTDOWN))
    {
        cfg.getFloat(key, &zone_cfg.shutdown_temp_c, entry.shutdown_temp_c);
    }
    return zone_cfg;
}

esp_err_t persistZoneThreshold(PMCore::ConfigManager &cfg, const char *zone, ZoneMetric metric,
                               float value_c, char *out_key, size_t out_key_size)
{
    if (!makeZoneThresholdNvsKey(out_key, out_key_size, zone, metric))
    {
        return ESP_ERR_INVALID_ARG;
    }
    return cfg.setFloat(out_key, value_c);
}

void persistZoneThresholds(PMCore::ConfigManager &cfg, const char *zone,
                           const ZoneThresholdConfig &zone_cfg)
{
    if ((zone == nullptr) || (zone[0] == '\0'))
    {
        return;
    }

    struct Entry
    {
        ZoneMetric metric;
        float value_c;
    };
    const Entry entries[] = {{ZoneMetric::WARNING, zone_cfg.warning_temp_c},
                             {ZoneMetric::CRITICAL, zone_cfg.critical_temp_c},
                             {ZoneMetric::SHUTDOWN, zone_cfg.shutdown_temp_c}};
    for (const Entry &entry : entries)
    {
        char key[kZoneThresholdNvsKeySize] = {};
        const esp_err_t err = persistZoneThreshold(cfg, zone, entry.metric, entry.value_c, key,
                                                   sizeof(key));
        if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
        {
            ESP_LOGW(TAG, "Failed to persist %s threshold for zone '%s': %s",
                     metricName(entry.metric), zone, esp_err_to_name(err));
        }
    }
}

} // namespace PMThermal
