// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_applier.cpp
 * @brief Applies a validated POST /api/config (or /api/gateway) request
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_config_applier.h"
#include "gateway/device_gateway.h"
#include "gateway/firmware_update_service.h"
#include "gateway/gateway_config_common.h"
#include "gateway/gateway_context.h"
#include "gateway/gateway_extension.h"
#include "gateway/gateway_thermal_config.h"
#include "gateway/timezone_service.h"
#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "core/input_validation.h"
#include "core/mining_mode_settings.h"
#include "helpers/memory/heap_caps_helper.h"
#include "mining/dvfs_controller.h"
#include "pool/pool_nvs_keys.h"
#include "power_domain/power_domain_nvs_keys.h"
#include "thermal/thermal_controller.h"
#include "thermal/thermal_settings.h"
#include "voltage_regulator/vr_interface.h"
#include "wifi/wifi_manager.h"
#include "wifi/wifi_nvs_keys.h"
#include "cJSON.h"
#include "esp_log.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace PMGateway
{

namespace
{

const char *TAG = "DeviceGateway";

static constexpr uint32_t kApiWifiReconnectDelayMs = 300U;

} // namespace

INTERNAL_STACK_BSS_ATTR StackType_t
    GatewayConfigApplier::wifi_reconnect_task_stack_[GatewayConfigApplier::kWifiReconnectTaskStackBytes] = {};

// Each apply*Section below does nothing for an absent section. Those that can fail return ESP_OK
// or the error from ApplySession::failRuntime, which has already freed the request tree.

static esp_err_t applyWifiSection(const PMGateway::GatewayContext &ctx, cJSON *wifi,
                                  PMCore::ConfigManager &cfg, ApplySession &session)
{
    if (wifi == nullptr)
    {
        return ESP_OK;
    }

    session.markApplied("wifi");
    cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    cJSON *pass = cJSON_GetObjectItem(wifi, "password");
    cJSON *hostname = cJSON_GetObjectItem(wifi, "hostname");

    auto *wifi_mgr = ctx.wifi();

    if (cJSON_IsString(hostname) && hostname->valuestring != nullptr)
    {
        if (wifi_mgr != nullptr)
        {
            session.persist(PMWifi::NVS_KEY_WIFI_HOST,
                            wifi_mgr->setHostname(hostname->valuestring));
        }
        else
        {
            // No Wi-Fi manager (safe mode): apply its rule here. An empty name means the
            // board's own and is never stored.
            const BoardConfig::WiFiConfig *wifi_cfg = BoardConfig::getWiFiConfig();
            const char *board_hostname = (wifi_cfg != nullptr) ? wifi_cfg->hostname : nullptr;
            session.persist(PMWifi::NVS_KEY_WIFI_HOST,
                            cfg.setString(PMWifi::NVS_KEY_WIFI_HOST,
                                          PMCore::effectiveDhcpHostname(hostname->valuestring,
                                                                        board_hostname)));
        }
    }

    if (cJSON_IsString(ssid) && ssid->valuestring != nullptr && ssid->valuestring[0] != '\0')
    {
        if (wifi_mgr != nullptr)
        {
            // nullptr when absent: a client posting back what GET returned has no password.
            const char *pw = cJSON_IsString(pass) ? pass->valuestring : nullptr;
            esp_err_t err = wifi_mgr->setCredentials(ssid->valuestring, pw, false);
            if (err == ESP_OK)
            {
                session.result()->need_wifi_reconnect = true;
                ESP_LOGI(TAG, "WiFi credentials updated via gateway");
            }
            else
            {
                session.markPersistFailure("wifi_ssid/wifi_pass", err);
            }
        }
        else
        {
            return session.failRuntime("wifi", ESP_ERR_INVALID_STATE, "WiFi manager not running");
        }
    }

    return ESP_OK;
}

static esp_err_t applyTimeSection(cJSON *time, ApplySession &session)
{
    if (time == nullptr)
    {
        return ESP_OK;
    }

    session.markApplied("time");
    cJSON *iana = cJSON_GetObjectItem(time, "iana");
    if (iana != nullptr && cJSON_IsString(iana) && iana->valuestring != nullptr)
    {
        esp_err_t apply_err = PMGateway::timezoneApplyIana(iana->valuestring, "user");
        if (apply_err != ESP_OK)
        {
            return session.failRuntime("time.iana apply", apply_err, nullptr);
        }
    }

    return ESP_OK;
}

// One save's outcome: a stored field marks the pool updated, a failed one is reported.
static void notePoolSave(esp_err_t err, const char *key, ApplySession &session, bool *pool_updated)
{
    if (err == ESP_OK)
    {
        *pool_updated = true;
    }
    else
    {
        session.markPersistFailure(key, err);
    }
}

// One pool endpoint's fields (the primary's in "pool", or "pool.fallback"), each saved when
// present. Returns true when any of them was saved.
static bool applyPoolEndpoint(cJSON *endpoint, const PMPool::PoolEndpointKeys &keys,
                              PMCore::ConfigManager &cfg, ApplySession &session)
{
    bool pool_updated = false;
    cJSON *url = cJSON_GetObjectItem(endpoint, "url");
    cJSON *user = cJSON_GetObjectItem(endpoint, "username");
    cJSON *pass = cJSON_GetObjectItem(endpoint, "password");
    cJSON *suggest_difficulty = cJSON_GetObjectItem(endpoint, "suggest_difficulty");
    cJSON *skip_cert_verify = cJSON_GetObjectItem(endpoint, "skip_cert_verify");

    if (cJSON_IsString(url) && url->valuestring != nullptr)
    {
        notePoolSave(cfg.setString(keys.url, url->valuestring), keys.url, session, &pool_updated);
    }
    if (cJSON_IsString(user) && user->valuestring != nullptr)
    {
        notePoolSave(cfg.setString(keys.user, user->valuestring), keys.user, session,
                     &pool_updated);
    }
    if (cJSON_IsString(pass) && pass->valuestring != nullptr)
    {
        notePoolSave(cfg.setString(keys.pass, pass->valuestring), keys.pass, session,
                     &pool_updated);
    }
    if (cJSON_IsNumber(suggest_difficulty))
    {
        uint32_t sdiff = 0U;
        if (suggest_difficulty->valuedouble > 0.0)
        {
            sdiff = static_cast<uint32_t>(suggest_difficulty->valuedouble);
        }
        notePoolSave(cfg.setUint32(keys.suggest_difficulty, sdiff), keys.suggest_difficulty,
                     session, &pool_updated);
    }
    if (cJSON_IsBool(skip_cert_verify))
    {
        notePoolSave(cfg.setBool(keys.skip_cert_verify, cJSON_IsTrue(skip_cert_verify)),
                     keys.skip_cert_verify, session, &pool_updated);
    }

    return pool_updated;
}

// Saved only: the pool client reconnects after the response (need_pool_reconnect).
static void applyPoolSection(cJSON *pool, PMCore::ConfigManager &cfg, ApplySession &session)
{
    if (pool == nullptr)
    {
        return;
    }

    session.markApplied("pool");
    cJSON *fallback = cJSON_GetObjectItem(pool, "fallback");
    bool pool_updated = applyPoolEndpoint(pool, PMPool::POOL_PRIMARY_KEYS, cfg, session);

    if (cJSON_IsObject(fallback))
    {
        if (applyPoolEndpoint(fallback, PMPool::POOL_FALLBACK_KEYS, cfg, session))
        {
            pool_updated = true;
        }
    }

    if (pool_updated)
    {
        session.result()->need_pool_reconnect = true;
        ESP_LOGI(TAG, "Pool config updated via gateway");
    }
}

// Saved only: the power domain reads its request at boot.
static void applyPowerDomainSection(cJSON *power_domain, PMCore::ConfigManager &cfg,
                                    ApplySession &session)
{
    if (power_domain == nullptr)
    {
        return;
    }

    session.markApplied("power_domain");
    cJSON *requested_voltage =
        cJSON_GetObjectItem(power_domain, "requested_voltage_mv");
    if (cJSON_IsNumber(requested_voltage))
    {
        const uint32_t requested_voltage_mv =
            static_cast<uint32_t>(requested_voltage->valuedouble);
        esp_err_t err =
            cfg.setUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_VOLTAGE_MV, requested_voltage_mv);
        if (err == ESP_OK)
        {
            ESP_LOGI(TAG, "Power-domain requested voltage saved: %lu mV",
                     static_cast<unsigned long>(requested_voltage_mv));
        }
        else
        {
            session.markPersistFailure(PMPowerDomain::NVS_KEY_PD_REQUESTED_VOLTAGE_MV, err);
        }
    }

    cJSON *requested_current =
        cJSON_GetObjectItem(power_domain, "requested_current_ma");
    if (cJSON_IsNumber(requested_current))
    {
        const uint32_t requested_current_ma =
            static_cast<uint32_t>(requested_current->valuedouble);
        esp_err_t err =
            cfg.setUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_CURRENT_MA, requested_current_ma);
        if (err == ESP_OK)
        {
            ESP_LOGI(TAG, "Power-domain requested current saved: %lu mA",
                     static_cast<unsigned long>(requested_current_ma));
        }
        else
        {
            session.markPersistFailure(PMPowerDomain::NVS_KEY_PD_REQUESTED_CURRENT_MA, err);
        }
    }
}

// Each listed preset is saved; the active one is applied as well.
static esp_err_t applyModePresets(cJSON *mode_presets, PMCore::ConfigManager &cfg,
                                  ApplySession &session)
{
    char active_mode_id[PMCore::kMiningModeIdMaxLength + 1U] = {};
    PMCore::loadCurrentMiningModeId(cfg, active_mode_id, sizeof(active_mode_id));
    const int mode_preset_count = cJSON_GetArraySize(mode_presets);
    for (int i = 0; i < mode_preset_count; i++)
    {
        cJSON *mode_preset_json = cJSON_GetArrayItem(mode_presets, i);
        cJSON *preset_id = cJSON_GetObjectItem(mode_preset_json, "id");
        if (!cJSON_IsString(preset_id) || preset_id->valuestring == nullptr)
        {
            continue;
        }

        PMCore::EffectiveMiningModePreset preset = {};
        if (!PMCore::loadEffectiveMiningModePresetById(cfg, preset_id->valuestring, &preset))
        {
            continue;
        }

        cJSON *frequency_mhz = cJSON_GetObjectItem(mode_preset_json, "frequency_mhz");
        cJSON *voltage_mv = cJSON_GetObjectItem(mode_preset_json, "voltage_mv");
        uint32_t next_frequency_mhz = preset.frequency_mhz;
        uint32_t next_voltage_mv = preset.voltage_mv;
        const uint32_t *persist_frequency_mhz = nullptr;
        const uint32_t *persist_voltage_mv = nullptr;

        if (cJSON_IsNumber(frequency_mhz))
        {
            next_frequency_mhz = static_cast<uint32_t>(frequency_mhz->valuedouble);
            persist_frequency_mhz = &next_frequency_mhz;
        }
        if (cJSON_IsNumber(voltage_mv))
        {
            next_voltage_mv = static_cast<uint32_t>(voltage_mv->valuedouble);
            persist_voltage_mv = &next_voltage_mv;
        }
        esp_err_t persist_err = PMCore::persistMiningModePresetFields(
            cfg, preset.index, preset.id, persist_frequency_mhz, persist_voltage_mv);
        if (persist_err != ESP_OK)
        {
            session.markPersistFailure("mining.mode_presets", persist_err);
            continue;
        }

        preset.frequency_mhz = next_frequency_mhz;
        preset.voltage_mv = next_voltage_mv;
        if (std::strcmp(active_mode_id, preset.id) == 0)
        {
            esp_err_t preset_apply_err =
                PMMining::DvfsController::instance().applyPreset(preset, true);
            if (preset_apply_err != ESP_OK)
            {
                return session.failRuntime("mining.mode_presets apply", preset_apply_err,
                                           preset.id);
            }
        }
    }

    return ESP_OK;
}

// Raw writes: DvfsController applies and persists; a failed apply ends the request,
// a failed save is reported with the rest.
static esp_err_t applyRawResult(ApplySession &session, const char *what,
                                const PMMining::DvfsController::RawResult &raw)
{
    if (raw.apply_err != ESP_OK)
    {
        return session.failRuntime(what, raw.apply_err, raw.apply_detail);
    }
    if (raw.persist_err != ESP_OK)
    {
        session.markPersistFailure(raw.persist_key, raw.persist_err);
    }
    return ESP_OK;
}

static esp_err_t applyMiningRawWrites(cJSON *mining_json, PMCore::ConfigManager &cfg,
                                      ApplySession &session)
{
    auto &dvfs = PMMining::DvfsController::instance();

    cJSON *trim = cJSON_GetObjectItem(mining_json, "trim_steps");
    if (cJSON_IsNumber(trim))
    {
        const int32_t trim_steps = static_cast<int32_t>(trim->valuedouble);
        const esp_err_t err =
            applyRawResult(session, "mining.trim_steps apply", dvfs.setTrimSteps(trim_steps));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    cJSON *init_mask_json = cJSON_GetObjectItem(mining_json, "asic_init_mask");
    if (cJSON_IsNumber(init_mask_json))
    {
        const double raw = init_mask_json->valuedouble;
        // Diagnostic only, and only read at boot: persist it and let the
        // next reboot pick it up. Nothing applies it to a live chain.
        const esp_err_t err =
            cfg.setUint32(PMAsic::NVS_KEY_ASIC_INIT_MASK, static_cast<uint32_t>(raw));
        if (err == ESP_OK)
        {
            ESP_LOGW(TAG, "ASIC init mask set to 0x%02lx (applies on next boot)",
                     static_cast<unsigned long>(raw));
        }
        else
        {
            session.markPersistFailure(PMAsic::NVS_KEY_ASIC_INIT_MASK, err);
        }
    }

    cJSON *vr_freq = cJSON_GetObjectItem(mining_json, "vr_frequency_khz");
    if (cJSON_IsNumber(vr_freq))
    {
        const uint32_t frequency_khz = static_cast<uint32_t>(vr_freq->valuedouble);
        const esp_err_t err = applyRawResult(session, "mining.vr_frequency_khz apply",
                                             dvfs.setVrSwitchingFrequencyKHz(frequency_khz));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    cJSON *vr_slew = cJSON_GetObjectItem(mining_json, "vr_slew_rate_mv_per_us");
    if (cJSON_IsNumber(vr_slew))
    {
        const esp_err_t err =
            applyRawResult(session, "mining.vr_slew_rate_mv_per_us apply",
                           dvfs.setVrSlewRateMvPerUs(static_cast<float>(vr_slew->valuedouble)));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    cJSON *volt = cJSON_GetObjectItem(mining_json, "voltage");
    if (cJSON_IsNumber(volt))
    {
        const uint32_t per_asic_mv = static_cast<uint32_t>(volt->valuedouble);
        const esp_err_t err =
            applyRawResult(session, "mining.voltage apply", dvfs.setRawVoltage(per_asic_mv));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    cJSON *freq = cJSON_GetObjectItem(mining_json, "frequency");
    if (cJSON_IsNumber(freq))
    {
        const uint32_t frequency_mhz = static_cast<uint32_t>(freq->valuedouble);
        const esp_err_t err =
            applyRawResult(session, "mining.frequency apply", dvfs.setRawFrequency(frequency_mhz));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    return ESP_OK;
}

// The mode, then the presets, then the raw writes.
static esp_err_t applyMiningSection(cJSON *mining_json, PMCore::ConfigManager &cfg,
                                    ApplySession &session)
{
    if (mining_json == nullptr)
    {
        return ESP_OK;
    }

    session.markApplied("mining");
    cJSON *mode = cJSON_GetObjectItem(mining_json, "mode");
    if (cJSON_IsString(mode) && mode->valuestring != nullptr)
    {
        // The preset id was validated, so any failure here is the VR or ASIC refusing it.
        esp_err_t mode_err = session.gateway().applyMiningModePreset(mode->valuestring);
        if (mode_err != ESP_OK)
        {
            return session.failRuntime("mining.mode apply", mode_err, nullptr);
        }
    }

    cJSON *mode_presets = cJSON_GetObjectItem(mining_json, "mode_presets");
    if (cJSON_IsArray(mode_presets))
    {
        const esp_err_t presets_err = applyModePresets(mode_presets, cfg, session);
        if (presets_err != ESP_OK)
        {
            return presets_err;
        }
    }

    return applyMiningRawWrites(mining_json, cfg, session);
}

// Fan bounds and PID: the controller takes the merged config, then each field sent is saved.
static esp_err_t applyCoolingFields(cJSON *thermal_json, PMThermal::ThermalController *thermal,
                                    PMCore::ConfigManager &cfg, ApplySession &session)
{
    cJSON *fan_min = cJSON_GetObjectItem(thermal_json, "fan_min_speed");
    cJSON *fan_max = cJSON_GetObjectItem(thermal_json, "fan_max_speed");
    cJSON *pid_target = cJSON_GetObjectItem(thermal_json, "pid_target_temp_c");
    cJSON *pid_kp_json = cJSON_GetObjectItem(thermal_json, "pid_kp");
    cJSON *pid_ki_json = cJSON_GetObjectItem(thermal_json, "pid_ki");
    cJSON *pid_kd_json = cJSON_GetObjectItem(thermal_json, "pid_kd");

    if (thermal == nullptr)
    {
        ESP_LOGW(TAG, "Thermal controller not found, cooling update skipped");
        return ESP_OK;
    }

    // Ranges and fan_min <= fan_max were validated against this same config.
    PMThermal::ThermalConfig next_cfg = {};
    (void)PMGateway::mergeCoolingConfig(thermal_json, thermal->getConfig(), &next_cfg);

    esp_err_t t_err = thermal->setConfig(next_cfg);
    if (t_err != ESP_OK)
    {
        return session.failRuntime("thermal cooling apply", t_err, nullptr);
    }

    if (cJSON_IsNumber(fan_min))
    {
        session.persist(PMThermal::kNvsKeyFanMinSpeed,
                        cfg.setUint8(PMThermal::kNvsKeyFanMinSpeed, next_cfg.min_fan_speed));
    }
    if (cJSON_IsNumber(fan_max))
    {
        session.persist(PMThermal::kNvsKeyFanMaxSpeed,
                        cfg.setUint8(PMThermal::kNvsKeyFanMaxSpeed, next_cfg.max_fan_speed));
    }
    if (cJSON_IsNumber(pid_target))
    {
        session.persist(PMThermal::kNvsKeyPidTarget,
                        cfg.setFloat(PMThermal::kNvsKeyPidTarget, next_cfg.pid_target_temp_c));
    }
    if (cJSON_IsNumber(pid_kp_json))
    {
        session.persist(PMThermal::kNvsKeyPidKp,
                        cfg.setFloat(PMThermal::kNvsKeyPidKp, next_cfg.pid_kp));
    }
    if (cJSON_IsNumber(pid_ki_json))
    {
        session.persist(PMThermal::kNvsKeyPidKi,
                        cfg.setFloat(PMThermal::kNvsKeyPidKi, next_cfg.pid_ki));
    }
    if (cJSON_IsNumber(pid_kd_json))
    {
        session.persist(PMThermal::kNvsKeyPidKd,
                        cfg.setFloat(PMThermal::kNvsKeyPidKd, next_cfg.pid_kd));
    }

    return ESP_OK;
}

// thermal.zone_thresholds: each entry replaces a zone's three thresholds.
static esp_err_t applyZoneThresholdsArray(cJSON *zone_thresholds_json,
                                          PMThermal::ThermalController *thermal,
                                          PMCore::ConfigManager &cfg, ApplySession &session)
{
    if (thermal == nullptr)
    {
        ESP_LOGW(TAG, "Thermal controller not found, zone threshold update skipped");
        return ESP_OK;
    }

    int zone_count = cJSON_GetArraySize(zone_thresholds_json);
    for (int i = 0; i < zone_count; i++)
    {
        cJSON *zone_entry = cJSON_GetArrayItem(zone_thresholds_json, i);
        cJSON *zone = cJSON_GetObjectItem(zone_entry, "zone");
        cJSON *warning_temp = cJSON_GetObjectItem(zone_entry, "warning_temp");
        cJSON *critical_temp = cJSON_GetObjectItem(zone_entry, "critical_temp");
        cJSON *shutdown_temp = cJSON_GetObjectItem(zone_entry, "shutdown_temp");

        PMThermal::ZoneThresholdConfig next_zone_cfg = {
            .warning_temp_c = static_cast<float>(warning_temp->valuedouble),
            .critical_temp_c = static_cast<float>(critical_temp->valuedouble),
            .shutdown_temp_c = static_cast<float>(shutdown_temp->valuedouble),
        };
        esp_err_t set_err = thermal->setZoneThreshold(zone->valuestring, next_zone_cfg);
        if (set_err != ESP_OK)
        {
            return session.failRuntime("thermal.zone_thresholds apply", set_err,
                                       zone->valuestring);
        }

        char key[PMThermal::kZoneThresholdNvsKeySize] = {};
        {
            const esp_err_t err = PMThermal::persistZoneThreshold(
                cfg, zone->valuestring, PMThermal::ZoneMetric::WARNING,
                next_zone_cfg.warning_temp_c, key, sizeof(key));
            if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
            {
                session.markPersistFailure(key, err);
            }
        }
        {
            const esp_err_t err = PMThermal::persistZoneThreshold(
                cfg, zone->valuestring, PMThermal::ZoneMetric::CRITICAL,
                next_zone_cfg.critical_temp_c, key, sizeof(key));
            if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
            {
                session.markPersistFailure(key, err);
            }
        }
        {
            const esp_err_t err = PMThermal::persistZoneThreshold(
                cfg, zone->valuestring, PMThermal::ZoneMetric::SHUTDOWN,
                next_zone_cfg.shutdown_temp_c, key, sizeof(key));
            if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
            {
                session.markPersistFailure(key, err);
            }
        }
    }

    return ESP_OK;
}

// thermal.asic / thermal.voltage_regulator: the fields sent merge onto the zone's thresholds.
// Returns the setZoneThreshold error without ending the request; the caller reports it.
static esp_err_t applyZoneObjectUpdate(const char *zone_name, cJSON *zone_json,
                                       PMThermal::ThermalController *thermal,
                                       PMCore::ConfigManager &cfg, ApplySession &session)
{
    if (zone_json == nullptr)
    {
        return ESP_OK;
    }

    if (thermal == nullptr)
    {
        ESP_LOGW(TAG, "Thermal controller not found, %s threshold update skipped", zone_name);
        return ESP_OK;
    }

    cJSON *warning_temp = cJSON_GetObjectItem(zone_json, "warning_temp");
    cJSON *critical_temp = cJSON_GetObjectItem(zone_json, "critical_temp");
    cJSON *shutdown_temp = cJSON_GetObjectItem(zone_json, "shutdown_temp");
    if ((warning_temp == nullptr) && (critical_temp == nullptr) && (shutdown_temp == nullptr))
    {
        return ESP_OK;
    }

    PMThermal::ZoneThresholdConfig next_zone_cfg = {};
    const esp_err_t read_err = PMGateway::currentZoneThreshold(*thermal, zone_name, &next_zone_cfg);
    if (read_err != ESP_OK)
    {
        return read_err;
    }
    PMGateway::mergeZoneThresholdFields(zone_json, &next_zone_cfg);

    esp_err_t set_err = thermal->setZoneThreshold(zone_name, next_zone_cfg);
    if (set_err != ESP_OK)
    {
        return set_err;
    }

    char key[PMThermal::kZoneThresholdNvsKeySize] = {};
    if (cJSON_IsNumber(warning_temp))
    {
        const esp_err_t err = PMThermal::persistZoneThreshold(
            cfg, zone_name, PMThermal::ZoneMetric::WARNING, next_zone_cfg.warning_temp_c,
            key, sizeof(key));
        if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
        {
            session.markPersistFailure(key, err);
        }
    }
    if (cJSON_IsNumber(critical_temp))
    {
        const esp_err_t err = PMThermal::persistZoneThreshold(
            cfg, zone_name, PMThermal::ZoneMetric::CRITICAL, next_zone_cfg.critical_temp_c,
            key, sizeof(key));
        if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
        {
            session.markPersistFailure(key, err);
        }
    }
    if (cJSON_IsNumber(shutdown_temp))
    {
        const esp_err_t err = PMThermal::persistZoneThreshold(
            cfg, zone_name, PMThermal::ZoneMetric::SHUTDOWN, next_zone_cfg.shutdown_temp_c,
            key, sizeof(key));
        if ((err != ESP_OK) && (err != ESP_ERR_INVALID_ARG))
        {
            session.markPersistFailure(key, err);
        }
    }

    return ESP_OK;
}

// Cooling first, then zone_thresholds, then the asic and voltage_regulator objects, which the
// validator checked against the thresholds zone_thresholds leaves behind.
static esp_err_t applyThermalSection(const PMGateway::GatewayContext &ctx, cJSON *thermal_json,
                                     PMCore::ConfigManager &cfg, ApplySession &session)
{
    if (thermal_json == nullptr)
    {
        return ESP_OK;
    }

    session.markApplied("thermal");
    auto *thermal = ctx.thermal();
    cJSON *asic_zone_json = cJSON_GetObjectItem(thermal_json, "asic");
    cJSON *vr_zone_json = cJSON_GetObjectItem(thermal_json, "voltage_regulator");

    if (PMGateway::hasCoolingFields(thermal_json))
    {
        const esp_err_t cooling_err = applyCoolingFields(thermal_json, thermal, cfg, session);
        if (cooling_err != ESP_OK)
        {
            return cooling_err;
        }
    }

    cJSON *zone_thresholds_json = cJSON_GetObjectItem(thermal_json, "zone_thresholds");
    if (zone_thresholds_json != nullptr)
    {
        const esp_err_t thresholds_err =
            applyZoneThresholdsArray(zone_thresholds_json, thermal, cfg, session);
        if (thresholds_err != ESP_OK)
        {
            return thresholds_err;
        }
    }

    // A setZoneThreshold failure here is runtime.
    esp_err_t zone_err = applyZoneObjectUpdate("asic", asic_zone_json, thermal, cfg, session);
    if (zone_err != ESP_OK)
    {
        return session.failRuntime("thermal.asic apply", zone_err, nullptr);
    }
    zone_err = applyZoneObjectUpdate("voltage_regulator", vr_zone_json, thermal, cfg, session);
    if (zone_err != ESP_OK)
    {
        return session.failRuntime("thermal.voltage_regulator apply", zone_err, nullptr);
    }

    return ESP_OK;
}

static void applySystemSection(cJSON *system_json, PMCore::ConfigManager &cfg,
                               ApplySession &session)
{
    if (system_json == nullptr)
    {
        return;
    }

    session.markApplied("system");
    cJSON *self_test = cJSON_GetObjectItem(system_json, "self_test");
    if (cJSON_IsBool(self_test))
    {
        session.persist(PMGateway::NVS_KEY_SELF_TEST,
                        cfg.setBool(PMGateway::NVS_KEY_SELF_TEST, cJSON_IsTrue(self_test)));
    }
    bool update_setting_saved = false;
    for (const char *key : {PMGateway::NVS_KEY_AUTO_UPDATE, PMGateway::NVS_KEY_UPDATE_RC})
    {
        cJSON *value = cJSON_GetObjectItem(system_json, key);
        if (cJSON_IsBool(value))
        {
            session.persist(key, cfg.setBool(key, cJSON_IsTrue(value)));
            update_setting_saved = true;
        }
    }
    if (update_setting_saved)
    {
        // What is offered depends on update_rc; check now rather than tonight (never installs).
        PMGateway::FirmwareUpdateService::instance().requestCheck();
    }
}

// The apply phase, in its own frame (its own file: never inlined into applyUnifiedJson, where its
// locals would sit under the validator's deepest call on the httpd stack, and the validator's under
// every NVS write and VR apply here; -fstack-usage).
esp_err_t GatewayConfigApplier::applyValidatedSections(DeviceGateway &gateway, cJSON *root,
                                                      cJSON *config_root,
                                                      PMCore::ConfigManager &cfg,
                                                      GatewayApplyResult *out_result) const
{
    const GatewayContext &ctx = context_;
    const bool power_domain_update_seen =
        (cJSON_GetObjectItem(config_root, "power_domain") != nullptr);

    // The whole request was validated, so from here on only the hardware or a hook can
    // fail. There is no rollback: stop at the first failure (500) and name every section that
    // was already started, so the caller knows what changed. A section is marked as it starts,
    // so the failing one is listed too: whatever it saved before the failure stays saved.
    ApplySession session(gateway, root, out_result);
    esp_err_t err = applyWifiSection(ctx, cJSON_GetObjectItem(config_root, "wifi"), cfg, session);
    if (err == ESP_OK)
    {
        err = ctx.extension().apply(config_root, cfg, session);
    }
    if (err == ESP_OK)
    {
        err = applyTimeSection(cJSON_GetObjectItem(config_root, "time"), session);
    }
    if (err == ESP_OK)
    {
        applyPoolSection(cJSON_GetObjectItem(config_root, "pool"), cfg, session);
        applyPowerDomainSection(cJSON_GetObjectItem(config_root, "power_domain"), cfg, session);
        err = applyMiningSection(cJSON_GetObjectItem(config_root, "mining"), cfg, session);
    }
    if (err == ESP_OK)
    {
        err = applyThermalSection(ctx, cJSON_GetObjectItem(config_root, "thermal"), cfg, session);
    }
    if (err != ESP_OK)
    {
        // failRuntime wrote the message and freed the tree.
        return err;
    }

    applySystemSection(cJSON_GetObjectItem(config_root, "system"), cfg, session);
    return session.finish(power_domain_update_seen);
}

void GatewayConfigApplier::deferredWifiReconnectTask(void *arg)
{
    GatewayConfigApplier &self = *static_cast<GatewayConfigApplier *>(arg);
    PMWifi::WiFiManager *wifi_mgr = self.context_.wifi();
    vTaskDelay(pdMS_TO_TICKS(kApiWifiReconnectDelayMs));

    if (wifi_mgr != nullptr)
    {
        esp_err_t reconnect_err = wifi_mgr->reconnectWithConfiguredCredentials();
        if (reconnect_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to reconnect WiFi after gateway update: %s",
                     esp_err_to_name(reconnect_err));
        }
    }

    PMHelpers::logCurrentTaskStackWatermark(TAG, "wifi_reconnect_api",
                                            kWifiReconnectTaskStackBytes,
                                            &self.wifi_reconnect_stack_watch_);
    self.wifi_reconnect_task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

esp_err_t GatewayConfigApplier::scheduleWifiReconnect()
{
    PMWifi::WiFiManager *wifi_mgr = context_.wifi();
    if (wifi_mgr == nullptr)
    {
        ESP_LOGW(TAG, "WiFi reconnect requested but WiFi manager is unavailable");
        return ESP_ERR_NOT_FOUND;
    }

    if (wifi_reconnect_task_handle_ != nullptr)
    {
        ESP_LOGW(TAG, "Deferred WiFi reconnect already scheduled");
        return ESP_OK;
    }

    wifi_reconnect_task_handle_ = xTaskCreateStatic(
        deferredWifiReconnectTask, "wifi_reconnect_api", kWifiReconnectTaskStackBytes,
        this, tskIDLE_PRIORITY + 2U, wifi_reconnect_task_stack_,
        &wifi_reconnect_task_storage_);
    if (wifi_reconnect_task_handle_ == nullptr)
    {
        ESP_LOGW(TAG, "Failed to schedule deferred WiFi reconnect task");
        return ESP_FAIL;
    }

    return ESP_OK;
}

} // namespace PMGateway
