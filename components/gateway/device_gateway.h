// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file device_gateway.h
 * @brief Unified device gateway for status/config aggregation and updates
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "core/config_manager.h"
#include "gateway/config_request.h"
#include "gateway/gateway_config_applier.h"
#include "gateway/gateway_config_json.h"
#include "gateway/gateway_config_validator.h"
#include "gateway/gateway_context.h"
#include "gateway/gateway_metrics_sampler.h"
#include "gateway/gateway_status_json.h"
#include "gateway/network_services_starter.h"
#include "gateway/hashrate_history.h"
#include "mining/share_scoreboard.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMGateway
{

/// NVS key of system.self_test: boot runs the self-test once when it is set,
/// then clears it. Stored on devices: never changes.
inline constexpr const char *NVS_KEY_SELF_TEST = "self_test";

using PoolReconnectCallback = void (*)(void *ctx);

/// One object of the unified JSON, served on its own (GET /api/status, GET /api/config).
enum class GatewaySection : uint8_t
{
    STATUS, ///< "status"
    CONFIG, ///< "config"
};

/**
 * @brief Device gateway component
 *
 * Aggregates cross-component runtime status and persisted configuration into a
 * single JSON payload and applies JSON-based setting updates in one place.
 */
class DeviceGateway : public PMCore::IComponent
{
  public:
    DeviceGateway();
    ~DeviceGateway() override;

    const char *getName() const override
    {
        return "device_gateway";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return running_;
    }

    /**
     * @brief Inject the components the gateway reads (see GatewayDeps)
     *
     * Called once by system_init before initialize(); the gateway's parts read the
     * bound set through the GatewayContext it owns.
     */
    esp_err_t bind(const GatewayDeps &deps);

    /**
     * @brief The OTA manager behind the status OTA fields and the ota availability flag
     *
     * Bound where the gateway is created, before bind(), so a safe-mode boot (which can
     * fail before bind()) still reports them. nullptr: reported as OTA unavailable.
     */
    void bindOta(PMOta::OtaManager *ota);

    /**
     * @brief What the product adds to the settings, the status and the network services
     *
     * Bound where the gateway is created, so a safe-mode boot serves it too. @p extension must
     * outlive the gateway.
     */
    void bindExtension(GatewayExtension *extension)
    {
        context_.bindExtension(extension);
    }

    /**
     * @brief Set callback invoked when pool reconnect is required
     */
    void setPoolReconnectCallback(PoolReconnectCallback callback, void *ctx);

    /**
     * @brief Build unified gateway JSON payload
     *
     * Output format:
     * {
     *   "status": { ...runtime... },
     *   "config": { ...persisted + ranges... }
     * }
     *
     * @param out_json Receives cJSON-allocated JSON string
     */
    esp_err_t buildUnifiedJson(char **out_json) const;

    /**
     * @brief Build one section of the unified payload on its own
     *
     * The object buildUnifiedJson() puts under "status" or "config", printed as the root,
     * without building, printing and re-parsing the rest.
     *
     * @param out_json Receives cJSON-allocated JSON string
     */
    esp_err_t buildSectionJson(GatewaySection section, char **out_json) const;

    /**
     * @brief Build metrics timeseries JSON payload
     *
     * Provides ring-buffer history suitable for dashboard charts.
     */
    esp_err_t buildMetricsJson(char **out_json) const;

    /**
     * @brief Copy the 24 h per-minute hashrate history, oldest first
     *
     * Filled by the background metrics sampler whether or not any client polls.
     *
     * @param out        Destination for up to @p max_points closed one-minute buckets
     * @param max_points Capacity of @p out
     * @param out_count  Number of points written
     * @param out_now_s  Device uptime when the copy was taken, seconds
     */
    esp_err_t copyHashrateHistory(PMGateway::HashrateHistoryPoint *out, size_t max_points,
                                  size_t *out_count, uint32_t *out_now_s) const;

    /**
     * @brief Copy the Top-N best shares found by this device, highest difficulty first
     *
     * @param out       Destination for up to @p max_count entries
     * @param max_count Capacity of @p out
     * @param out_count Number of entries written (0 when mining is unavailable)
     */
    esp_err_t copyTopShares(PMMining::ShareScoreboardEntry *out, size_t max_count,
                            size_t *out_count) const;

    /** The bound components, for a product's own readers. */
    const GatewayContext &context() const
    {
        return context_;
    }

    /** The averaged and sampled readings, for a product's own readers. */
    const GatewayMetricsSampler &metrics() const
    {
        return metrics_;
    }

    /**
     * @brief Build the fault history JSON for GET /api/faults
     *
     * Every fault seen this boot (active, latched or resolved), highest priority
     * first, plus the boot record.
     */
    esp_err_t buildFaultsJson(char **out_json) const;

    /**
     * @brief Apply a named board-defined mining mode preset
     */
    esp_err_t applyMiningModePreset(const char *mode_id);

    /**
     * @brief Open the Wi-Fi setup hotspot from the device's screen (settings kept)
     */
    esp_err_t openWifiSetupHotspot();

    /**
     * @brief Close a setup hotspot opened from the screen; the saved network is retried
     */
    esp_err_t closeWifiSetupHotspot();

    /**
     * @brief Fan choreography for the Block Found show (ThermalController::setShowFanSpeed)
     * @param percent minimum fan %, 0 a brief stop, -1 off
     */
    void setFanShow(int16_t percent);

    /**
     * @brief Apply unified configuration JSON payload
     *
     * Accepts either:
     *   - root object with sections ("wifi", "pool", "mining", ...)
     *   - root object containing "config" object with those sections
     *
     * All or nothing on input: the whole request is validated before anything is saved, and
     * an invalid field returns an error with bad_request set and nothing changed. A runtime
     * failure afterwards (a hook or the hardware refusing a valid value) stops there with
     * bad_request clear; the message names the sections already applied, which stay applied,
     * and their need_* follow-ups are still set.
     */
    esp_err_t applyUnifiedJson(const char *json_body, GatewayApplyResult *out_result);

    /**
     * @brief Execute post-response side effects from applyUnifiedJson()
     *
     * Call this after HTTP response is sent to avoid dropping the request
     * socket on WiFi reconnect.
     */
    esp_err_t runPostResponseActions(const GatewayApplyResult &result);

    /**
     * @brief Free JSON string returned by buildUnifiedJson()
     */
    static void freeJson(char *json);

  private:
    GatewayContext context_;
    GatewayMetricsSampler metrics_{context_};
    GatewayStatusJson status_json_{context_, metrics_};
    GatewayConfigJson config_json_{context_};
    GatewayConfigValidator validator_{context_};
    GatewayConfigApplier applier_{context_};
    NetworkServicesStarter network_services_;
    bool running_ = false;
    PoolReconnectCallback pool_reconnect_cb_;
    void *pool_reconnect_ctx_;
};

} // namespace PMGateway

