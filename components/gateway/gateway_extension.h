// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_extension.h
 * @brief What a product adds to the gateway: its own settings, status fields and network services
 *
 * A product derives from GatewayExtension, overrides what it needs and binds the object with
 * DeviceGateway::bindExtension() where the gateway is created. Without one, the gateway serves
 * its own sections only.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "gateway/config_request.h"
#include "esp_err.h"

struct cJSON;

namespace PMCore
{
class ConfigManager;
}

namespace PMGateway
{

class GatewayContext;

class GatewayExtension
{
  public:
    virtual ~GatewayExtension() = default;

    /** Add flags to config.availability. */
    virtual void appendAvailability(cJSON *availability) const
    {
        (void)availability;
    }

    /** Add sections to the "config" object. */
    virtual void appendConfig(cJSON *root, PMCore::ConfigManager &cfg) const
    {
        (void)root;
        (void)cfg;
    }

    /** Add to the "status" object @p root and to its "ui" object. */
    virtual void appendStatus(const GatewayContext &ctx, cJSON *root, cJSON *ui) const
    {
        (void)ctx;
        (void)root;
        (void)ui;
    }

    /**
     * @brief Check the extension's sections before anything of the request is saved
     *
     * @return ESP_OK, or the error the request ends with, the message (and bad_request) set
     */
    virtual esp_err_t validate(cJSON *config_root, GatewayApplyResult *out_result) const
    {
        (void)config_root;
        (void)out_result;
        return ESP_OK;
    }

    /**
     * @brief Apply the extension's validated sections, after "wifi" and before the others
     *
     * @return ESP_OK, or the error from ApplySession::failRuntime()
     */
    virtual esp_err_t apply(cJSON *config_root, PMCore::ConfigManager &cfg, ApplySession &session)
    {
        (void)config_root;
        (void)cfg;
        (void)session;
        return ESP_OK;
    }

    /**
     * @brief Start services that need internet; called again on every network-up
     *
     * Idempotent. An error is retried later (NetworkServicesStarter).
     */
    virtual esp_err_t startNetworkServices()
    {
        return ESP_OK;
    }

    /** Stop them without blocking: a setup hotspot opened, or the gateway stops. */
    virtual void stopNetworkServices()
    {
    }
};

} // namespace PMGateway
