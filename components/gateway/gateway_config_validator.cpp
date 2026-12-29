// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_validator.cpp
 * @brief Checks a whole POST /api/config (or /api/gateway) request before anything is saved
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_config_validator.h"
#include "gateway/device_gateway.h"
#include "gateway/gateway_config_common.h"
#include "gateway/gateway_context.h"
#include "gateway/gateway_extension.h"
#include "gateway/gateway_thermal_config.h"
#include "gateway/timezone_service.h"
#include "gateway/timezone_service_parse.h"
#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "core/generated/timezone_catalog_generated.h"
#include "core/input_validation.h"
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
#include "esp_attr.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace PMGateway
{

namespace
{

static bool validateStringNode(cJSON *node, const char *field_name,
                               PMGateway::GatewayApplyResult *out_result)
{
    if (node == nullptr)
    {
        return true;
    }

    if (!cJSON_IsString(node) || node->valuestring == nullptr)
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s must be a string", field_name);
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

// The three pool string checks are noinline: with one endpoint helper each has one call
// site, and GCC inlined them, message buffers and all, into a 528 B frame.
static __attribute__((noinline)) bool validatePoolUrlNode(cJSON *node, const char *field_name,
                                                          bool allow_empty,
                                                          PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }

    if (node == nullptr)
    {
        return true;
    }

    const char *value = node->valuestring;
    if (value[0] == '\0' && allow_empty)
    {
        return true;
    }

    char host[128] = {};
    uint16_t port = 0U;
    bool use_tls = false;
    if (!PMCore::parseAndValidateStratumUrl(value, host, sizeof(host), &port, &use_tls))
    {
        // Names what parseScheme() accepts, bare host included.
        char message[160] = {};
        std::snprintf(message, sizeof(message),
                      "%s invalid (expected host[:port] or stratum+tcp://, stratum+ssl://, "
                      "stratum2+tcp:// or stratum2+noise:// host[:port])",
                      field_name);
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static __attribute__((noinline)) bool validatePoolUsernameNode(cJSON *node, const char *field_name,
                                                               bool allow_empty, const char *pool_url,
                                                               PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }
    if (node == nullptr)
    {
        return true;
    }

    const char *value = node->valuestring;
    if (value[0] == '\0' && allow_empty)
    {
        return true;
    }

    if (!PMCore::isValidPoolUsername(value))
    {
        char message[160] = {};
        std::snprintf(message, sizeof(message),
                      "%s invalid (1-%lu printable ASCII chars, no spaces/control chars)",
                      field_name, static_cast<unsigned long>(PMCore::kPoolUsernameMaxLength));
        setBadRequest(out_result, message);
        return false;
    }

    if (pool_url != nullptr && PMCore::doesPoolRequireAddressUsername(pool_url) &&
        !PMCore::isValidAddressWorkerUsername(value))
    {
        char message[192] = {};
        std::snprintf(message, sizeof(message),
                      "%s invalid for this pool (expected <bitcoin_address>.<worker>)",
                      field_name);
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static __attribute__((noinline)) bool validatePoolPasswordNode(cJSON *node, const char *field_name,
                                                               PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }
    if (node == nullptr)
    {
        return true;
    }

    const char *value = node->valuestring;
    if (!PMCore::isValidPoolPassword(value))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s invalid (max %lu chars, no control chars)",
                      field_name, static_cast<unsigned long>(PMCore::kPoolPasswordMaxLength));
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static bool validateWiFiSsidNode(cJSON *node, const char *field_name, bool allow_empty,
                                 PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }
    if (node == nullptr)
    {
        return true;
    }

    if (!PMCore::isValidWiFiSsid(node->valuestring, allow_empty))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s invalid (1-%lu chars, no control chars)",
                      field_name, static_cast<unsigned long>(PMCore::kWifiSsidMaxLength));
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static bool validateWiFiPasswordNode(cJSON *node, const char *field_name, bool allow_empty,
                                     PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }
    if (node == nullptr)
    {
        return true;
    }

    if (!PMCore::isValidWiFiPassword(node->valuestring, allow_empty))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s invalid (max %lu chars, no control chars)",
                      field_name, static_cast<unsigned long>(PMCore::kWifiPasswordMaxLength));
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static bool validateWiFiHostnameNode(cJSON *node, const char *field_name, bool allow_empty,
                                     PMGateway::GatewayApplyResult *out_result)
{
    if (!validateStringNode(node, field_name, out_result))
    {
        return false;
    }
    if (node == nullptr)
    {
        return true;
    }

    if (!PMCore::isValidDhcpHostname(node->valuestring, allow_empty))
    {
        char message[160] = {};
        std::snprintf(message, sizeof(message),
                      "%s invalid (1-%lu chars, letters/digits/hyphen only, no leading or trailing hyphen)",
                      field_name, static_cast<unsigned long>(PMCore::kWifiHostnameMaxLength));
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static bool validateOptionalUint32Node(cJSON *node, const char *field_name,
                                       PMGateway::GatewayApplyResult *out_result)
{
    if (node == nullptr)
    {
        return true;
    }

    if (!cJSON_IsNumber(node) || !std::isfinite(node->valuedouble) || node->valuedouble < 0.0 ||
        node->valuedouble > static_cast<double>(UINT32_MAX))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s invalid (must be finite number in [0,%lu])",
                      field_name, static_cast<unsigned long>(UINT32_MAX));
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

static bool validateThermalThresholdOrder(float warning_temp_c, float critical_temp_c,
                                          float shutdown_temp_c)
{
    return (warning_temp_c < critical_temp_c) && (critical_temp_c < shutdown_temp_c);
}

// Each validate*Section below accepts an absent section. It returns ESP_OK, or the error the
// request ends with, the message (and bad_request) already set.

static esp_err_t validateWifiSection(cJSON *wifi, PMGateway::GatewayApplyResult *out_result)
{
    if (wifi == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(wifi))
    {
        setBadRequest(out_result, "wifi must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    cJSON *pass = cJSON_GetObjectItem(wifi, "password");
    cJSON *hostname = cJSON_GetObjectItem(wifi, "hostname");

    if (!validateWiFiSsidNode(ssid, "wifi.ssid", false, out_result) ||
        !validateWiFiPasswordNode(pass, "wifi.password", true, out_result) ||
        !validateWiFiHostnameNode(hostname, "wifi.hostname", true, out_result))
    {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

/// One pool endpoint's field names, as error messages name them.
struct PoolEndpointFieldNames
{
    const char *url;
    const char *username;
    const char *password;
    const char *suggest_difficulty;
    const char *skip_cert_verify;
};

static constexpr PoolEndpointFieldNames kPrimaryPoolFieldNames = {
    "pool.url", "pool.username", "pool.password", "pool.suggest_difficulty",
    "pool.skip_cert_verify"};
static constexpr PoolEndpointFieldNames kFallbackPoolFieldNames = {
    "pool.fallback.url", "pool.fallback.username", "pool.fallback.password",
    "pool.fallback.suggest_difficulty", "pool.fallback.skip_cert_verify"};

// One pool endpoint (the primary fields in "pool", or "pool.fallback"). The username rule depends
// on the endpoint's URL: the one sent, else the saved one, else the board's. always_inline, like
// validatePoolSection(): out of line, this helper and the section would each take a frame (the
// 128 B URL buffer) under the validator, the deepest httpd chain of a POST. Inlined, both copies
// share one slot in validateUnifiedJsonRequest()'s frame.
static inline __attribute__((always_inline)) esp_err_t
validatePoolEndpoint(cJSON *endpoint, const PoolEndpointFieldNames &names,
                     const PMPool::PoolEndpointKeys &keys,
                     const BoardConfig::PoolServerConfig *server, PMCore::ConfigManager &cfg,
                     PMGateway::GatewayApplyResult *out_result)
{
    cJSON *url = cJSON_GetObjectItem(endpoint, "url");
    cJSON *user = cJSON_GetObjectItem(endpoint, "username");
    cJSON *pass = cJSON_GetObjectItem(endpoint, "password");
    cJSON *suggest_difficulty = cJSON_GetObjectItem(endpoint, "suggest_difficulty");
    cJSON *skip_cert_verify = cJSON_GetObjectItem(endpoint, "skip_cert_verify");

    const char *default_url = (server != nullptr && server->url != nullptr) ? server->url : "";
    char effective_url[128] = {};
    if (cJSON_IsString(url) && url->valuestring != nullptr)
    {
        std::snprintf(effective_url, sizeof(effective_url), "%s", url->valuestring);
    }
    else
    {
        size_t effective_url_len = sizeof(effective_url);
        cfg.getString(keys.url, effective_url, &effective_url_len, default_url);
    }

    if (!validatePoolUrlNode(url, names.url, true, out_result) ||
        !validatePoolUsernameNode(user, names.username, false, effective_url, out_result) ||
        !validatePoolPasswordNode(pass, names.password, out_result) ||
        !validateOptionalUint32Node(suggest_difficulty, names.suggest_difficulty, out_result) ||
        !validateOptionalBoolNode(skip_cert_verify, names.skip_cert_verify, out_result))
    {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

// The primary fields, then pool.fallback.
static inline __attribute__((always_inline)) esp_err_t
validatePoolSection(cJSON *pool, PMCore::ConfigManager &cfg, PMGateway::GatewayApplyResult *out_result)
{
    if (pool == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(pool))
    {
        setBadRequest(out_result, "pool must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    const esp_err_t primary_err =
        validatePoolEndpoint(pool, kPrimaryPoolFieldNames, PMPool::POOL_PRIMARY_KEYS,
                             (pool_cfg != nullptr) ? &pool_cfg->primary : nullptr, cfg, out_result);
    if (primary_err != ESP_OK)
    {
        return primary_err;
    }

    cJSON *fallback = cJSON_GetObjectItem(pool, "fallback");
    if (fallback != nullptr && !cJSON_IsObject(fallback))
    {
        setBadRequest(out_result, "pool.fallback must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    if (cJSON_IsObject(fallback))
    {
        return validatePoolEndpoint(fallback, kFallbackPoolFieldNames, PMPool::POOL_FALLBACK_KEYS,
                                    (pool_cfg != nullptr) ? &pool_cfg->fallback : nullptr, cfg,
                                    out_result);
    }

    return ESP_OK;
}

static esp_err_t validateTimeSection(cJSON *time, PMGateway::GatewayApplyResult *out_result)
{
    if (time == nullptr)
    {
        return ESP_OK;
    }

    if (!boardHasWifiSupport())
    {
        setBadRequest(out_result, "time is not supported on this board");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cJSON_IsObject(time))
    {
        setBadRequest(out_result, "time must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *iana = cJSON_GetObjectItem(time, "iana");
    if (iana != nullptr)
    {
        if (!cJSON_IsString(iana) || iana->valuestring == nullptr ||
            iana->valuestring[0] == '\0' ||
            !PMCore::timezoneCatalogIsKnown(iana->valuestring))
        {
            setBadRequest(out_result, "time.iana must be a known IANA timezone");
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

static esp_err_t validatePowerDomainSection(cJSON *power_domain,
                                            PMGateway::GatewayApplyResult *out_result)
{
    if (power_domain == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(power_domain))
    {
        setBadRequest(out_result, "power_domain must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    if (!boardHasPowerDomainSupport())
    {
        setBadRequest(out_result, "power_domain is not configured on this board");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *requested_voltage =
        cJSON_GetObjectItem(power_domain, "requested_voltage_mv");
    cJSON *requested_current =
        cJSON_GetObjectItem(power_domain, "requested_current_ma");
    if (!validateOptionalUint32Node(requested_voltage,
                                    "power_domain.requested_voltage_mv", out_result) ||
        !validateOptionalUint32Node(requested_current,
                                    "power_domain.requested_current_ma", out_result))
    {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

// mining.mode_presets: board-defined ids, no duplicates, frequency and voltage in the board's range.
static esp_err_t validateModePresets(cJSON *mode_presets, PMGateway::GatewayApplyResult *out_result)
{
    if (!cJSON_IsArray(mode_presets))
    {
        setBadRequest(out_result, "mining.mode_presets must be an array");
        return ESP_ERR_INVALID_ARG;
    }

    const size_t asic_count = BoardConfig::getAsicCount();
    const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
    const BoardConfig::VRConfig *range_vr_cfg = PMVoltageRegulator::findPrimaryVoltageControlVrConfig();
    const uint32_t min_frequency =
        (asic_count > 0U && asic_cfgs != nullptr) ? asic_cfgs[0].min_frequency : 0U;
    const uint32_t max_frequency =
        (asic_count > 0U && asic_cfgs != nullptr) ? asic_cfgs[0].max_frequency : UINT32_MAX;
    const uint32_t min_voltage =
        (range_vr_cfg != nullptr)
            ? PMMining::DvfsController::railMvToPerAsicMv(range_vr_cfg->min_voltage)
            : 0U;
    const uint32_t max_voltage =
        (range_vr_cfg != nullptr)
            ? PMMining::DvfsController::railMvToPerAsicMv(range_vr_cfg->max_voltage)
            : UINT32_MAX;
    const int mode_preset_count = cJSON_GetArraySize(mode_presets);
    for (int i = 0; i < mode_preset_count; i++)
    {
        cJSON *mode_preset_json = cJSON_GetArrayItem(mode_presets, i);
        if (!cJSON_IsObject(mode_preset_json))
        {
            setBadRequest(out_result, "mining.mode_presets entries must be objects");
            return ESP_ERR_INVALID_ARG;
        }

        cJSON *preset_id = cJSON_GetObjectItem(mode_preset_json, "id");
        if (!cJSON_IsString(preset_id) || preset_id->valuestring == nullptr ||
            PMCore::findMiningModeConfigById(preset_id->valuestring) == nullptr)
        {
            setBadRequest(out_result,
                          "mining.mode_presets[].id must reference a board-defined preset");
            return ESP_ERR_INVALID_ARG;
        }

        for (int prev_idx = 0; prev_idx < i; prev_idx++)
        {
            cJSON *prev_mode_preset = cJSON_GetArrayItem(mode_presets, prev_idx);
            cJSON *prev_id = cJSON_GetObjectItem(prev_mode_preset, "id");
            if (cJSON_IsString(prev_id) && prev_id->valuestring != nullptr &&
                std::strcmp(prev_id->valuestring, preset_id->valuestring) == 0)
            {
                setBadRequest(out_result, "mining.mode_presets contains duplicate id");
                return ESP_ERR_INVALID_ARG;
            }
        }

        cJSON *frequency_mhz = cJSON_GetObjectItem(mode_preset_json, "frequency_mhz");
        cJSON *voltage_mv = cJSON_GetObjectItem(mode_preset_json, "voltage_mv");
        if (!validateOptionalUint32Node(frequency_mhz, "mining.mode_presets[].frequency_mhz",
                                        out_result) ||
            !validateOptionalUint32Node(voltage_mv, "mining.mode_presets[].voltage_mv",
                                        out_result))
        {
            return ESP_ERR_INVALID_ARG;
        }

        if (cJSON_IsNumber(frequency_mhz))
        {
            const uint32_t value = static_cast<uint32_t>(frequency_mhz->valuedouble);
            if (value < min_frequency || value > max_frequency)
            {
                setBadRequest(out_result, "mining.mode_presets[].frequency_mhz out of range");
                return ESP_ERR_INVALID_ARG;
            }
        }

        if (cJSON_IsNumber(voltage_mv))
        {
            const uint32_t value = static_cast<uint32_t>(voltage_mv->valuedouble);
            if (value < min_voltage || value > max_voltage)
            {
                setBadRequest(out_result, "mining.mode_presets[].voltage_mv out of range");
                return ESP_ERR_INVALID_ARG;
            }
        }

    }

    return ESP_OK;
}

// The raw writes: voltage, trim, the boot-time init mask and frequency.
static esp_err_t validateMiningRawFields(const PMGateway::GatewayContext &ctx, cJSON *mining_json,
                                         PMGateway::GatewayApplyResult *out_result)
{
    cJSON *voltage = cJSON_GetObjectItem(mining_json, "voltage");
    if (!validateOptionalUint32Node(voltage, "mining.voltage", out_result))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (voltage != nullptr)
    {
        const BoardConfig::VRConfig *voltage_vr_cfg = PMVoltageRegulator::findPrimaryVoltageControlVrConfig();
        if (voltage_vr_cfg != nullptr)
        {
            // A driver rejection here must reach the answer: 200 OK would claim a value that was
            // not persisted.
            const uint32_t value = static_cast<uint32_t>(voltage->valuedouble);
            if (value <
                    PMMining::DvfsController::railMvToPerAsicMv(voltage_vr_cfg->min_voltage) ||
                value >
                    PMMining::DvfsController::railMvToPerAsicMv(voltage_vr_cfg->max_voltage))
            {
                setBadRequest(out_result, "mining.voltage out of range");
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    cJSON *trim = cJSON_GetObjectItem(mining_json, "trim_steps");
    if (trim != nullptr)
    {
        if (!cJSON_IsNumber(trim))
        {
            setBadRequest(out_result, "trim_steps must be a number");
            return ESP_ERR_INVALID_ARG;
        }
        int32_t trim_steps = static_cast<int32_t>(trim->valuedouble);
        if (trim_steps < kAsicTrimStepsMin || trim_steps > kAsicTrimStepsMax)
        {
            out_result->bad_request = true;
            setResultMessage(out_result, "trim_steps out of range [-63,63]");
            return ESP_ERR_INVALID_ARG;
        }

        if (!boardHasVrTrimSupport(ctx))
        {
            setBadRequest(out_result,
                          "trim_steps is not supported by this voltage regulator");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }

    cJSON *init_mask = cJSON_GetObjectItem(mining_json, "asic_init_mask");
    if (init_mask != nullptr)
    {
        if (!cJSON_IsNumber(init_mask) || !(init_mask->valuedouble >= 0.0) ||
            !(init_mask->valuedouble <= 127.0))
        {
            setBadRequest(out_result, "asic_init_mask out of range [0,127]");
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *frequency = cJSON_GetObjectItem(mining_json, "frequency");
    if (frequency != nullptr)
    {
        if (!validateOptionalUint32Node(frequency, "mining.frequency", out_result))
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (!boardHasAsicSupport())
        {
            setBadRequest(out_result, "mining.frequency is not supported on this board");
            return ESP_ERR_INVALID_ARG;
        }
        const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
        const uint32_t value = static_cast<uint32_t>(frequency->valuedouble);
        if ((asic_cfgs != nullptr) &&
            ((value < asic_cfgs[0].min_frequency) || (value > asic_cfgs[0].max_frequency)))
        {
            setBadRequest(out_result, "mining.frequency out of range");
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

// VR switching frequency and slew rate are bounded by the running driver's own range,
// the same one GET /api/gateway reports as min_/max_vr_*.
static esp_err_t validateVrRangeFields(const PMGateway::GatewayContext &ctx, cJSON *mining_json,
                                       PMGateway::GatewayApplyResult *out_result)
{
    cJSON *vr_frequency = cJSON_GetObjectItem(mining_json, "vr_frequency_khz");
    if (vr_frequency != nullptr)
    {
        if (!validateOptionalUint32Node(vr_frequency, "mining.vr_frequency_khz", out_result))
        {
            return ESP_ERR_INVALID_ARG;
        }
        uint32_t min_khz = 0U;
        uint32_t max_khz = 0U;
        const bool range_known =
            (PMGateway::findVrSwitchingFrequencyRange(ctx.vrs(), &min_khz, &max_khz) != nullptr);
        if (!range_known)
        {
            setBadRequest(out_result,
                          "mining.vr_frequency_khz is not supported by this voltage regulator");
            return ESP_ERR_INVALID_ARG;
        }
        const uint32_t value = static_cast<uint32_t>(vr_frequency->valuedouble);
        if ((value < min_khz) || (value > max_khz))
        {
            setBadRequest(out_result, "mining.vr_frequency_khz out of range");
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *vr_slew = cJSON_GetObjectItem(mining_json, "vr_slew_rate_mv_per_us");
    if (vr_slew != nullptr)
    {
        if (!cJSON_IsNumber(vr_slew) || !std::isfinite(vr_slew->valuedouble))
        {
            setBadRequest(out_result, "mining.vr_slew_rate_mv_per_us must be a finite number");
            return ESP_ERR_INVALID_ARG;
        }
        float min_slew = 0.0f;
        float max_slew = 0.0f;
        const bool range_known =
            (PMGateway::findVrSlewRateRange(ctx.vrs(), &min_slew, &max_slew) != nullptr);
        if (!range_known)
        {
            setBadRequest(out_result,
                          "mining.vr_slew_rate_mv_per_us is not supported by this voltage regulator");
            return ESP_ERR_INVALID_ARG;
        }
        const float value = static_cast<float>(vr_slew->valuedouble);
        if ((value < min_slew) || (value > max_slew))
        {
            setBadRequest(out_result, "mining.vr_slew_rate_mv_per_us out of range");
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

static esp_err_t validateMiningSection(const PMGateway::GatewayContext &ctx, cJSON *mining_json,
                                       PMGateway::GatewayApplyResult *out_result)
{
    if (mining_json == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(mining_json))
    {
        setBadRequest(out_result, "mining must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *mode = cJSON_GetObjectItem(mining_json, "mode");
    if (mode != nullptr)
    {
        if (!cJSON_IsString(mode) || mode->valuestring == nullptr ||
            PMCore::findMiningModeConfigById(mode->valuestring) == nullptr)
        {
            setBadRequest(out_result, "mining.mode must reference a board-defined preset");
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *mode_presets = cJSON_GetObjectItem(mining_json, "mode_presets");
    if (mode_presets != nullptr)
    {
        const esp_err_t presets_err = validateModePresets(mode_presets, out_result);
        if (presets_err != ESP_OK)
        {
            return presets_err;
        }
    }

    const esp_err_t raw_err = validateMiningRawFields(ctx, mining_json, out_result);
    if (raw_err != ESP_OK)
    {
        return raw_err;
    }

    return validateVrRangeFields(ctx, mining_json, out_result);
}

// Apply runs zone_thresholds before the asic / voltage_regulator objects, so those
// objects merge onto the thresholds zone_thresholds leaves behind, not onto the ones
// the controller holds now.
struct ProjectedZone
{
    const char *name;
    bool set;
    PMThermal::ZoneThresholdConfig cfg;
};

// thermal.zone_thresholds: complete entries for configured zones, in order. Records each
// entry in @p projected_zones for the zone objects checked after it.
static esp_err_t validateZoneThresholds(cJSON *zone_thresholds_json,
                                        const PMThermal::ThermalController *thermal,
                                        ProjectedZone (&projected_zones)[2],
                                        PMGateway::GatewayApplyResult *out_result)
{
    if (!cJSON_IsArray(zone_thresholds_json))
    {
        out_result->bad_request = true;
        setResultMessage(out_result, "thermal.zone_thresholds must be an array");
        return ESP_ERR_INVALID_ARG;
    }

    if (thermal != nullptr)
    {
        int zone_count = cJSON_GetArraySize(zone_thresholds_json);
        for (int i = 0; i < zone_count; i++)
        {
            cJSON *zone_entry = cJSON_GetArrayItem(zone_thresholds_json, i);
            if (!cJSON_IsObject(zone_entry))
            {
                out_result->bad_request = true;
                setResultMessage(out_result,
                                 "thermal.zone_thresholds entries must be objects");
                return ESP_ERR_INVALID_ARG;
            }

            cJSON *zone = cJSON_GetObjectItem(zone_entry, "zone");
            cJSON *warning_temp = cJSON_GetObjectItem(zone_entry, "warning_temp");
            cJSON *critical_temp = cJSON_GetObjectItem(zone_entry, "critical_temp");
            cJSON *shutdown_temp = cJSON_GetObjectItem(zone_entry, "shutdown_temp");
            if (!cJSON_IsString(zone) || !cJSON_IsNumber(warning_temp) ||
                !cJSON_IsNumber(critical_temp) || !cJSON_IsNumber(shutdown_temp))
            {
                out_result->bad_request = true;
                setResultMessage(
                    out_result,
                    "thermal.zone_thresholds entry requires zone, warning_temp, "
                    "critical_temp, shutdown_temp");
                return ESP_ERR_INVALID_ARG;
            }

            if (!isConfiguredThermalZone(zone->valuestring))
            {
                out_result->bad_request = true;
                setResultMessage(out_result,
                                 "thermal.zone_thresholds contains unknown zone");
                return ESP_ERR_INVALID_ARG;
            }

            if (!validateThermalThresholdOrder(
                    static_cast<float>(warning_temp->valuedouble),
                    static_cast<float>(critical_temp->valuedouble),
                    static_cast<float>(shutdown_temp->valuedouble)))
            {
                out_result->bad_request = true;
                setResultMessage(
                    out_result,
                    "thermal.zone_thresholds must satisfy warning < critical < shutdown");
                return ESP_ERR_INVALID_ARG;
            }

            for (ProjectedZone &projected : projected_zones)
            {
                if (std::strcmp(projected.name, zone->valuestring) == 0)
                {
                    projected.set = true;
                    projected.cfg.warning_temp_c = static_cast<float>(warning_temp->valuedouble);
                    projected.cfg.critical_temp_c =
                        static_cast<float>(critical_temp->valuedouble);
                    projected.cfg.shutdown_temp_c =
                        static_cast<float>(shutdown_temp->valuedouble);
                }
            }
        }
    }

    return ESP_OK;
}

// thermal.asic / thermal.voltage_regulator: an object for a configured zone whose fields,
// merged onto the projected thresholds, keep warning < critical < shutdown.
static esp_err_t validateZoneObject(const char *zone_name, cJSON *zone_json,
                                    const PMThermal::ThermalController *thermal,
                                    const ProjectedZone (&projected_zones)[2],
                                    PMGateway::GatewayApplyResult *out_result)
{
    if (zone_json == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(zone_json))
    {
        char message[96] = {};
        std::snprintf(message, sizeof(message), "thermal.%s must be an object", zone_name);
        out_result->bad_request = true;
        setResultMessage(out_result, message);
        return ESP_ERR_INVALID_ARG;
    }

    if (!isConfiguredThermalZone(zone_name))
    {
        char message[96] = {};
        std::snprintf(message, sizeof(message),
                      "thermal.%s is not configured on this board", zone_name);
        out_result->bad_request = true;
        setResultMessage(out_result, message);
        return ESP_ERR_INVALID_ARG;
    }

    if (thermal == nullptr)
    {
        return ESP_OK;
    }

    cJSON *warning_temp = cJSON_GetObjectItem(zone_json, "warning_temp");
    cJSON *critical_temp = cJSON_GetObjectItem(zone_json, "critical_temp");
    cJSON *shutdown_temp = cJSON_GetObjectItem(zone_json, "shutdown_temp");
    bool has_warning = (warning_temp != nullptr);
    bool has_critical = (critical_temp != nullptr);
    bool has_shutdown = (shutdown_temp != nullptr);
    bool has_any_update = has_warning || has_critical || has_shutdown;
    if (!has_any_update)
    {
        return ESP_OK;
    }

    if ((has_warning && !cJSON_IsNumber(warning_temp)) ||
        (has_critical && !cJSON_IsNumber(critical_temp)) ||
        (has_shutdown && !cJSON_IsNumber(shutdown_temp)))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message),
                      "thermal.%s warning_temp/critical_temp/shutdown_temp must be numbers",
                      zone_name);
        out_result->bad_request = true;
        setResultMessage(out_result, message);
        return ESP_ERR_INVALID_ARG;
    }

    // The same merge the apply does (currentZoneThreshold + mergeZoneThresholdFields), onto
    // what zone_thresholds in this request leaves behind.
    PMThermal::ZoneThresholdConfig next_zone_cfg = {};
    if (PMGateway::currentZoneThreshold(*thermal, zone_name, &next_zone_cfg) != ESP_OK)
    {
        char message[96] = {};
        std::snprintf(message, sizeof(message),
                      "thermal.%s is not configured on this board", zone_name);
        out_result->bad_request = true;
        setResultMessage(out_result, message);
        return ESP_ERR_INVALID_ARG;
    }
    for (const ProjectedZone &projected : projected_zones)
    {
        if (projected.set && (std::strcmp(projected.name, zone_name) == 0))
        {
            next_zone_cfg = projected.cfg;
        }
    }
    PMGateway::mergeZoneThresholdFields(zone_json, &next_zone_cfg);

    if (!validateThermalThresholdOrder(next_zone_cfg.warning_temp_c,
                                       next_zone_cfg.critical_temp_c,
                                       next_zone_cfg.shutdown_temp_c))
    {
        char message[112] = {};
        std::snprintf(message, sizeof(message),
                      "thermal.%s must satisfy warning < critical < shutdown", zone_name);
        out_result->bad_request = true;
        setResultMessage(out_result, message);
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

// Cooling fields, then zone_thresholds, then the asic and voltage_regulator objects.
static esp_err_t validateThermalSection(const PMGateway::GatewayContext &ctx, cJSON *thermal_json,
                                        PMGateway::GatewayApplyResult *out_result)
{
    if (thermal_json == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(thermal_json))
    {
        setBadRequest(out_result, "thermal must be an object");
        return ESP_ERR_INVALID_ARG;
    }

    auto *thermal = ctx.thermal();
    cJSON *asic_zone_json = cJSON_GetObjectItem(thermal_json, "asic");
    cJSON *vr_zone_json = cJSON_GetObjectItem(thermal_json, "voltage_regulator");

    ProjectedZone projected_zones[2] = {
        {"asic", false, {}},
        {"voltage_regulator", false, {}},
    };

    if (PMGateway::hasCoolingFields(thermal_json) && (thermal != nullptr))
    {
        PMThermal::ThermalConfig next_cfg = {};
        const char *cooling_error =
            PMGateway::mergeCoolingConfig(thermal_json, thermal->getConfig(), &next_cfg);
        if (cooling_error != nullptr)
        {
            out_result->bad_request = true;
            setResultMessage(out_result, cooling_error);
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *zone_thresholds_json = cJSON_GetObjectItem(thermal_json, "zone_thresholds");
    if (zone_thresholds_json != nullptr)
    {
        const esp_err_t thresholds_err =
            validateZoneThresholds(zone_thresholds_json, thermal, projected_zones, out_result);
        if (thresholds_err != ESP_OK)
        {
            return thresholds_err;
        }
    }

    if (validateZoneObject("asic", asic_zone_json, thermal, projected_zones, out_result) != ESP_OK)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (validateZoneObject("voltage_regulator", vr_zone_json, thermal, projected_zones,
                           out_result) != ESP_OK)
    {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

static esp_err_t validateSystemSection(cJSON *system_json,
                                       PMGateway::GatewayApplyResult *out_result)
{
    if (system_json == nullptr)
    {
        return ESP_OK;
    }

    if (!cJSON_IsObject(system_json))
    {
        setBadRequest(out_result, "system must be an object");
        return ESP_ERR_INVALID_ARG;
    }
    if (!validateOptionalBoolNode(cJSON_GetObjectItem(system_json, "self_test"),
                                  "system.self_test", out_result) ||
        !validateOptionalBoolNode(cJSON_GetObjectItem(system_json, "auto_update"),
                                  "system.auto_update", out_result) ||
        !validateOptionalBoolNode(cJSON_GetObjectItem(system_json, "update_rc"),
                                  "system.update_rc", out_result))
    {
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

} // namespace

// Every section, in this order; the first invalid field ends the request with nothing applied. In
// its own file, so never inlined into applyUnifiedJson, where its locals would sit under every NVS
// write and VR apply (-fstack-usage).
esp_err_t GatewayConfigValidator::validateUnifiedJsonRequest(cJSON *config_root,
                                                             PMCore::ConfigManager &cfg,
                                                             GatewayApplyResult *out_result) const
{
    const GatewayContext &ctx = context_;
    if (config_root == nullptr || out_result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = validateWifiSection(cJSON_GetObjectItem(config_root, "wifi"), out_result);
    if (err == ESP_OK)
    {
        err = validatePoolSection(cJSON_GetObjectItem(config_root, "pool"), cfg, out_result);
    }
    if (err == ESP_OK)
    {
        err = ctx.extension().validate(config_root, out_result);
    }
    if (err == ESP_OK)
    {
        err = validateTimeSection(cJSON_GetObjectItem(config_root, "time"), out_result);
    }
    if (err == ESP_OK)
    {
        err = validatePowerDomainSection(cJSON_GetObjectItem(config_root, "power_domain"),
                                         out_result);
    }
    if (err == ESP_OK)
    {
        err = validateMiningSection(ctx, cJSON_GetObjectItem(config_root, "mining"), out_result);
    }
    if (err == ESP_OK)
    {
        err = validateThermalSection(ctx, cJSON_GetObjectItem(config_root, "thermal"), out_result);
    }
    if (err == ESP_OK)
    {
        err = validateSystemSection(cJSON_GetObjectItem(config_root, "system"), out_result);
    }

    return err;
}

} // namespace PMGateway
