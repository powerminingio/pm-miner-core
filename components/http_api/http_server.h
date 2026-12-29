// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file http_server.h
 * @brief HTTP Server with REST API
 *
 * Provides a lightweight HTTP server with JSON REST endpoints for
 * monitoring and configuring the miner remotely.
 *
 * Routes: DEVELOPER.md section 6, "HTTP server routes", is the authoritative
 * table; HttpServer::start() registers them.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include <cstddef>
#include <cstdint>

namespace PMGateway
{
class DeviceGateway;
}
namespace PMWifi
{
class WiFiManager;
}
namespace PMLogging
{
class TcpLogMirror;
}
namespace PMOta
{
class OtaManager;
}

namespace PMWebUI
{

/**
 * @brief The components the request handlers use
 *
 * Handed over by the composition root (system_init) before the server starts,
 * instead of being looked up by name per request. nullptr is a part this board
 * does not have; the handlers answer as they did when a lookup found nothing.
 */
struct HttpServerDeps
{
    PMGateway::DeviceGateway *gateway = nullptr;
    PMWifi::WiFiManager *wifi = nullptr;
    PMLogging::TcpLogMirror *log_mirror = nullptr; ///< set by bindLogMirror()
    PMOta::OtaManager *ota = nullptr;              ///< POST /api/ota; nullptr: route not registered
};

/// When a route is registered.
enum class RouteWhen : uint8_t
{
    ALWAYS,
    OTA_ENABLED,  ///< board web.enable_ota=true
    DEBUG_INJECT, ///< test images only (CONFIG_PM_DEBUG_FAULT_INJECTION)
};

struct HttpRoute
{
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *req);
    RouteWhen when = RouteWhen::ALWAYS;
};

/**
 * @brief Serves the file of a product's dashboard at @p path (no query string; "/" is its index)
 *
 * Returns ESP_ERR_NOT_FOUND, with nothing sent, when there is no such file.
 */
using PageHandler = esp_err_t (*)(httpd_req_t *req, const char *path);

/**
 * @brief HTTP Server
 *
 * Implements IComponent for lifecycle management. Starts an HTTP
 * server on the configured port and registers REST API handlers.
 */
class HttpServer : public PMCore::IComponent
{
  public:
    explicit HttpServer(uint16_t port = 80);
    ~HttpServer() override;

    /// Gateway, Wi-Fi manager and OTA manager; the log mirror is not touched (it is created later).
    static void bind(const HttpServerDeps &deps);
    /// The TCP log mirror behind GET /api/logs; never bound on a board without one.
    static void bindLogMirror(PMLogging::TcpLogMirror *log_mirror);
    /**
     * @brief Register @p count more routes when the server starts (@p routes must be static)
     *
     * ESP_ERR_NO_MEM when the group table or httpd's handler table would overflow.
     */
    static esp_err_t addRoutes(const HttpRoute *routes, size_t count);
    /// The dashboard behind every non-API path; without one those answer with the API list.
    static void setPageHandler(PageHandler handler);

    // IComponent interface
    const char *getName() const override
    {
        return "http_server";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return server_ != nullptr;
    }

  private:
    /// The route table (http_server.cpp) names the handlers below.
    friend struct HttpRouteTable;

    // URI handlers - API
    static esp_err_t handleGetStatus(httpd_req_t *req);
    static esp_err_t handleGetConfig(httpd_req_t *req);
    static esp_err_t handleGetGateway(httpd_req_t *req);
    static esp_err_t handleGetMetrics(httpd_req_t *req);
    static esp_err_t handleGetMetricsHistory(httpd_req_t *req);
    static esp_err_t handleGetScoreboard(httpd_req_t *req);
    static esp_err_t handleGetLogs(httpd_req_t *req);
    static esp_err_t handleGetFaults(httpd_req_t *req);
    static esp_err_t handlePostFaults(httpd_req_t *req);
    static esp_err_t handlePostActions(httpd_req_t *req);
    /// POST /api/debug/inject; registered only with CONFIG_PM_DEBUG_FAULT_INJECTION.
    static esp_err_t handlePostDebugInject(httpd_req_t *req);

    /**
     * @brief Write every task's stack low-water mark to the log, once.
     *
     * On demand rather than periodic: a dump costs stack and time that a shipped miner should not
     * spend.
     */
    static esp_err_t handleGetStackDiagnostics(httpd_req_t *req);
    static esp_err_t handleGetWifiScan(httpd_req_t *req);
    static esp_err_t handleGetTimezones(httpd_req_t *req);
    static esp_err_t handleGetTimezoneSuggest(httpd_req_t *req);
    static esp_err_t handlePostConfig(httpd_req_t *req);
    static esp_err_t handlePostGateway(httpd_req_t *req);
    static esp_err_t handlePostOta(httpd_req_t *req);
    static esp_err_t handlePostOtaPull(httpd_req_t *req);
    static esp_err_t handlePostOtaCheck(httpd_req_t *req);
    static esp_err_t handlePostReboot(httpd_req_t *req);

    httpd_handle_t server_ = nullptr;
    uint16_t port_;
};

} // namespace PMWebUI

