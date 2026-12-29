// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_status_json.h
 * @brief The "status" object of GET /api/status and /api/gateway, and GET /api/faults
 *
 * DeviceGateway owns one. The fields and their order are an external contract (the dashboards and
 * the apps read them); the section helpers live in the .cpp, one per section, in the order the
 * fields have always had.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"

struct cJSON;

namespace PMGateway
{

class GatewayContext;
class GatewayMetricsSampler;

class GatewayStatusJson
{
  public:
    GatewayStatusJson(const GatewayContext &context, const GatewayMetricsSampler &metrics)
        : context_(context), metrics_(metrics)
    {
    }
    GatewayStatusJson(const GatewayStatusJson &) = delete;
    GatewayStatusJson &operator=(const GatewayStatusJson &) = delete;

    /** Fill @p root (the "status" object) section by section. */
    void populateStatusJson(cJSON *root) const;

    /**
     * @brief GET /api/faults: every fault seen this boot, highest priority first, plus the
     *        boot record
     */
    esp_err_t buildFaultsJson(char **out_json) const;

  private:
    const GatewayContext &context_;
    const GatewayMetricsSampler &metrics_;
};

} // namespace PMGateway
