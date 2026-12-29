// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_json.cpp
 * @brief The "config" object of GET /api/config and /api/gateway
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_config_json.h"
#include "gateway/device_gateway.h"
#include "gateway/firmware_update_service.h"
#include "gateway/gateway_config_common.h"
#include "gateway/gateway_context.h"
#include "gateway/gateway_extension.h"
#include "gateway/gateway_thermal_config.h"
#include "gateway/timezone_service.h"
#include "asic/asic_interface.h"
#include "core/config_manager.h"
#include "core/input_validation.h"
#include "core/generated/board_config.h"
#include "core/mining_mode_settings.h"
#include "mining/dvfs_controller.h"
#include "pool/pool_nvs_keys.h"
#include "power_domain/power_domain_nvs_keys.h"
#include "thermal/thermal_controller.h"
#include "thermal/thermal_settings.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "voltage_regulator/vr_interface.h"
#include "wifi/wifi_manager.h"
#include "wifi/wifi_nvs_keys.h"
#include "cJSON.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace PMGateway
{

namespace
{

using VrSpan = GatewayVrSpan;

// The "config" object of GET /api/config and /api/gateway, one helper per section. Each emits its
// fields in a fixed order; populateConfigJson runs them in section order. populateConfigJson is a
// GatewayConfigJson member in its own file, so it is never inlined into buildUnifiedJson, whose
// frame would otherwise hold its locals under appendSupplementalStatusJson, the deepest httpd chain
// of a GET (-fstack-usage).

static constexpr const char *kNvsKeyAsicFrequency = PMMining::DvfsController::kNvsKeyAsicFrequency;

static constexpr const char *kNvsKeyAsicTrimSteps = PMMining::DvfsController::kNvsKeyAsicTrimSteps;

static constexpr const char *kNvsKeyVrFrequency = PMMining::DvfsController::kNvsKeyVrFrequency;

static constexpr const char *kNvsKeyVrSlewRate = PMMining::DvfsController::kNvsKeyVrSlewRate;

static uint32_t resolveDefaultVrSwitchingFrequencyKHz(const PMGateway::GatewayContext &ctx,
                                                      const BoardConfig::VRConfig *primary_vr_cfg)
{
    // The silicon-default fallback comes from the driver now (TPS536 parts
    // report their datasheet 500 kHz); the board yaml still wins.
    return PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(primary_vr_cfg,
                                                                     ctx.primaryVoltageControlVr());
}

static uint32_t resolveDefaultVrSlewRateUvPerUs(const BoardConfig::VRConfig *primary_vr_cfg)
{
    if (primary_vr_cfg == nullptr)
    {
        return 0U;
    }

    return primary_vr_cfg->default_slew_rate_uv_per_us;
}

static bool urlImpliesTls(const char *url)
{
    if (url == nullptr || url[0] == '\0')
    {
        return false;
    }

    return (std::strncmp(url, "stratum+ssl://", 14U) == 0) ||
           (std::strncmp(url, "stratum+tls://", 14U) == 0);
}

static void appendConfigAvailabilityJson(const PMGateway::GatewayContext &ctx, cJSON *root)
{
    cJSON *availability = cJSON_AddObjectToObject(root, "availability");
    cJSON_AddBoolToObject(availability, "pool", boardHasPoolSupport());
    cJSON_AddBoolToObject(availability, "wifi", boardHasWifiSupport() || (ctx.wifi() != nullptr));
    cJSON_AddBoolToObject(availability, "mining",
                          boardHasAsicSupport() || boardHasVrSupport());
    cJSON_AddBoolToObject(availability, "mining_frequency", boardHasAsicSupport());
    cJSON_AddBoolToObject(availability, "mining_voltage", boardHasVrSupport());
    cJSON_AddBoolToObject(availability, "mining_trim", boardHasVrTrimSupport(ctx));
    cJSON_AddBoolToObject(availability, "mining_vr_frequency", boardHasVrFrequencySupport(ctx));
    cJSON_AddBoolToObject(availability, "mining_vr_slew_rate", boardHasVrSlewRateSupport(ctx));
    cJSON_AddBoolToObject(availability, "power_domain", boardHasPowerDomainSupport());
    cJSON_AddBoolToObject(availability, "cooling", boardHasFanSupport());
    cJSON_AddBoolToObject(availability, "thermal_thresholds",
                          boardHasThermalThresholdSupport());
    cJSON_AddBoolToObject(availability, "thermal_asic", isConfiguredThermalZone("asic"));
    cJSON_AddBoolToObject(availability, "thermal_voltage_regulator",
                          isConfiguredThermalZone("voltage_regulator"));
    ctx.extension().appendAvailability(availability);
    cJSON_AddBoolToObject(availability, "system", true);
    cJSON_AddBoolToObject(availability, "time", boardHasWifiSupport());
    cJSON_AddBoolToObject(availability, "ota", ctx.otaEnabled());
    cJSON_AddBoolToObject(availability, "update_check", PMGateway::FirmwareUpdateService::instance().isSupported());
}

/// What one pool endpoint reports for a field it has not stored. A nullptr URL or username
/// means no default: the field reads empty and nothing is stored.
struct PoolEndpointDefaults
{
    const char *url;
    const char *username;
    const char *password;
    bool use_tls;
    uint32_t suggest_difficulty;
};

/// The board's pool settings as defaults. The primary takes only its password, TLS and
/// difficulty from the board (@p with_url_and_user false); the fallback takes all of them.
static PoolEndpointDefaults boardPoolDefaults(const BoardConfig::PoolServerConfig *server,
                                              bool with_url_and_user)
{
    PoolEndpointDefaults defaults = {nullptr, nullptr, "", false, 0U};
    if (with_url_and_user)
    {
        defaults.url = (server != nullptr && server->url != nullptr) ? server->url : "";
        defaults.username =
            (server != nullptr && server->username != nullptr) ? server->username : "";
    }
    if (server != nullptr)
    {
        if (server->password != nullptr)
        {
            defaults.password = server->password;
        }
        defaults.use_tls = server->use_tls;
        defaults.suggest_difficulty = server->suggest_difficulty;
    }
    return defaults;
}

/// One pool endpoint's stored fields, in the order GET /api/config has always listed them.
static void appendPoolEndpointJson(cJSON *endpoint, PMCore::ConfigManager &cfg,
                                   const PMPool::PoolEndpointKeys &keys,
                                   const PoolEndpointDefaults &defaults)
{
    char url[128] = {};
    size_t url_len = sizeof(url);
    cfg.getString(keys.url, url, &url_len, defaults.url);
    cJSON_AddStringToObject(endpoint, "url", url);

    char user[128] = {};
    size_t user_len = sizeof(user);
    cfg.getString(keys.user, user, &user_len, defaults.username);
    cJSON_AddStringToObject(endpoint, "username", user);

    char pass[64] = {};
    size_t pass_len = sizeof(pass);
    cfg.getString(keys.pass, pass, &pass_len, defaults.password);
    // Never the password itself: this answer goes to anyone on the LAN.
    cJSON_AddBoolToObject(endpoint, "password_set", pass[0] != '\0');

    bool use_tls = defaults.use_tls;
    if (urlImpliesTls(url))
    {
        use_tls = true;
    }
    cJSON_AddBoolToObject(endpoint, "use_tls", use_tls);

    bool skip_cert_verify = false;
    cfg.getBool(keys.skip_cert_verify, &skip_cert_verify, false);
    cJSON_AddBoolToObject(endpoint, "skip_cert_verify", skip_cert_verify);

    uint32_t suggest_difficulty = defaults.suggest_difficulty;
    cfg.getUint32(keys.suggest_difficulty, &suggest_difficulty, defaults.suggest_difficulty);
    cJSON_AddNumberToObject(endpoint, "suggest_difficulty", suggest_difficulty);
}

/// "pool": the primary's fields, then "pool.fallback" (stored, or the board's fallback).
static void appendPoolConfigJson(cJSON *root, PMCore::ConfigManager &cfg)
{
    cJSON *pool = cJSON_AddObjectToObject(root, "pool");
    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    appendPoolEndpointJson(pool, cfg, PMPool::POOL_PRIMARY_KEYS,
                           boardPoolDefaults((pool_cfg != nullptr) ? &pool_cfg->primary : nullptr,
                                             false));
    cJSON *fallback = cJSON_AddObjectToObject(pool, "fallback");
    appendPoolEndpointJson(fallback, cfg, PMPool::POOL_FALLBACK_KEYS,
                           boardPoolDefaults((pool_cfg != nullptr) ? &pool_cfg->fallback : nullptr,
                                             true));
}

static void appendWifiConfigJson(cJSON *root, PMCore::ConfigManager &cfg)
{
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    char ssid[33] = {};
    size_t ssid_len = sizeof(ssid);
    cfg.getString(PMWifi::NVS_KEY_WIFI_SSID, ssid, &ssid_len);
    cJSON_AddStringToObject(wifi, "ssid", ssid);
    const BoardConfig::WiFiConfig *wifi_cfg = BoardConfig::getWiFiConfig();
    char hostname[PMWifi::kMaxHostnameLength] = {};
    size_t hostname_len = sizeof(hostname);
    const char *default_hostname =
        (wifi_cfg != nullptr && wifi_cfg->hostname != nullptr) ? wifi_cfg->hostname : "";
    cfg.getString(PMWifi::NVS_KEY_WIFI_HOST, hostname, &hostname_len, default_hostname);
    // The name in use: an empty stored one (older firmware kept a blank wizard field) is the
    // board's default.
    cJSON_AddStringToObject(wifi, "hostname",
                            PMCore::effectiveDhcpHostname(hostname, default_hostname));
}

static void appendTimeConfigJson(cJSON *root)
{
    cJSON *time = cJSON_AddObjectToObject(root, "time");
    PMGateway::TimezonePersistedConfig tz = {};
    (void)PMGateway::timezoneLoadPersisted(&tz);
    cJSON_AddStringToObject(time, "iana", (tz.iana[0] != '\0') ? tz.iana : "UTC");
    cJSON_AddStringToObject(time, "source", tz.source);
    cJSON_AddBoolToObject(time, "guess_done", tz.guess_done);
}

/// The first power domain's requested contract, stored and board default; an empty object
/// on a board without one.
static void appendPowerDomainConfigJson(cJSON *root, PMCore::ConfigManager &cfg)
{
    cJSON *power_domain = cJSON_AddObjectToObject(root, "power_domain");
    const BoardConfig::PowerDomainConfig *power_domains = BoardConfig::getPowerDomainConfigs();
    const size_t power_domain_count = BoardConfig::getPowerDomainCount();
    if (power_domain_count > 0U && power_domains != nullptr)
    {
        const BoardConfig::PowerDomainConfig &pd_cfg = power_domains[0];
        uint32_t requested_voltage_mv = pd_cfg.requested_voltage_mv;
        uint32_t requested_current_ma = pd_cfg.requested_current_ma;
        cfg.getUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_VOLTAGE_MV, &requested_voltage_mv,
                      pd_cfg.requested_voltage_mv);
        cfg.getUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_CURRENT_MA, &requested_current_ma,
                      pd_cfg.requested_current_ma);

        cJSON_AddStringToObject(power_domain, "name",
                                (pd_cfg.name != nullptr) ? pd_cfg.name : "");
        cJSON_AddStringToObject(power_domain, "platform",
                                (pd_cfg.platform != nullptr) ? pd_cfg.platform : "");
        cJSON_AddNumberToObject(power_domain, "requested_voltage_mv", requested_voltage_mv);
        cJSON_AddNumberToObject(power_domain, "requested_current_ma", requested_current_ma);
        cJSON_AddNumberToObject(power_domain, "default_requested_voltage_mv",
                                pd_cfg.requested_voltage_mv);
        cJSON_AddNumberToObject(power_domain, "default_requested_current_ma",
                                pd_cfg.requested_current_ma);
    }
}

/// "mode" and the effective "mode_presets" (stored overrides on the board presets).
static void appendMiningModeConfigJson(cJSON *mining, PMCore::ConfigManager &cfg)
{
    char current_mode_id[PMCore::kMiningModeIdMaxLength] = {};
    PMCore::loadCurrentMiningModeId(cfg, current_mode_id, sizeof(current_mode_id));
    cJSON_AddStringToObject(mining, "mode", current_mode_id);

    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    if (mode_cfgs != nullptr && mode_count > 0U)
    {
        cJSON *mode_presets = cJSON_AddArrayToObject(mining, "mode_presets");
        for (size_t i = 0U; i < mode_count; i++)
        {
            PMCore::EffectiveMiningModePreset effective_preset = {};
            if (!PMCore::loadEffectiveMiningModePresetByIndex(cfg, i, &effective_preset))
            {
                continue;
            }
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", effective_preset.id);
            cJSON_AddNumberToObject(item, "frequency_mhz", effective_preset.frequency_mhz);
            cJSON_AddNumberToObject(item, "voltage_mv", effective_preset.voltage_mv);
            if (effective_preset.vr_frequency_khz > 0U)
            {
                cJSON_AddNumberToObject(item, "vr_frequency_khz",
                                        effective_preset.vr_frequency_khz);
            }
            cJSON_AddItemToArray(mode_presets, item);
        }
    }
}

/// The stored ASIC frequency and each ASIC's board limits.
static void appendAsicConfigJson(cJSON *mining, PMCore::ConfigManager &cfg)
{
    size_t asic_count = BoardConfig::getAsicCount();
    const BoardConfig::AsicConfig *all_asic_cfgs = BoardConfig::getAsicConfigs();
    if (asic_count > 0U)
    {
        uint32_t nvs_freq = 0;
        cfg.getUint32(kNvsKeyAsicFrequency, &nvs_freq, all_asic_cfgs[0].default_frequency);
        cJSON_AddNumberToObject(mining, "frequency", nvs_freq);

        cJSON *asic_arr = cJSON_AddArrayToObject(mining, "asic_configs");
        for (size_t i = 0; i < asic_count; i++)
        {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", all_asic_cfgs[i].name);
            cJSON_AddNumberToObject(item, "min_frequency", all_asic_cfgs[i].min_frequency);
            cJSON_AddNumberToObject(item, "max_frequency", all_asic_cfgs[i].max_frequency);
            cJSON_AddNumberToObject(item, "default_frequency",
                                    all_asic_cfgs[i].default_frequency);
            // Needed to compute nominal hashrate (small_core_count x
            // frequency) host-side, so sweep tooling does not carry its own
            // copy of the number and drift from the board YAML.
            cJSON_AddNumberToObject(item, "small_core_count",
                                    all_asic_cfgs[i].small_core_count);
            cJSON_AddItemToArray(asic_arr, item);
        }

        cJSON_AddNumberToObject(mining, "min_frequency", all_asic_cfgs[0].min_frequency);
        cJSON_AddNumberToObject(mining, "max_frequency", all_asic_cfgs[0].max_frequency);
    }
}

/// The stored trim, clamped to the protocol range, on a board whose regulator trims.
static void appendTrimStepsConfigJson(const PMGateway::GatewayContext &ctx, cJSON *mining,
                                      PMCore::ConfigManager &cfg,
                                      const BoardConfig::VRConfig *primary_vr_cfg)
{
    int32_t default_trim_steps = primary_vr_cfg->default_trim_steps;
    if (default_trim_steps < kAsicTrimStepsMin || default_trim_steps > kAsicTrimStepsMax)
    {
        default_trim_steps = 0;
    }

    if (boardHasVrTrimSupport(ctx))
    {
        int32_t nvs_trim_steps = default_trim_steps;
        cfg.getInt32(kNvsKeyAsicTrimSteps, &nvs_trim_steps, default_trim_steps);
        if (nvs_trim_steps < kAsicTrimStepsMin || nvs_trim_steps > kAsicTrimStepsMax)
        {
            nvs_trim_steps = default_trim_steps;
        }
        cJSON_AddNumberToObject(mining, "trim_steps", nvs_trim_steps);
    }
}

/// The stored VR switching frequency and the first voltage-control regulator's range; the
/// stored value falls back to the default, then the running one, when out of range.
static void appendVrSwitchingFrequencyJson(const PMGateway::GatewayContext &ctx, cJSON *mining,
                                           PMCore::ConfigManager &cfg,
                                           const BoardConfig::VRConfig *primary_vr_cfg,
                                           const VrSpan &vr_comps)
{
    uint32_t default_vr_frequency_khz = resolveDefaultVrSwitchingFrequencyKHz(ctx, primary_vr_cfg);
    uint32_t min_vr_frequency_khz = 0U;
    uint32_t max_vr_frequency_khz = 0U;
    uint32_t runtime_vr_frequency_khz = 0U;
    const PMVoltageRegulator::IVoltageRegulator *vr =
        PMGateway::findVrSwitchingFrequencyRange(vr_comps, &min_vr_frequency_khz,
                                                 &max_vr_frequency_khz);
    if (vr != nullptr)
    {
        runtime_vr_frequency_khz = vr->getSwitchingFrequencyKHz();
        if (default_vr_frequency_khz == 0U)
        {
            default_vr_frequency_khz = runtime_vr_frequency_khz;
        }
    }

    if (default_vr_frequency_khz > 0U)
    {
        uint32_t nvs_vr_frequency_khz = default_vr_frequency_khz;
        cfg.getUint32(kNvsKeyVrFrequency, &nvs_vr_frequency_khz, default_vr_frequency_khz);
        if (nvs_vr_frequency_khz < min_vr_frequency_khz ||
            nvs_vr_frequency_khz > max_vr_frequency_khz)
        {
            if (default_vr_frequency_khz >= min_vr_frequency_khz &&
                default_vr_frequency_khz <= max_vr_frequency_khz)
            {
                nvs_vr_frequency_khz = default_vr_frequency_khz;
            }
            else
            {
                nvs_vr_frequency_khz = runtime_vr_frequency_khz;
            }
        }
        if (nvs_vr_frequency_khz > 0U)
        {
            cJSON_AddNumberToObject(mining, "vr_frequency_khz", nvs_vr_frequency_khz);
            cJSON_AddNumberToObject(mining, "min_vr_frequency_khz", min_vr_frequency_khz);
            cJSON_AddNumberToObject(mining, "max_vr_frequency_khz", max_vr_frequency_khz);
        }
    }
}

/// The stored VR slew rate and its range, with the same fallbacks as the switching frequency.
static void appendVrSlewRateJson(cJSON *mining, PMCore::ConfigManager &cfg,
                                 const BoardConfig::VRConfig *primary_vr_cfg,
                                 const VrSpan &vr_comps)
{
    uint32_t default_vr_slew_rate_uv_per_us =
        resolveDefaultVrSlewRateUvPerUs(primary_vr_cfg);
    float min_vr_slew_rate_mv_per_us = 0.0f;
    float max_vr_slew_rate_mv_per_us = 0.0f;
    float runtime_vr_slew_rate_mv_per_us = 0.0f;
    const PMVoltageRegulator::IVoltageRegulator *vr = PMGateway::findVrSlewRateRange(
        vr_comps, &min_vr_slew_rate_mv_per_us, &max_vr_slew_rate_mv_per_us);
    if (vr != nullptr)
    {
        runtime_vr_slew_rate_mv_per_us = vr->getSlewRateMvPerUs();
        if (default_vr_slew_rate_uv_per_us == 0U)
        {
            default_vr_slew_rate_uv_per_us =
                static_cast<uint32_t>(std::lround(runtime_vr_slew_rate_mv_per_us *
                                                  1000.0f));
        }
    }

    if (default_vr_slew_rate_uv_per_us > 0U)
    {
        uint32_t nvs_vr_slew_rate_uv_per_us = default_vr_slew_rate_uv_per_us;
        cfg.getUint32(kNvsKeyVrSlewRate, &nvs_vr_slew_rate_uv_per_us,
                      default_vr_slew_rate_uv_per_us);
        float nvs_vr_slew_rate_mv_per_us =
            static_cast<float>(nvs_vr_slew_rate_uv_per_us) / 1000.0f;
        if (nvs_vr_slew_rate_mv_per_us < min_vr_slew_rate_mv_per_us ||
            nvs_vr_slew_rate_mv_per_us > max_vr_slew_rate_mv_per_us)
        {
            const float default_vr_slew_rate_mv_per_us =
                static_cast<float>(default_vr_slew_rate_uv_per_us) / 1000.0f;
            if (default_vr_slew_rate_mv_per_us >= min_vr_slew_rate_mv_per_us &&
                default_vr_slew_rate_mv_per_us <= max_vr_slew_rate_mv_per_us)
            {
                nvs_vr_slew_rate_mv_per_us = default_vr_slew_rate_mv_per_us;
            }
            else
            {
                nvs_vr_slew_rate_mv_per_us = runtime_vr_slew_rate_mv_per_us;
            }
        }
        if (nvs_vr_slew_rate_mv_per_us > 0.0f)
        {
            cJSON_AddNumberToObject(mining, "vr_slew_rate_mv_per_us",
                                    nvs_vr_slew_rate_mv_per_us);
            cJSON_AddNumberToObject(mining, "min_vr_slew_rate_mv_per_us",
                                    min_vr_slew_rate_mv_per_us);
            cJSON_AddNumberToObject(mining, "max_vr_slew_rate_mv_per_us",
                                    max_vr_slew_rate_mv_per_us);
        }
    }
}

/// "vr_configs": each regulator's board voltage limits, per ASIC.
static void appendVrConfigArray(cJSON *mining)
{
    size_t vr_count = BoardConfig::getVRCount();
    const BoardConfig::VRConfig *all_vr_cfgs = BoardConfig::getVRConfigs();
    cJSON *vr_arr = cJSON_AddArrayToObject(mining, "vr_configs");
    for (size_t i = 0; i < vr_count; i++)
    {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", all_vr_cfgs[i].name);
        cJSON_AddNumberToObject(
            item, "min_voltage",
            PMMining::DvfsController::railMvToPerAsicMv(all_vr_cfgs[i].min_voltage));
        cJSON_AddNumberToObject(
            item, "max_voltage",
            PMMining::DvfsController::railMvToPerAsicMv(all_vr_cfgs[i].max_voltage));
        cJSON_AddNumberToObject(
            item, "default_voltage",
            PMMining::DvfsController::railMvToPerAsicMv(all_vr_cfgs[i].default_voltage));
        cJSON_AddNumberToObject(item, "default_trim_steps",
                                all_vr_cfgs[i].default_trim_steps);
        cJSON_AddItemToArray(vr_arr, item);
    }
}

/// Report what the driver will accept rather than the protocol range, so the dashboard never
/// offers a trim it would reject.
static void appendTrimStepsRangeJson(cJSON *mining, const VrSpan &vr_comps)
{
    int32_t min_trim_steps = kAsicTrimStepsMin;
    int32_t max_trim_steps = kAsicTrimStepsMax;
    const PMVoltageRegulator::IVoltageRegulator *vr = PMGateway::firstVoltageControlVr(vr_comps);
    if ((vr != nullptr) &&
        (vr->getVoltageTrimStepsRange(&min_trim_steps, &max_trim_steps) != ESP_OK))
    {
        min_trim_steps = kAsicTrimStepsMin;
        max_trim_steps = kAsicTrimStepsMax;
    }
    cJSON_AddNumberToObject(mining, "min_trim_steps", min_trim_steps);
    cJSON_AddNumberToObject(mining, "max_trim_steps", max_trim_steps);
}

/// Everything from the primary voltage-control regulator; nothing on a board without one.
static void appendVrConfigJson(const PMGateway::GatewayContext &ctx, cJSON *mining,
                               PMCore::ConfigManager &cfg)
{
    const BoardConfig::VRConfig *primary_vr_cfg =
        PMVoltageRegulator::findPrimaryVoltageControlVrConfig();
    if (primary_vr_cfg != nullptr)
    {
        appendTrimStepsConfigJson(ctx, mining, cfg, primary_vr_cfg);

        {
            // Diagnostic knob: alternative ASIC init sequence, applied on
            // the next boot. 0 is the shipped sequence.
            uint32_t init_mask = 0U;
            cfg.getUint32(PMAsic::NVS_KEY_ASIC_INIT_MASK, &init_mask, 0U);
            cJSON_AddNumberToObject(mining, "asic_init_mask", init_mask);
        }

        // The persisted rail voltage, or the board default while NVS holds none.
        cJSON_AddNumberToObject(mining, "voltage",
                                PMMining::DvfsController::railMvToPerAsicMv(
                                    PMMining::DvfsController::configuredRailMv()));

        const VrSpan vr_comps = ctx.vrs();
        appendVrSwitchingFrequencyJson(ctx, mining, cfg, primary_vr_cfg, vr_comps);
        appendVrSlewRateJson(mining, cfg, primary_vr_cfg, vr_comps);
        appendVrConfigArray(mining);

        cJSON_AddNumberToObject(
            mining, "min_voltage",
            PMMining::DvfsController::railMvToPerAsicMv(primary_vr_cfg->min_voltage));
        cJSON_AddNumberToObject(
            mining, "max_voltage",
            PMMining::DvfsController::railMvToPerAsicMv(primary_vr_cfg->max_voltage));
        if (boardHasVrTrimSupport(ctx))
        {
            appendTrimStepsRangeJson(mining, vr_comps);
        }
    }
}

static void appendMiningConfigJson(const PMGateway::GatewayContext &ctx, cJSON *root,
                                   PMCore::ConfigManager &cfg)
{
    cJSON *mining = cJSON_AddObjectToObject(root, "mining");
    appendMiningModeConfigJson(mining, cfg);
    appendAsicConfigJson(mining, cfg);
    appendVrConfigJson(ctx, mining, cfg);
}

/// "zone_thresholds" for every board zone (running thresholds, else stored), plus the asic and
/// voltage_regulator zones again as objects.
static void appendZoneThresholdConfigJson(cJSON *thermal_json,
                                          const PMThermal::ThermalController *thermal,
                                          PMCore::ConfigManager &cfg)
{
    cJSON *zone_thresholds_json = cJSON_AddArrayToObject(thermal_json, "zone_thresholds");
    PMThermal::ZoneThresholdConfig asic_zone_cfg = {};
    PMThermal::ZoneThresholdConfig vr_zone_cfg = {};
    bool has_asic_zone_cfg = false;
    bool has_vr_zone_cfg = false;
    size_t threshold_count = BoardConfig::getThermalZoneThresholdCount();
    const BoardConfig::ThermalZoneThresholdConfig *board_thresholds =
        BoardConfig::getThermalZoneThresholds();
    for (size_t i = 0; i < threshold_count; i++)
    {
        const auto &entry = board_thresholds[i];
        PMThermal::ZoneThresholdConfig zone_cfg = {
            .warning_temp_c = entry.warning_temp_c,
            .critical_temp_c = entry.critical_temp_c,
            .shutdown_temp_c = entry.shutdown_temp_c,
        };

        bool loaded_from_controller = false;
        if (thermal != nullptr && thermal->getZoneThreshold(entry.zone, &zone_cfg) == ESP_OK)
        {
            loaded_from_controller = true;
        }

        if (!loaded_from_controller)
        {
            zone_cfg = PMThermal::loadZoneThreshold(cfg, entry);
        }

        cJSON *zone_item = cJSON_CreateObject();
        cJSON_AddStringToObject(zone_item, "zone", entry.zone);
        cJSON_AddNumberToObject(zone_item, "warning_temp", zone_cfg.warning_temp_c);
        cJSON_AddNumberToObject(zone_item, "critical_temp", zone_cfg.critical_temp_c);
        cJSON_AddNumberToObject(zone_item, "shutdown_temp", zone_cfg.shutdown_temp_c);
        cJSON_AddItemToArray(zone_thresholds_json, zone_item);

        if (std::strcmp(entry.zone, "asic") == 0)
        {
            asic_zone_cfg = zone_cfg;
            has_asic_zone_cfg = true;
        }
        else if (std::strcmp(entry.zone, "voltage_regulator") == 0)
        {
            vr_zone_cfg = zone_cfg;
            has_vr_zone_cfg = true;
        }
    }

    if (has_asic_zone_cfg)
    {
        cJSON *asic_zone_json = cJSON_AddObjectToObject(thermal_json, "asic");
        cJSON_AddNumberToObject(asic_zone_json, "warning_temp", asic_zone_cfg.warning_temp_c);
        cJSON_AddNumberToObject(asic_zone_json, "critical_temp", asic_zone_cfg.critical_temp_c);
        cJSON_AddNumberToObject(asic_zone_json, "shutdown_temp", asic_zone_cfg.shutdown_temp_c);
    }
    if (has_vr_zone_cfg)
    {
        cJSON *vr_zone_json = cJSON_AddObjectToObject(thermal_json, "voltage_regulator");
        cJSON_AddNumberToObject(vr_zone_json, "warning_temp", vr_zone_cfg.warning_temp_c);
        cJSON_AddNumberToObject(vr_zone_json, "critical_temp", vr_zone_cfg.critical_temp_c);
        cJSON_AddNumberToObject(vr_zone_json, "shutdown_temp", vr_zone_cfg.shutdown_temp_c);
    }
}

static void appendThermalConfigJson(const PMGateway::GatewayContext &ctx, cJSON *root,
                                    PMCore::ConfigManager &cfg)
{
    cJSON *thermal_json = cJSON_AddObjectToObject(root, "thermal");
    auto *thermal = ctx.thermal();
    // The running configuration; without a controller, what the next boot would load.
    const PMThermal::ThermalConfig tcfg = (thermal != nullptr)
                                              ? thermal->getConfig()
                                              : PMThermal::loadThermalConfig(cfg, false);
    const uint8_t fan_min_speed = tcfg.min_fan_speed;
    const uint8_t fan_max_speed = tcfg.max_fan_speed;
    const float hysteresis_c = tcfg.hysteresis_c;
    const uint32_t poll_interval_ms = tcfg.poll_interval_ms;
    const float pid_target_temp_c = tcfg.pid_target_temp_c;
    const float pid_kp = tcfg.pid_kp;
    const float pid_ki = tcfg.pid_ki;
    const float pid_kd = tcfg.pid_kd;

    PMGateway::addFanSpeedJson(thermal_json, fan_min_speed, fan_max_speed);
    cJSON_AddNumberToObject(thermal_json, "hysteresis_c", hysteresis_c);
    cJSON_AddNumberToObject(thermal_json, "poll_interval_ms", poll_interval_ms);
    cJSON_AddNumberToObject(thermal_json, "pid_target_temp_c", pid_target_temp_c);
    cJSON_AddNumberToObject(thermal_json, "pid_target_temp_min_c",
                            PMThermal::kPidTargetTempMinC);
    cJSON_AddNumberToObject(thermal_json, "pid_target_temp_max_c",
                            PMThermal::kPidTargetTempMaxC);
    cJSON_AddNumberToObject(thermal_json, "pid_kp", pid_kp);
    cJSON_AddNumberToObject(thermal_json, "pid_ki", pid_ki);
    cJSON_AddNumberToObject(thermal_json, "pid_kd", pid_kd);

    appendZoneThresholdConfigJson(thermal_json, thermal, cfg);
}

static void appendSystemConfigJson(const PMGateway::GatewayContext &ctx, cJSON *root,
                                   PMCore::ConfigManager &cfg)
{
    cJSON *system_json = cJSON_AddObjectToObject(root, "system");
    bool self_test = false;
    cfg.getBool(PMGateway::NVS_KEY_SELF_TEST, &self_test, false);
    cJSON_AddBoolToObject(system_json, "self_test", self_test);
    cJSON_AddBoolToObject(system_json, "ota_enabled", ctx.otaEnabled());
    cJSON_AddBoolToObject(system_json, "auto_update", PMGateway::autoUpdateEnabled());
    bool update_rc = false;
    cfg.getBool(PMGateway::NVS_KEY_UPDATE_RC, &update_rc, false);
    cJSON_AddBoolToObject(system_json, "update_rc", update_rc);
}

} // namespace

void GatewayConfigJson::populateConfigJson(cJSON *root, PMCore::ConfigManager &cfg) const
{
    const GatewayContext &ctx = context_;
    if (root == nullptr)
    {
        return;
    }

    appendConfigAvailabilityJson(ctx, root);
    appendPoolConfigJson(root, cfg);
    appendWifiConfigJson(root, cfg);
    ctx.extension().appendConfig(root, cfg);
    if (boardHasWifiSupport())
    {
        appendTimeConfigJson(root);
    }
    appendPowerDomainConfigJson(root, cfg);
    appendMiningConfigJson(ctx, root, cfg);
    appendThermalConfigJson(ctx, root, cfg);
    appendSystemConfigJson(ctx, root, cfg);
}

} // namespace PMGateway
