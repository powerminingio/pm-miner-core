// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_applier.h
 * @brief Applies a validated POST /api/config (or /api/gateway) request, then the
 *        after-the-response Wi-Fi reconnect
 *
 * DeviceGateway owns one. One helper per section, run in kGatewaySectionNames order by an
 * ApplySession that frees the request tree and names the sections already applied when the hardware
 * or a hook refuses a valid value.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "helpers/memory/stack_watch.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstdint>

struct cJSON;

namespace PMCore
{
class ConfigManager;
}

namespace PMGateway
{

class DeviceGateway;
class GatewayContext;
struct GatewayApplyResult;

class GatewayConfigApplier
{
  public:
    explicit GatewayConfigApplier(const GatewayContext &context) : context_(context)
    {
    }
    GatewayConfigApplier(const GatewayConfigApplier &) = delete;
    GatewayConfigApplier &operator=(const GatewayConfigApplier &) = delete;

    /// Deferred Wi-Fi reconnect task ("wifi_reconnect_api"), internal stack.
    static constexpr uint32_t kWifiReconnectTaskStackBytes = 3072U;

    /**
     * @brief Apply every section of a validated request; frees @p root on every path
     *
     * @p gateway applies a named mining mode (DeviceGateway::applyMiningModePreset()).
     */
    esp_err_t applyValidatedSections(DeviceGateway &gateway, cJSON *root, cJSON *config_root,
                                     PMCore::ConfigManager &cfg,
                                     GatewayApplyResult *out_result) const;

    /** After the response is sent: reconnect Wi-Fi with the saved credentials, from a task. */
    esp_err_t scheduleWifiReconnect();

  private:
    static void deferredWifiReconnectTask(void *arg);

    /// Internal DRAM (static: a section attribute cannot attach to a member).
    static StackType_t wifi_reconnect_task_stack_[kWifiReconnectTaskStackBytes];

    const GatewayContext &context_;
    StaticTask_t wifi_reconnect_task_storage_ = {};
    TaskHandle_t wifi_reconnect_task_handle_ = nullptr;
    PMHelpers::StackWatch wifi_reconnect_stack_watch_;
};

} // namespace PMGateway
