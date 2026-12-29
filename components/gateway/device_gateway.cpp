// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file device_gateway.cpp
 * @brief Unified device gateway implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/device_gateway.h"
#include "gateway/firmware_update_service.h"
#include "gateway/gateway_extension.h"
#include "gateway/wall_clock_sync.h"
#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "core/mining_mode_settings.h"
#include "mining/dvfs_controller.h"
#include "mining/mining_coordinator.h"
#include "thermal/thermal_controller.h"
#include "wifi/wifi_manager.h"
#include "cJSON.h"
#include "esp_log.h"
#include <cstdint>

namespace
{

static const char *TAG = "DeviceGateway";

} // namespace

namespace PMGateway
{

void DeviceGateway::bindOta(PMOta::OtaManager *ota)
{
    context_.bindOta(ota);
    FirmwareUpdateService::instance().bindOta(ota);
}

esp_err_t DeviceGateway::bind(const GatewayDeps &deps)
{
    context_.bind(deps);
    return ESP_OK;
}

DeviceGateway::DeviceGateway() : pool_reconnect_cb_(nullptr), pool_reconnect_ctx_(nullptr)
{
}

DeviceGateway::~DeviceGateway() = default;

esp_err_t DeviceGateway::initialize()
{
    return ESP_OK;
}

esp_err_t DeviceGateway::start()
{
    running_ = true;

    esp_err_t time_err = PMGateway::wallClockSyncInit();
    if (time_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Wall clock sync init failed: %s", esp_err_to_name(time_err));
    }

    // Timezone detection and the product's own services start on network-up, not here
    // (network_services_starter.h).
    const esp_err_t services_err = network_services_.start(context_.wifi(), context_.extension());
    if (services_err != ESP_OK)
    {
        return services_err;
    }

    return metrics_.start();
}

esp_err_t DeviceGateway::stop()
{
    running_ = false;

    metrics_.stop();

    network_services_.stop();
    (void)PMGateway::wallClockSyncShutdown();

    return ESP_OK;
}

void DeviceGateway::setPoolReconnectCallback(PoolReconnectCallback callback, void *ctx)
{
    pool_reconnect_cb_ = callback;
    pool_reconnect_ctx_ = ctx;
}

esp_err_t DeviceGateway::buildUnifiedJson(char **out_json) const
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    auto &cfg = PMCore::ConfigManager::instance();

    cJSON *status_json = cJSON_AddObjectToObject(root, "status");
    status_json_.populateStatusJson(status_json);

    cJSON *config_json = cJSON_AddObjectToObject(root, "config");
    config_json_.populateConfigJson(config_json, cfg);

    cJSON *persistent_metrics_json = cJSON_AddObjectToObject(root, "metrics");
    auto *coordinator = context_.mining();
    if (coordinator != nullptr)
    {
        cJSON_AddNumberToObject(persistent_metrics_json, "best_difficulty_lifetime",
                                static_cast<double>(coordinator->getBestDifficultyLifetime()));
    }
    else
    {
        cJSON_AddNumberToObject(persistent_metrics_json, "best_difficulty_lifetime", 0U);
    }

    cJSON_AddNumberToObject(root, "schema_version", 2);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr)
    {
        return ESP_FAIL;
    }

    *out_json = json_str;
    return ESP_OK;
}

esp_err_t DeviceGateway::buildSectionJson(GatewaySection section, char **out_json) const
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    if (section == GatewaySection::STATUS)
    {
        status_json_.populateStatusJson(root);
    }
    else
    {
        config_json_.populateConfigJson(root, PMCore::ConfigManager::instance());
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr)
    {
        return ESP_FAIL;
    }

    *out_json = json_str;
    return ESP_OK;
}

esp_err_t DeviceGateway::buildMetricsJson(char **out_json) const
{
    return metrics_.buildMetricsJson(out_json);
}

esp_err_t DeviceGateway::copyHashrateHistory(PMGateway::HashrateHistoryPoint *out,
                                             size_t max_points, size_t *out_count,
                                             uint32_t *out_now_s) const
{
    return metrics_.copyHashrateHistory(out, max_points, out_count, out_now_s);
}

esp_err_t DeviceGateway::copyTopShares(PMMining::ShareScoreboardEntry *out, size_t max_count,
                                       size_t *out_count) const
{
    if (out == nullptr || out_count == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0U;

    auto *coordinator = context_.mining();
    if (coordinator != nullptr)
    {
        *out_count = coordinator->getTopShares(out, max_count);
    }
    return ESP_OK;
}

esp_err_t DeviceGateway::buildFaultsJson(char **out_json) const
{
    return status_json_.buildFaultsJson(out_json);
}

esp_err_t DeviceGateway::openWifiSetupHotspot()
{
    PMWifi::WiFiManager *wifi = context_.wifi();
    return (wifi != nullptr) ? wifi->openSetupHotspot() : ESP_ERR_NOT_FOUND;
}

void DeviceGateway::setFanShow(int16_t percent)
{
    auto *thermal = context_.thermal();
    if (thermal != nullptr)
    {
        thermal->setShowFanSpeed(percent);
    }
}

esp_err_t DeviceGateway::closeWifiSetupHotspot()
{
    PMWifi::WiFiManager *wifi = context_.wifi();
    return (wifi != nullptr) ? wifi->closeSetupHotspot() : ESP_ERR_NOT_FOUND;
}

esp_err_t DeviceGateway::applyMiningModePreset(const char *mode_id)
{
    if (mode_id == nullptr || mode_id[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    auto &cfg = PMCore::ConfigManager::instance();
    PMCore::EffectiveMiningModePreset preset = {};
    if (!PMCore::loadEffectiveMiningModePresetById(cfg, mode_id, &preset))
    {
        return ESP_ERR_NOT_FOUND;
    }

    return PMMining::DvfsController::instance().applyPreset(preset, true);
}

// Parses the body and finds its sections: the root object itself, or its "config" object. Returns
// the tree, which the caller frees; nullptr on a bad request (the result says why). Kept beside
// applyUnifiedJson so it is inlined there: out of line, config_root needs a stack slot under the
// validator and the apply phase (-fstack-usage).
static cJSON *parseConfigRoot(const char *json_body, GatewayApplyResult *out_result,
                              cJSON **out_config_root)
{
    cJSON *root = cJSON_Parse(json_body);
    if (root == nullptr)
    {
        out_result->bad_request = true;
        setResultMessage(out_result, "Invalid JSON");
        return nullptr;
    }

    cJSON *config_root = root;
    cJSON *config_node = cJSON_GetObjectItem(root, "config");
    if (config_node != nullptr)
    {
        if (!cJSON_IsObject(config_node))
        {
            cJSON_Delete(root);
            out_result->bad_request = true;
            setResultMessage(out_result, "config must be an object");
            return nullptr;
        }
        config_root = config_node;
    }

    *out_config_root = config_root;
    return root;
}

esp_err_t DeviceGateway::applyUnifiedJson(const char *json_body, GatewayApplyResult *out_result)
{
    if (json_body == nullptr || out_result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_result = GatewayApplyResult{};
    setResultMessage(out_result, "Settings applied.");

    cJSON *config_root = nullptr;
    cJSON *root = parseConfigRoot(json_body, out_result, &config_root);
    if (root == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    auto &cfg = PMCore::ConfigManager::instance();
    esp_err_t validation_err = validator_.validateUnifiedJsonRequest(config_root, cfg, out_result);
    if (validation_err != ESP_OK)
    {
        cJSON_Delete(root);
        return validation_err;
    }

    // From here the apply phase owns the tree and frees it on every path.
    return applier_.applyValidatedSections(*this, root, config_root, cfg, out_result);
}

esp_err_t DeviceGateway::runPostResponseActions(const GatewayApplyResult &result)
{
    if (result.need_pool_reconnect && pool_reconnect_cb_ != nullptr)
    {
        pool_reconnect_cb_(pool_reconnect_ctx_);
    }

    if (result.need_wifi_reconnect)
    {
        return applier_.scheduleWifiReconnect();
    }

    return ESP_OK;
}

void DeviceGateway::freeJson(char *json)
{
    if (json != nullptr)
    {
        cJSON_free(json);
    }
}

} // namespace PMGateway
