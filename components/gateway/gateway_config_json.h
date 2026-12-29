// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_config_json.h
 * @brief The "config" object of GET /api/config and /api/gateway
 *
 * DeviceGateway owns one. The fields and their order are an external contract; the section helpers
 * live in the .cpp, one per section, in the order the fields have always had.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

struct cJSON;

namespace PMCore
{
class ConfigManager;
}

namespace PMGateway
{

class GatewayContext;

class GatewayConfigJson
{
  public:
    explicit GatewayConfigJson(const GatewayContext &context) : context_(context)
    {
    }
    GatewayConfigJson(const GatewayConfigJson &) = delete;
    GatewayConfigJson &operator=(const GatewayConfigJson &) = delete;

    /** Fill @p root (the "config" object) section by section from NVS and the board. */
    void populateConfigJson(cJSON *root, PMCore::ConfigManager &cfg) const;

  private:
    const GatewayContext &context_;
};

} // namespace PMGateway
