// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_validator.h
 * @brief Checks a whole POST /api/config (or /api/gateway) request before anything is saved
 *
 * DeviceGateway owns one and runs it before the applier. One helper per section, in the order the
 * validator has always used; the first invalid field ends the request with its message, bad_request
 * set and nothing applied.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"

struct cJSON;

namespace PMCore
{
class ConfigManager;
}

namespace PMGateway
{

class GatewayContext;
struct GatewayApplyResult;

class GatewayConfigValidator
{
  public:
    explicit GatewayConfigValidator(const GatewayContext &context) : context_(context)
    {
    }
    GatewayConfigValidator(const GatewayConfigValidator &) = delete;
    GatewayConfigValidator &operator=(const GatewayConfigValidator &) = delete;

    /**
     * @brief Validate every section of @p config_root
     *
     * @return ESP_OK, or the error the request ends with (the message, and bad_request for
     *         an invalid field, already set in @p out_result)
     */
    esp_err_t validateUnifiedJsonRequest(cJSON *config_root, PMCore::ConfigManager &cfg,
                                         GatewayApplyResult *out_result) const;

  private:
    const GatewayContext &context_;
};

} // namespace PMGateway
