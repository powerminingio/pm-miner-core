// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file http_server.cpp
 * @brief HTTP Server with REST API implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "http_server.h"
#include "setup_page_routes.h"
#include "http_request.h"
#include "request_body_reader.h"
#include "gateway/device_gateway.h"
#include "gateway/firmware_update_service.h"
#include "gateway/timezone_service.h"
#include "core/config_manager.h"
#include "core/fault_actions.h"
#include "core/fault_injection.h"
#include "core/fault_registry.h"
#include "core/generated/board_config.h"
#include "core/restart_sequence.h"
#include "core/boot_record.h"
#include "core/factory_reset.h"
#include "helpers/memory/heap_caps_helper.h"
#include "ota/ota_manager.h"
#include "logging/tcp_log_mirror.h"
#include "wifi/wifi_manager.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

static const char *TAG = "HttpServer";
static constexpr size_t kOtaChunkSize = 2048U;
// Upload is aborted after this many consecutive recv timeouts of
// kHttpServerSocketTimeoutSeconds (15 s each, ~180 s) so a silently vanished
// client cannot hold the single httpd task forever.
static constexpr uint32_t kOtaMaxConsecutiveRecvTimeouts = 12U;
// A settings, fault or action body is read in one go; four timeouts in a row (~60 s)
// mean the client has stopped sending.
static constexpr uint32_t kBodyMaxConsecutiveRecvTimeouts = 4U;
static constexpr size_t kMaxConfigPostBodyBytes = 1024U;
static constexpr uint32_t kApiRestartResponseGraceMs = 200U;
static constexpr size_t kGatewayLogsMaxEntries = 64U;
static constexpr size_t kLogsJsonChunkBytes = 128U;
static constexpr uint16_t kHttpServerMaxOpenSockets = 13U;
// ESP-IDF v6.0.2 and v6.1 httpd_config.stack_size is bytes. (On Xtensa sizeof(StackType_t)
// is 1, so every FreeRTOS stack figure in this repo is bytes — httpd is not special.)
//
// The deepest handlers (GET /api/gateway, POST /api/ota) leave less than half of this free. DO NOT
// shrink it to squeeze the allocation into a smaller free block: the fix for that is start ordering
// (web_ui's init_after: [wifi], which systemInit() applies through GeneratedConfig::kInitOrder),
// not less stack.
static constexpr uint16_t kHttpServerStackBytes = 10240U;
/// Socket send/recv timeout. ESP-IDF's default is 5 s; a SoftAP link sharing
/// the radio with BLE advertising can stall longer than that.
static constexpr uint16_t kHttpServerSocketTimeoutSeconds = 15U;
#if defined(CONFIG_PM_DEBUG_FAULT_INJECTION) && CONFIG_PM_DEBUG_FAULT_INJECTION
static constexpr bool kDebugFaultInjection = true;
#else
static constexpr bool kDebugFaultInjection = false;
#endif
/// httpd's URI handler table; the registrations are counted against it after the route table.
static constexpr uint16_t kHttpUriHandlerMax = 64U;
EXT_RAM_BSS_ATTR static char s_ota_chunk_buffer[kOtaChunkSize] = {};
EXT_RAM_BSS_ATTR static char s_config_post_body[kMaxConfigPostBodyBytes + 1U] = {};
// Snapshot of the 24 h hashrate history for GET /api/metrics/history. httpd runs one
// handler at a time, so a single static buffer is enough.
EXT_RAM_BSS_ATTR static PMGateway::HashrateHistoryPoint
    s_hashrate_history_scratch[PMGateway::HASHRATE_HISTORY_CAPACITY] = {};

static PMHelpers::StackWatch s_http_stack_watch;
static constexpr BaseType_t kHttpServerCore =
#if (portNUM_PROCESSORS > 1)
    0;
#else
    tskNO_AFFINITY;
#endif
EXT_RAM_BSS_ATTR static PMLogging::TcpLogMirror::LogEntry
    g_logs_json_entries[kGatewayLogsMaxEntries] = {};

struct StackWatermarkScope
{
    explicit StackWatermarkScope(const char *name) : name_(name) {}
    ~StackWatermarkScope()
    {
        PMHelpers::logCurrentTaskStackWatermark(TAG, name_, kHttpServerStackBytes,
                                                &s_http_stack_watch);
    }

    const char *name_;
};

static bool uri_match_wildcard_strip_query(const char *uri_template, const char *uri,
                                           size_t match_upto)
{
    if (uri_template == nullptr || uri == nullptr)
    {
        return false;
    }

    size_t path_match_upto = match_upto;
    const char *query = std::strchr(uri, '?');
    if (query != nullptr)
    {
        const size_t path_len = static_cast<size_t>(query - uri);
        if (path_match_upto > path_len)
        {
            path_match_upto = path_len;
        }
    }

    return httpd_uri_match_wildcard(uri_template, uri, path_match_upto);
}

static esp_err_t registerUriHandler(httpd_handle_t server, const httpd_uri_t *uri_desc,
                                    const char *label, bool required)
{
    if (server == nullptr || uri_desc == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t err = httpd_register_uri_handler(server, uri_desc);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register URI handler '%s': %s", label, esp_err_to_name(err));
        if (required)
        {
            (void)httpd_stop(server);
        }
    }
    return err;
}

/// Never cached: every API answer, the SPA shell and the redirects.
void PMWebUI::setNoCacheHeaders(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
}

using PMWebUI::setNoCacheHeaders;

/// A JSON answer that is never cached.
static void setJsonNoCacheHeaders(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    setNoCacheHeaders(req);
}

/**
 * @brief Send a JSON string a builder allocated, then free it
 *
 * A failed build (an error or no string) answers 500 with @p fail_msg.
 */
static esp_err_t sendBuiltJson(httpd_req_t *req, esp_err_t build_err, char *json,
                               const char *fail_msg)
{
    if ((build_err != ESP_OK) || (json == nullptr))
    {
        PMGateway::DeviceGateway::freeJson(json);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, fail_msg);
        return ESP_FAIL;
    }

    setJsonNoCacheHeaders(req);
    const esp_err_t send_err = httpd_resp_sendstr(req, json);
    PMGateway::DeviceGateway::freeJson(json);
    return send_err;
}

// Bound by the composition root before the server starts (HttpServer::bind(),
// HttpServer::bindLogMirror()); nullptr is a part this board does not have.
static PMWebUI::HttpServerDeps s_deps;

static PMGateway::DeviceGateway *getDeviceGateway()
{
    return s_deps.gateway;
}

static PMWifi::WiFiManager *getWiFiManager()
{
    return s_deps.wifi;
}

static PMOta::OtaManager *getOtaManager()
{
    return s_deps.ota;
}

/// The product's pages (HttpServer::setPageHandler()); nullptr on an image without a dashboard.
static PMWebUI::PageHandler s_page_handler = nullptr;

static esp_err_t sendPage(httpd_req_t *req, const char *path)
{
    return (s_page_handler != nullptr) ? s_page_handler(req, path) : ESP_ERR_NOT_FOUND;
}

/// The dashboard app's index, for each of its pages.
static esp_err_t sendSpaIndex(httpd_req_t *req)
{
    const esp_err_t page_err = sendPage(req, "/");
    if (page_err != ESP_ERR_NOT_FOUND)
    {
        return page_err;
    }

    httpd_resp_set_type(req, "text/plain");
    setNoCacheHeaders(req);
    if (req->method == HTTP_HEAD)
    {
        return httpd_resp_send(req, nullptr, 0);
    }
    return httpd_resp_sendstr(
        req,
        "Dashboard disabled on this board. Use API endpoints: "
        "/api/gateway, /api/config, /api/metrics, /api/logs.");
}

/// The setup hotspot is up. A flag read: it runs on every page request, so nothing
/// here may build JSON or allocate.
static bool isProvisioningAPActive()
{
    const PMWifi::WiFiManager *wifi = getWiFiManager();
    return (wifi != nullptr) && wifi->isProvisioningAPActive();
}

/**
 * @brief The web API's restart, once the answer is on its way
 *
 * The coordinated quiesce waits kApiRestartResponseGraceMs for the response to leave,
 * stops the components in order, then the chip restarts. Never returns.
 */
[[noreturn]] static void restartAfterResponse(const char *reason)
{
    PMCore::runCoordinatedQuiesce(reason, kApiRestartResponseGraceMs);
    esp_restart();
}

/// The Reboot remedy (POST /api/actions, fault banners): the same sequence as /api/reboot.
static esp_err_t rebootActionHandler(void * /*ctx*/)
{
    restartAfterResponse("api action reboot");
}

static bool isOtaEnabled()
{
    const PMOta::OtaManager *ota = getOtaManager();
    return (ota != nullptr) && ota->isEnabled();
}

static int httpdRecv(void *ctx, char *buf, size_t len)
{
    return httpd_req_recv(static_cast<httpd_req_t *>(ctx), buf, len);
}

PMWebUI::BodyRecvSource PMWebUI::requestBody(httpd_req_t *req, uint32_t max_timeouts)
{
    return {httpdRecv, req, HTTPD_SOCK_ERR_TIMEOUT, max_timeouts};
}
using PMWebUI::readQueryParam;
using PMWebUI::requestBody;

/// GET /api/status and /api/config: one section of the gateway JSON.
static esp_err_t sendGatewaySection(httpd_req_t *req, PMGateway::GatewaySection section)
{
    PMGateway::DeviceGateway *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    char *json_str = nullptr;
    const esp_err_t err = gateway->buildSectionJson(section, &json_str);
    return sendBuiltJson(req, err, json_str, "Gateway unavailable");
}

static esp_err_t sendJsonChunkRaw(httpd_req_t *req, const char *data, size_t data_len)
{
    if (req == nullptr || (data == nullptr && data_len > 0U))
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (data_len == 0U)
    {
        return ESP_OK;
    }

    return httpd_resp_send_chunk(req, data, static_cast<ssize_t>(data_len));
}

static char toHexUpper(uint8_t value)
{
    return (value < 10U) ? static_cast<char>('0' + value) : static_cast<char>('A' + (value - 10U));
}

static esp_err_t sendJsonEscapedStringChunked(httpd_req_t *req, const char *text)
{
    if (req == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const char *source = (text != nullptr) ? text : "";
    char chunk[kLogsJsonChunkBytes] = {};
    size_t chunk_len = 0U;

    for (size_t i = 0U; source[i] != '\0'; i++)
    {
        const uint8_t ch = static_cast<uint8_t>(source[i]);
        char escaped[6] = {};
        const char *emit_ptr = nullptr;
        size_t emit_len = 0U;

        switch (ch)
        {
        case static_cast<uint8_t>('\"'):
            emit_ptr = "\\\"";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\\'):
            emit_ptr = "\\\\";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\b'):
            emit_ptr = "\\b";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\f'):
            emit_ptr = "\\f";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\n'):
            emit_ptr = "\\n";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\r'):
            emit_ptr = "\\r";
            emit_len = 2U;
            break;
        case static_cast<uint8_t>('\t'):
            emit_ptr = "\\t";
            emit_len = 2U;
            break;
        default:
            if (ch < 0x20U)
            {
                escaped[0] = '\\';
                escaped[1] = 'u';
                escaped[2] = '0';
                escaped[3] = '0';
                escaped[4] = toHexUpper(static_cast<uint8_t>(ch >> 4U));
                escaped[5] = toHexUpper(static_cast<uint8_t>(ch & 0x0FU));
                emit_ptr = escaped;
                emit_len = 6U;
            }
            else
            {
                escaped[0] = static_cast<char>(ch);
                emit_ptr = escaped;
                emit_len = 1U;
            }
            break;
        }

        if ((chunk_len + emit_len) > sizeof(chunk))
        {
            esp_err_t flush_err = sendJsonChunkRaw(req, chunk, chunk_len);
            if (flush_err != ESP_OK)
            {
                return flush_err;
            }
            chunk_len = 0U;
        }

        (void)std::memcpy(&chunk[chunk_len], emit_ptr, emit_len);
        chunk_len += emit_len;
    }

    return sendJsonChunkRaw(req, chunk, chunk_len);
}

static esp_err_t sendRedirect(httpd_req_t *req, const char *location)
{
    if (req == nullptr || location == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    setNoCacheHeaders(req);
    httpd_resp_set_type(req, "text/plain");

    if (req->method == HTTP_HEAD)
    {
        return httpd_resp_send(req, nullptr, 0);
    }

    return httpd_resp_sendstr(req, "Redirecting to settings...");
}

/// Every non-API path: the setup page's entry points while the setup hotspot is up, the
/// dashboard's files, and the dashboard app's index for its pages.
static esp_err_t handleWebRoute(httpd_req_t *req)
{
    if (req == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (req->uri[0] == '\0')
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid URI");
        return ESP_FAIL;
    }

    // The bare address and the old /settings path open the setup page.
    const bool setup_hotspot = isProvisioningAPActive();
    if (setup_hotspot && PMWebUI::redirectsToSetupPage(req->uri))
    {
        return sendRedirect(req, PMWebUI::SETUP_PAGE_URL);
    }

    char path[128] = {};
    PMWebUI::copyUriPath(req->uri, path, sizeof(path));
    const esp_err_t page_err = sendPage(req, path);
    if (page_err != ESP_ERR_NOT_FOUND)
    {
        return page_err;
    }

    if (PMWebUI::isSpaPath(req->uri))
    {
        return sendSpaIndex(req);
    }

    if (setup_hotspot)
    {
        return sendRedirect(req, PMWebUI::SETUP_PAGE_URL);
    }

    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
}

namespace PMWebUI
{

HttpServer::HttpServer(uint16_t port) : port_(port)
{
}

HttpServer::~HttpServer()
{
    stop();
}

void HttpServer::bind(const HttpServerDeps &deps)
{
    s_deps.gateway = deps.gateway;
    s_deps.wifi = deps.wifi;
    s_deps.ota = deps.ota;
}

void HttpServer::bindLogMirror(PMLogging::TcpLogMirror *log_mirror)
{
    s_deps.log_mirror = log_mirror;
}

esp_err_t HttpServer::initialize()
{
    ESP_LOGI(TAG, "HTTP server initialized (port %u)", port_);
    return ESP_OK;
}

static const char *wifiAuthModeToString(wifi_auth_mode_t auth_mode)
{
    switch (auth_mode)
    {
    case WIFI_AUTH_OPEN:
        return "open";
    case WIFI_AUTH_WEP:
        return "wep";
    case WIFI_AUTH_WPA_PSK:
        return "wpa_psk";
    case WIFI_AUTH_WPA2_PSK:
        return "wpa2_psk";
    case WIFI_AUTH_WPA_WPA2_PSK:
        return "wpa_wpa2_psk";
    case WIFI_AUTH_WPA2_ENTERPRISE:
        return "wpa2_enterprise";
    case WIFI_AUTH_WPA3_PSK:
        return "wpa3_psk";
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return "wpa2_wpa3_psk";
    case WIFI_AUTH_WAPI_PSK:
        return "wapi_psk";
    default:
        return "unknown";
    }
}

/**
 * @brief Every route the server registers, in registration order
 *
 * A friend of HttpServer: it names the private handlers. Each route is required: a
 * failed registration stops the server. The catch-all comes last because httpd hands a
 * request to the first handler whose URI matches. The dashboard's pages (/,
 * /config, /pool, ...) have no routes of their own: the catch-all serves every SPA path.
 */
struct HttpRouteTable
{
    static constexpr HttpRoute kRoutes[] = {
        {"/api/status", HTTP_GET, HttpServer::handleGetStatus, RouteWhen::ALWAYS},
        {"/api/config", HTTP_GET, HttpServer::handleGetConfig, RouteWhen::ALWAYS},
        {"/api/config", HTTP_POST, HttpServer::handlePostConfig, RouteWhen::ALWAYS},
        {"/api/gateway", HTTP_GET, HttpServer::handleGetGateway, RouteWhen::ALWAYS},
        {"/api/metrics", HTTP_GET, HttpServer::handleGetMetrics, RouteWhen::ALWAYS},
        {"/api/metrics/history", HTTP_GET, HttpServer::handleGetMetricsHistory, RouteWhen::ALWAYS},
        {"/api/scoreboard", HTTP_GET, HttpServer::handleGetScoreboard, RouteWhen::ALWAYS},
        {"/api/diagnostics/stacks", HTTP_GET, HttpServer::handleGetStackDiagnostics,
         RouteWhen::ALWAYS},
        {"/api/logs", HTTP_GET, HttpServer::handleGetLogs, RouteWhen::ALWAYS},
        {"/api/faults", HTTP_GET, HttpServer::handleGetFaults, RouteWhen::ALWAYS},
        {"/api/faults", HTTP_POST, HttpServer::handlePostFaults, RouteWhen::ALWAYS},
        {"/api/actions", HTTP_POST, HttpServer::handlePostActions, RouteWhen::ALWAYS},
        {"/api/debug/inject", HTTP_POST, HttpServer::handlePostDebugInject,
         RouteWhen::DEBUG_INJECT},
        {"/api/wifi/scan", HTTP_GET, HttpServer::handleGetWifiScan, RouteWhen::ALWAYS},
        {"/api/timezones", HTTP_GET, HttpServer::handleGetTimezones, RouteWhen::ALWAYS},
        {"/api/timezone/suggest", HTTP_GET, HttpServer::handleGetTimezoneSuggest,
         RouteWhen::ALWAYS},
        {"/api/gateway", HTTP_POST, HttpServer::handlePostGateway, RouteWhen::ALWAYS},
        {"/api/ota", HTTP_POST, HttpServer::handlePostOta, RouteWhen::OTA_ENABLED},
        {"/api/ota/pull", HTTP_POST, HttpServer::handlePostOtaPull, RouteWhen::OTA_ENABLED},
        {"/api/ota/check", HTTP_POST, HttpServer::handlePostOtaCheck, RouteWhen::OTA_ENABLED},
        {"/api/reboot", HTTP_POST, HttpServer::handlePostReboot, RouteWhen::ALWAYS},
    };

    /// Non-API web routes: the setup page's entry points on the setup hotspot, the
    /// embedded assets and the SPA fallback.
    static constexpr HttpRoute kCatchAll[] = {
        {"/*", HTTP_GET, handleWebRoute, RouteWhen::ALWAYS},
        {"/*", HTTP_HEAD, handleWebRoute, RouteWhen::ALWAYS},
    };
};

/// True when a route with this condition is registered on this image and board.
static bool routeEnabled(RouteWhen when)
{
    switch (when)
    {
    case RouteWhen::OTA_ENABLED:
        return isOtaEnabled();
    case RouteWhen::DEBUG_INJECT:
        return kDebugFaultInjection;
    case RouteWhen::ALWAYS:
    default:
        return true;
    }
}

template <size_t N>
static constexpr uint16_t countRoutes(const HttpRoute (&routes)[N], RouteWhen when)
{
    uint16_t count = 0U;
    for (const HttpRoute &route : routes)
    {
        if (route.when == when)
        {
            count++;
        }
    }
    return count;
}

// URI handler budget, counted from the tables.
static constexpr uint16_t kHttpUriHandlerSlotsRoutes =
    countRoutes(HttpRouteTable::kRoutes, RouteWhen::ALWAYS);
static constexpr uint16_t kHttpUriHandlerSlotsOta =
    countRoutes(HttpRouteTable::kRoutes, RouteWhen::OTA_ENABLED);
static constexpr uint16_t kHttpUriHandlerSlotsDebug =
    kDebugFaultInjection ? countRoutes(HttpRouteTable::kRoutes, RouteWhen::DEBUG_INJECT) : 0U;
static constexpr uint16_t kHttpUriHandlerSlotsCatchAll =
    countRoutes(HttpRouteTable::kCatchAll, RouteWhen::ALWAYS);
static constexpr uint16_t kHttpUriHandlerSlotsRegistered =
    kHttpUriHandlerSlotsRoutes + kHttpUriHandlerSlotsOta + kHttpUriHandlerSlotsDebug +
    kHttpUriHandlerSlotsCatchAll;
static_assert(kHttpUriHandlerSlotsRegistered < kHttpUriHandlerMax,
              "HTTP URI handler registrations exceed configured table size");

/// What HttpServer::addRoutes() was given, counted against the same table.
struct RouteGroup
{
    const HttpRoute *routes;
    size_t count;
};
static constexpr size_t kMaxRouteGroups = 4U;
static RouteGroup s_route_groups[kMaxRouteGroups] = {};
static size_t s_route_group_count = 0U;
static size_t s_added_route_count = 0U;

esp_err_t HttpServer::addRoutes(const HttpRoute *routes, size_t count)
{
    if ((routes == nullptr) || (count == 0U))
    {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t free_slots =
        static_cast<size_t>(kHttpUriHandlerMax - kHttpUriHandlerSlotsRegistered) - s_added_route_count;
    if ((s_route_group_count >= kMaxRouteGroups) || (count > free_slots))
    {
        ESP_LOGE(TAG, "No room for %u more routes", static_cast<unsigned>(count));
        return ESP_ERR_NO_MEM;
    }
    s_route_groups[s_route_group_count] = {routes, count};
    s_route_group_count++;
    s_added_route_count += count;
    return ESP_OK;
}

void HttpServer::setPageHandler(PageHandler handler)
{
    s_page_handler = handler;
}

static const char *httpMethodName(httpd_method_t method)
{
    switch (method)
    {
    case HTTP_HEAD:
        return "HEAD";
    case HTTP_POST:
        return "POST";
    case HTTP_GET:
    default:
        return "GET";
    }
}

/**
 * @brief Register @p count @p routes in order, skipping those this image or board does not have
 *
 * Every route is required: the first failure stops the server and is returned.
 */
static esp_err_t registerRequiredRoutes(httpd_handle_t server, const HttpRoute *routes, size_t count)
{
    for (size_t i = 0U; i < count; i++)
    {
        const HttpRoute &route = routes[i];
        if (!routeEnabled(route.when))
        {
            if (route.when == RouteWhen::OTA_ENABLED)
            {
                ESP_LOGI(TAG, "OTA endpoint disabled by board web.enable_ota=false");
            }
            continue;
        }

        char label[48] = {};
        (void)std::snprintf(label, sizeof(label), "%s %s", route.uri,
                            httpMethodName(route.method));
        const httpd_uri_t uri_desc = {
            .uri = route.uri, .method = route.method, .handler = route.handler, .user_ctx = nullptr};
        const esp_err_t err = registerUriHandler(server, &uri_desc, label, true);
        if (err != ESP_OK)
        {
            return err;
        }
        if (route.when == RouteWhen::DEBUG_INJECT)
        {
            ESP_LOGW(TAG, "TEST IMAGE: POST %s enabled", route.uri);
        }
    }
    return ESP_OK;
}

static httpd_config_t makeHttpdConfig(uint16_t port)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.stack_size = kHttpServerStackBytes;
    config.max_open_sockets = kHttpServerMaxOpenSockets;
    config.backlog_conn = kHttpServerMaxOpenSockets;
    config.max_uri_handlers = kHttpUriHandlerMax;
    config.lru_purge_enable = true;
    // TCP keepalive turns a silently vanished peer (sleeping laptop, dropped
    // Wi-Fi) into a hard recv error in ~20 s instead of an endless stream of
    // HTTPD_SOCK_ERR_TIMEOUT. This matters most for OTA, where the handler owns
    // the single httpd task for the whole upload, and it also reaps stale
    // dashboard sockets so max_open_sockets does not fill with dead peers.
    config.keep_alive_enable = true;
    // ESP-IDF defaults both to 5 s, which is not enough when Bluetooth is
    // enabled: the coexistence arbiter time-slices the radio, and a SoftAP link
    // to a phone can stall well past 5 s. That surfaced as
    // `httpd_sock_err: error in send : 11` (EAGAIN) followed by `uri handler
    // execution failed` -- the provisioning portal accepted the form, failed to
    // deliver the response, and appeared to hang with nothing saved. Keepalive
    // above still reaps genuinely dead peers in ~20 s, so a longer timeout costs
    // nothing when the client really has gone.
    config.send_wait_timeout = kHttpServerSocketTimeoutSeconds;
    config.recv_wait_timeout = kHttpServerSocketTimeoutSeconds;
    config.uri_match_fn = uri_match_wildcard_strip_query;
    config.core_id = kHttpServerCore;
    config.task_caps = PMHelpers::taskStackCapsCacheSafe();
    return config;
}

/**
 * @brief httpd_start() with the heap logged around it, on success as well as failure
 *
 * The task stack is a single contiguous kHttpServerStackBytes allocation from the
 * cache-safe internal heap, a start failure is fatal to systemInit(), and the margin is
 * only a few KB in SoftAP mode, so every boot records how close it came.
 */
static esp_err_t startDaemon(httpd_handle_t *server, const httpd_config_t &config)
{
    const PMHelpers::HeapSnapshot heap_before = PMHelpers::captureHeapSnapshot();
    const esp_err_t err = httpd_start(server, &config);
    char heap_msg[128] = {};
    PMHelpers::formatHeapSnapshot(heap_before, heap_msg, sizeof(heap_msg));
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s (%s)", esp_err_to_name(err), heap_msg);
        return err;
    }
    ESP_LOGI(TAG, "HTTP server task stack %u bytes allocated; pre-start heap: %s",
             static_cast<unsigned>(kHttpServerStackBytes), heap_msg);
    return ESP_OK;
}

esp_err_t HttpServer::start()
{
    if (server_ != nullptr)
    {
        return ESP_OK;
    }

    // The web API is where reboot lives, so it owns the Reboot remedy too.
    (void)PMCore::registerFaultActionHandler(PMCore::FaultAction::REBOOT, rebootActionHandler,
                                             nullptr);

    const httpd_config_t config = makeHttpdConfig(port_);
    esp_err_t err = startDaemon(&server_, config);
    if (err != ESP_OK)
    {
        return err;
    }

    err = registerRequiredRoutes(server_, HttpRouteTable::kRoutes, std::size(HttpRouteTable::kRoutes));
    for (size_t i = 0U; (err == ESP_OK) && (i < s_route_group_count); i++)
    {
        err = registerRequiredRoutes(server_, s_route_groups[i].routes, s_route_groups[i].count);
    }
    if (err == ESP_OK)
    {
        err = registerRequiredRoutes(server_, HttpRouteTable::kCatchAll,
                                     std::size(HttpRouteTable::kCatchAll));
    }
    if (err != ESP_OK)
    {
        // registerUriHandler() has stopped the daemon.
        server_ = nullptr;
        return err;
    }

    ESP_LOGI(TAG, "HTTP server started on port %u", port_);
    return ESP_OK;
}

esp_err_t HttpServer::stop()
{
    if (server_ == nullptr)
    {
        return ESP_OK;
    }

    esp_err_t err = httpd_stop(server_);
    server_ = nullptr;

    ESP_LOGI(TAG, "HTTP server stopped");
    return err;
}

// ============================================================================
// GET /api/status
// ============================================================================

esp_err_t HttpServer::handleGetStatus(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_status");
    return sendGatewaySection(req, PMGateway::GatewaySection::STATUS);
}

// ============================================================================
// GET /api/config
// ============================================================================

esp_err_t HttpServer::handleGetConfig(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_config");
    return sendGatewaySection(req, PMGateway::GatewaySection::CONFIG);
}

// ============================================================================
// GET /api/gateway
// ============================================================================

esp_err_t HttpServer::handleGetGateway(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_gateway");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    char *json_str = nullptr;
    const esp_err_t err = gateway->buildUnifiedJson(&json_str);
    return sendBuiltJson(req, err, json_str, "Failed to build gateway JSON");
}

static int hexDigitValue(char ch)
{
    if (ch >= '0' && ch <= '9')
    {
        return static_cast<int>(ch - '0');
    }
    if (ch >= 'A' && ch <= 'F')
    {
        return static_cast<int>(ch - 'A' + 10);
    }
    if (ch >= 'a' && ch <= 'f')
    {
        return static_cast<int>(ch - 'a' + 10);
    }
    return -1;
}

static bool decodePercentEncoded(const char *in, char *out, size_t out_size)
{
    if (in == nullptr || out == nullptr || out_size == 0U)
    {
        return false;
    }

    size_t written = 0U;
    for (size_t i = 0U; in[i] != '\0' && (written + 1U) < out_size;)
    {
        const char ch = in[i];
        if (ch == '+')
        {
            out[written++] = ' ';
            ++i;
        }
        else if (ch == '%' && in[i + 1U] != '\0' && in[i + 2U] != '\0')
        {
            const int hi = hexDigitValue(in[i + 1U]);
            const int lo = hexDigitValue(in[i + 2U]);
            if (hi < 0 || lo < 0)
            {
                out[written++] = ch;
                ++i;
                continue;
            }
            out[written++] = static_cast<char>((hi << 4) | lo);
            i += 3U;
        }
        else
        {
            out[written++] = ch;
            ++i;
        }
    }

    out[written] = '\0';
    return written > 0U;
}

bool readQueryParam(const char *uri, const char *key, char *out, size_t out_size)
{
    if (uri == nullptr || key == nullptr || out == nullptr || out_size == 0U)
    {
        return false;
    }

    out[0] = '\0';
    const char *query = std::strchr(uri, '?');
    if (query == nullptr)
    {
        return false;
    }

    ++query;
    const size_t key_len = std::strlen(key);
    while (query[0] != '\0')
    {
        if (std::strncmp(query, key, key_len) == 0 && query[key_len] == '=')
        {
            query += key_len + 1U;
            char raw[64] = {};
            size_t written = 0U;
            while (query[written] != '\0' && query[written] != '&' &&
                   (written + 1U) < sizeof(raw))
            {
                raw[written] = query[written];
                ++written;
            }
            raw[written] = '\0';
            if (written == 0U)
            {
                return false;
            }
            return decodePercentEncoded(raw, out, out_size);
        }

        const char *amp = std::strchr(query, '&');
        if (amp == nullptr)
        {
            break;
        }
        query = amp + 1U;
    }

    return false;
}

static uint32_t parseQueryUint(const char *uri, const char *key, uint32_t default_value)
{
    char text[16] = {};
    if (!readQueryParam(uri, key, text, sizeof(text)))
    {
        return default_value;
    }

    char *end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text)
    {
        return default_value;
    }
    return static_cast<uint32_t>(value);
}

// ============================================================================
// GET /api/timezones
// ============================================================================

esp_err_t HttpServer::handleGetTimezones(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_timezones");
    char query[48] = {};
    (void)readQueryParam(req->uri, "q", query, sizeof(query));
    const size_t offset = static_cast<size_t>(parseQueryUint(req->uri, "offset", 0U));
    const size_t limit = static_cast<size_t>(parseQueryUint(req->uri, "limit", 25U));

    char *json_str = nullptr;
    const esp_err_t err =
        PMGateway::timezoneBuildCatalogJson(query, offset, limit, &json_str);
    return sendBuiltJson(req, err, json_str, "Failed to build timezone list");
}

// ============================================================================
// GET /api/timezone/suggest
// ============================================================================

esp_err_t HttpServer::handleGetTimezoneSuggest(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_timezone_suggest");
    char context_text[16] = "config";
    (void)readQueryParam(req->uri, "context", context_text, sizeof(context_text));

    if (std::strcmp(context_text, "config") == 0)
    {
        PMGateway::timezoneRequestDetection(PMGateway::TimezoneDetectContext::CONFIG);
    }
    else
    {
        PMGateway::timezoneRequestDetection(PMGateway::TimezoneDetectContext::BOOT);
    }

    char *json_str = nullptr;
    const esp_err_t err = PMGateway::timezoneBuildSuggestJson(&json_str);
    return sendBuiltJson(req, err, json_str, "Failed to build timezone suggestion");
}

// ============================================================================
// GET /api/metrics
// ============================================================================

esp_err_t HttpServer::handleGetMetrics(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_metrics");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    char *json_str = nullptr;
    const esp_err_t err = gateway->buildMetricsJson(&json_str);
    return sendBuiltJson(req, err, json_str, "Failed to build metrics JSON");
}

// ============================================================================
// GET /api/metrics/history
// ============================================================================

namespace
{

/** Small buffered writer over httpd chunked responses: no heap, no cJSON. */
struct ChunkedJsonWriter
{
    httpd_req_t *req;
    char buffer[512];
    size_t length;
    esp_err_t error;
};

void flushChunkedJson(ChunkedJsonWriter &writer)
{
    if (writer.error == ESP_OK && writer.length > 0U)
    {
        writer.error = sendJsonChunkRaw(writer.req, writer.buffer, writer.length);
    }
    writer.length = 0U;
}

void appendChunkedJson(ChunkedJsonWriter &writer, const char *text)
{
    const size_t text_length = std::strlen(text);
    if (writer.length + text_length > sizeof(writer.buffer))
    {
        flushChunkedJson(writer);
    }
    if (text_length > sizeof(writer.buffer))
    {
        if (writer.error == ESP_OK)
        {
            writer.error = sendJsonChunkRaw(writer.req, text, text_length);
        }
        return;
    }
    std::memcpy(&writer.buffer[writer.length], text, text_length);
    writer.length += text_length;
}

} // namespace

esp_err_t HttpServer::handleGetMetricsHistory(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_metrics_history");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    size_t count = 0U;
    uint32_t now_s = 0U;
    if (gateway->copyHashrateHistory(s_hashrate_history_scratch,
                                     PMGateway::HASHRATE_HISTORY_CAPACITY, &count,
                                     &now_s) != ESP_OK)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Metrics history busy");
        return ESP_FAIL;
    }

    setJsonNoCacheHeaders(req);

    ChunkedJsonWriter writer = {};
    writer.req = req;
    writer.error = ESP_OK;

    char item[96] = {};
    (void)std::snprintf(item, sizeof(item),
                        "{\"schema_version\":1,\"interval_s\":%lu,\"now_s\":%lu,",
                        static_cast<unsigned long>(PMGateway::HASHRATE_HISTORY_BUCKET_SECONDS),
                        static_cast<unsigned long>(now_s));
    appendChunkedJson(writer, item);

    appendChunkedJson(writer, "\"timestamps_s\":[");
    for (size_t i = 0U; i < count; i++)
    {
        (void)std::snprintf(item, sizeof(item), (i == 0U) ? "%lu" : ",%lu",
                            static_cast<unsigned long>(s_hashrate_history_scratch[i].bucket_start_s));
        appendChunkedJson(writer, item);
    }
    appendChunkedJson(writer, "],\"hashrate_hs\":[");
    for (size_t i = 0U; i < count; i++)
    {
        (void)std::snprintf(item, sizeof(item), (i == 0U) ? "%.0f" : ",%.0f",
                            static_cast<double>(s_hashrate_history_scratch[i].hashrate_hs));
        appendChunkedJson(writer, item);
    }
    appendChunkedJson(writer, "]}");
    flushChunkedJson(writer);

    if (writer.error != ESP_OK)
    {
        return writer.error;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ============================================================================
// GET /api/scoreboard
// ============================================================================

esp_err_t HttpServer::handleGetScoreboard(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_scoreboard");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    PMMining::ShareScoreboardEntry entries[PMMining::SHARE_SCOREBOARD_SIZE] = {};
    size_t count = 0U;
    if (gateway->copyTopShares(entries, PMMining::SHARE_SCOREBOARD_SIZE, &count) != ESP_OK)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Scoreboard unavailable");
        return ESP_FAIL;
    }

    // Same shape as ESP-Miner's /api/system/scoreboard: array, highest difficulty first.
    // difficulty is emitted as an integer literal so values above 2^53 stay exact.
    static constexpr size_t SCOREBOARD_ENTRY_JSON_MAX = 64U;
    char json[2U + (PMMining::SHARE_SCOREBOARD_SIZE * SCOREBOARD_ENTRY_JSON_MAX)] = {};
    size_t length = 0U;
    json[length] = '[';
    length++;
    for (size_t i = 0U; i < count; i++)
    {
        const int written = std::snprintf(
            &json[length], sizeof(json) - length, "%s{\"difficulty\":%llu,\"ntime\":%lu}",
            (i == 0U) ? "" : ",", static_cast<unsigned long long>(entries[i].difficulty),
            static_cast<unsigned long>(entries[i].ntime));
        if ((written < 0) || (static_cast<size_t>(written) >= (sizeof(json) - length)))
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Scoreboard too large");
            return ESP_FAIL;
        }
        length += static_cast<size_t>(written);
    }
    json[length] = ']';
    length++;

    setJsonNoCacheHeaders(req);
    return httpd_resp_send(req, json, static_cast<ssize_t>(length));
}

// ============================================================================
// GET /api/diagnostics/stacks
// ============================================================================

esp_err_t HttpServer::handleGetStackDiagnostics(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_stacks");

    // Emits every task's stack low-water mark to the log. On demand rather than periodic: see "The
    // task stack watermark dump is deliberately NOT run periodically" in main/task_manager.cpp.
    PMHelpers::logAllTaskStackWatermarks("StackDiag");

    setJsonNoCacheHeaders(req);
    static const char kBody[] =
        "{\"status\":\"ok\",\"message\":\"Stack watermarks written to the log\"}";
    return httpd_resp_send(req, kBody, HTTPD_RESP_USE_STRLEN);
}

// ============================================================================
// GET /api/logs
// ============================================================================

esp_err_t HttpServer::handleGetLogs(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_logs");
    PMLogging::TcpLogMirror *log_mirror = s_deps.log_mirror;

    size_t entry_count = 0U;
    if (log_mirror != nullptr)
    {
        (void)std::memset(g_logs_json_entries, 0, sizeof(g_logs_json_entries));
        (void)log_mirror->getRecentLogs(g_logs_json_entries, kGatewayLogsMaxEntries, &entry_count);
        if (entry_count > kGatewayLogsMaxEntries)
        {
            entry_count = kGatewayLogsMaxEntries;
        }
    }

    setJsonNoCacheHeaders(req);

    char header_chunk[96] = {};
    int header_len =
        std::snprintf(header_chunk, sizeof(header_chunk),
                      "{\"schema_version\":1,\"available\":%s,\"count\":%lu,\"logs\":[",
                      (log_mirror != nullptr) ? "true" : "false",
                      static_cast<unsigned long>(entry_count));
    if (header_len <= 0 || static_cast<size_t>(header_len) >= sizeof(header_chunk))
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to serialize logs JSON");
        return ESP_FAIL;
    }

    esp_err_t err = sendJsonChunkRaw(req, header_chunk, static_cast<size_t>(header_len));
    if (err != ESP_OK)
    {
        return err;
    }

    for (size_t i = 0U; i < entry_count; i++)
    {
        if (i > 0U)
        {
            err = sendJsonChunkRaw(req, ",", 1U);
            if (err != ESP_OK)
            {
                return err;
            }
        }

        char entry_head[64] = {};
        int entry_head_len = std::snprintf(entry_head, sizeof(entry_head), "{\"timestamp_s\":%lu,\"message\":\"",
                                           static_cast<unsigned long>(g_logs_json_entries[i].timestamp_s));
        if (entry_head_len <= 0 || static_cast<size_t>(entry_head_len) >= sizeof(entry_head))
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Failed to serialize log entry");
            return ESP_FAIL;
        }

        err = sendJsonChunkRaw(req, entry_head, static_cast<size_t>(entry_head_len));
        if (err != ESP_OK)
        {
            return err;
        }

        err = sendJsonEscapedStringChunked(req, g_logs_json_entries[i].message);
        if (err != ESP_OK)
        {
            return err;
        }

        err = sendJsonChunkRaw(req, "\"}", 2U);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    err = sendJsonChunkRaw(req, "]}", 2U);
    if (err != ESP_OK)
    {
        return err;
    }

    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ============================================================================
// GET /api/wifi/scan
// ============================================================================

esp_err_t HttpServer::handleGetWifiScan(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_wifi_scan");
    auto *wifi = getWiFiManager();
    if (wifi == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "WiFi unavailable");
        return ESP_FAIL;
    }

    // The scan runs in the background (WiFiManager::requestNetworkScan) and this
    // answers from the cache at once: a blocking scan here held the single httpd
    // task for seconds, so the setup page's other requests went unanswered meanwhile.
    // ?refresh=1 asks for a new scan; the client polls while "scanning" is true.
    bool refresh = false;
    {
        char value[8] = {};
        if (readQueryParam(req->uri, "refresh", value, sizeof(value)))
        {
            refresh = (std::strcmp(value, "1") == 0);
        }
    }

    PMWifi::ScannedNetwork networks[PMWifi::kMaxScannedNetworks] = {};
    size_t network_count = 0U;
    uint32_t age_ms = UINT32_MAX;
    bool scanning = false;
    wifi->getScannedNetworks(networks, PMWifi::kMaxScannedNetworks, &network_count, &age_ms,
                             &scanning);

    if (refresh || ((age_ms == UINT32_MAX) && !scanning))
    {
        const esp_err_t scan_err = wifi->requestNetworkScan();
        if (scan_err == ESP_OK)
        {
            scanning = true;
        }
        else if ((scan_err != ESP_ERR_NOT_FINISHED) && (age_ms == UINT32_MAX))
        {
            ESP_LOGW(TAG, "WiFi scan failed to start: %s", esp_err_to_name(scan_err));
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "WiFi scan failed");
            return ESP_FAIL;
        }
        else
        {
            // Refused (one runs, or the last is recent): the cache answers.
        }
    }

    setJsonNoCacheHeaders(req);

    {
        char head_chunk[64] = {};
        const int head_len = (age_ms == UINT32_MAX)
                                 ? std::snprintf(head_chunk, sizeof(head_chunk),
                                                 "{\"scanning\":%s,\"age_s\":null,\"networks\":[",
                                                 scanning ? "true" : "false")
                                 : std::snprintf(head_chunk, sizeof(head_chunk),
                                                 "{\"scanning\":%s,\"age_s\":%u,\"networks\":[",
                                                 scanning ? "true" : "false",
                                                 static_cast<unsigned int>(age_ms / 1000U));
        if ((head_len <= 0) || (static_cast<size_t>(head_len) >= sizeof(head_chunk)))
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Failed to serialize WiFi scan JSON");
            return ESP_FAIL;
        }
        const esp_err_t head_err =
            sendJsonChunkRaw(req, head_chunk, static_cast<size_t>(head_len));
        if (head_err != ESP_OK)
        {
            return head_err;
        }
    }
    esp_err_t err = ESP_OK;

    for (size_t i = 0U; i < network_count; i++)
    {
        if (i > 0U)
        {
            err = sendJsonChunkRaw(req, ",", 1U);
            if (err != ESP_OK)
            {
                return err;
            }
        }

        err = sendJsonChunkRaw(req, "{\"ssid\":\"", 9U);
        if (err != ESP_OK)
        {
            return err;
        }

        err = sendJsonEscapedStringChunked(req, networks[i].ssid);
        if (err != ESP_OK)
        {
            return err;
        }

        char tail_chunk[80] = {};
        const int tail_len = std::snprintf(
            tail_chunk, sizeof(tail_chunk), "\",\"rssi\":%d,\"auth\":\"%s\",\"channel\":%u}",
            static_cast<int>(networks[i].rssi), wifiAuthModeToString(networks[i].auth_mode),
            static_cast<unsigned int>(networks[i].channel));
        if (tail_len <= 0 || static_cast<size_t>(tail_len) >= sizeof(tail_chunk))
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Failed to serialize WiFi scan JSON");
            return ESP_FAIL;
        }

        err = sendJsonChunkRaw(req, tail_chunk, static_cast<size_t>(tail_len));
        if (err != ESP_OK)
        {
            return err;
        }
    }

    err = sendJsonChunkRaw(req, "]}", 2U);
    if (err != ESP_OK)
    {
        return err;
    }

    return httpd_resp_send_chunk(req, nullptr, 0);
}

// ============================================================================
// POST /api/gateway
// ============================================================================

/**
 * @brief Receive the whole settings body into @p buf and terminate it
 *
 * A client that stops sending is cut off after kBodyMaxConsecutiveRecvTimeouts (408)
 * instead of holding the single httpd task. On failure the answer is sent here.
 * noinline: inlined, the receive state sat in handlePostGateway()'s frame under the apply.
 */
static __attribute__((noinline)) esp_err_t receiveGatewayBody(httpd_req_t *req, char *buf,
                                                               size_t expected_len)
{
    const PMWebUI::BodyRecvResult body =
        PMWebUI::receiveExactly(requestBody(req, kBodyMaxConsecutiveRecvTimeouts), buf, expected_len);
    if (body.status != PMWebUI::BodyRecvStatus::OK)
    {
        ESP_LOGE(TAG, "Gateway POST body read failed at %lu/%lu bytes: %d",
                 static_cast<unsigned long>(body.received),
                 static_cast<unsigned long>(expected_len), body.last_error);
        if (body.status == PMWebUI::BodyRecvStatus::TIMED_OUT)
        {
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Body read timed out");
        }
        else
        {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete body");
        }
        return ESP_FAIL;
    }
    buf[body.received] = '\0';
    return ESP_OK;
}

esp_err_t HttpServer::handlePostGateway(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_gateway");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    if (req->content_len <= 0)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }

    if (req->content_len > static_cast<int>(kMaxConfigPostBodyBytes))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large");
        return ESP_FAIL;
    }

    char *buf = s_config_post_body;
    (void)std::memset(buf, 0, sizeof(s_config_post_body));

    // The whole body before anything is applied.
    if (receiveGatewayBody(req, buf, static_cast<size_t>(req->content_len)) != ESP_OK)
    {
        return ESP_FAIL;
    }

    PMGateway::GatewayApplyResult apply_result = {};
    esp_err_t apply_err = gateway->applyUnifiedJson(buf, &apply_result);
    if (apply_err != ESP_OK)
    {
        const char *message = (apply_result.message[0] != '\0') ? apply_result.message
                                                                 : "Failed to apply settings";
        httpd_resp_send_err(req, apply_result.bad_request ? HTTPD_400_BAD_REQUEST
                                                          : HTTPD_500_INTERNAL_SERVER_ERROR,
                            message);
        // A 400 saved nothing. A 500 is a runtime failure after earlier sections were applied:
        // their follow-ups (Wi-Fi or pool reconnect) still have to run.
        if (!apply_result.bad_request)
        {
            (void)gateway->runPostResponseActions(apply_result);
        }
        return apply_err;
    }

    const char *message =
        (apply_result.message[0] != '\0') ? apply_result.message : "Settings applied.";
    char response[240] = {};
    std::snprintf(response, sizeof(response), "{\"status\":\"ok\",\"message\":\"%s\"}", message);

    httpd_resp_set_type(req, "application/json");
    esp_err_t response_err = httpd_resp_sendstr(req, response);
    gateway->runPostResponseActions(apply_result);
    return response_err;
}

// ============================================================================
// POST /api/config
// ============================================================================

esp_err_t HttpServer::handlePostConfig(httpd_req_t *req)
{
    return handlePostGateway(req);
}

// ============================================================================
// POST /api/ota
// ============================================================================

esp_err_t HttpServer::handlePostOta(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_ota");
    // The image itself (update slot, header magic, board lock, flash writes, the
    // reboot) is OtaManager's. This handler is the transport: Content-Length, the
    // receive loop and its stall bound, and the status code for each outcome.
    PMOta::OtaManager *ota = getOtaManager();
    if ((ota == nullptr) || !ota->isEnabled())
    {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "OTA endpoint is disabled");
        return ESP_FAIL;
    }

    // This handler owns the single httpd task for the whole upload. Refresh the
    // LRU counter up front so the socket cannot be purged in the window between
    // accept and dispatch while other clients connect.
    (void)httpd_sess_update_lru_counter(req->handle, httpd_req_to_sockfd(req));

    // Opt-in factory reset: erase NVS after the image is committed so the new
    // firmware reseeds its own board defaults on the next boot. Absent or
    // unreadable means "preserve settings" — this must fail safe.
    bool factory_reset = false;
    {
        char flag[8] = {};
        if (readQueryParam(req->uri, "factory_reset", flag, sizeof(flag)))
        {
            factory_reset = (std::strcmp(flag, "1") == 0);
        }
    }

    if (req->content_len <= 0)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty OTA payload");
        return ESP_FAIL;
    }

    const size_t content_len = static_cast<size_t>(req->content_len);
    if (content_len < PMOta::kOtaImagePrefixBytes)
    {
        // Below this the image cannot carry an esp_app_desc_t, so the board
        // identity could not be verified.
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Firmware image too small");
        return ESP_FAIL;
    }

    const PMOta::OtaBeginResult begin = ota->beginUpload(content_len, factory_reset);
    if (begin == PMOta::OtaBeginResult::NO_PARTITION)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }
    if (begin == PMOta::OtaBeginResult::TOO_LARGE)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Firmware exceeds OTA partition size");
        return ESP_FAIL;
    }
    if ((begin == PMOta::OtaBeginResult::PENDING_VERIFY) || (begin == PMOta::OtaBeginResult::BUSY))
    {
        // PENDING_VERIFY: esp_ota_begin() returned ESP_ERR_OTA_ROLLBACK_INVALID_STATE,
        // the running image is still pending verification, for roughly the first
        // minute after an update. BUSY: the miner is installing a pulled update. Say
        // so instead of reporting a generic failure. HTTPD_* has no 409, so the
        // status is set explicitly.
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(
            req, (begin == PMOta::OtaBeginResult::BUSY)
                     ? "{\"status\":\"error\",\"message\":\"The miner is already installing a firmware "
                       "update.\"}"
                     : "{\"status\":\"error\",\"message\":\"The running firmware is still being verified "
                       "after the previous update. Wait about a minute for it to be confirmed, then try "
                       "again.\"}");
        // The 409 status reaches the client reliably; the body often does not, because this
        // responds while the client is still uploading and only httpd_resp_send_err() gets
        // ESP-IDF's TCP_NODELAY flush treatment. The status code is therefore the contract for
        // scripted callers. A web page should rely on neither: it can block the upload up front
        // while status.system.ota_state is "pending_verify".
        return ESP_FAIL;
    }
    if (begin != PMOta::OtaBeginResult::OK)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
        return ESP_FAIL;
    }

    size_t total_received = 0U;

    while (total_received < content_len)
    {
        const size_t remaining = content_len - total_received;
        const size_t to_read =
            (remaining < kOtaChunkSize) ? remaining : kOtaChunkSize;
        // A peer that vanishes silently would otherwise stall here forever,
        // holding the only httpd task and an open OTA handle, which takes the
        // whole web UI down until a power cycle: kOtaMaxConsecutiveRecvTimeouts.
        const PMWebUI::BodyRecvResult chunk = PMWebUI::receiveSome(
            requestBody(req, kOtaMaxConsecutiveRecvTimeouts), s_ota_chunk_buffer, to_read);
        if (chunk.status == PMWebUI::BodyRecvStatus::TIMED_OUT)
        {
            ESP_LOGE(TAG, "OTA upload stalled after %lu bytes; aborting",
                     static_cast<unsigned long>(total_received));
            ota->abortUpload();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA upload stalled");
            return ESP_FAIL;
        }
        if (chunk.status != PMWebUI::BodyRecvStatus::OK)
        {
            ESP_LOGE(TAG, "OTA body read failed: %d", chunk.last_error);
            ota->abortUpload();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA upload interrupted");
            return ESP_FAIL;
        }

        // The header magic and the board lock are checked on the leading bytes
        // before the chunk that completes them is written; a refused image is
        // already aborted when this returns.
        const PMOta::OtaWriteResult write = ota->writeChunk(s_ota_chunk_buffer, chunk.received);
        if (write == PMOta::OtaWriteResult::BAD_IMAGE)
        {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid OTA image");
            return ESP_FAIL;
        }
        if (write == PMOta::OtaWriteResult::WRONG_BOARD)
        {
            char message[160] = {};
            ota->formatRejection(message, sizeof(message));
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, message);
            return ESP_FAIL;
        }
        if (write != PMOta::OtaWriteResult::OK)
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write failed");
            return ESP_FAIL;
        }

        total_received += chunk.received;

        // Over a fast link this loop never blocks: receive and flash-write kept
        // CPU 0 busy for the whole ~20 s upload, IDLE0 starved (task watchdog
        // every 5 s) and SiC450 telemetry timed out. vTaskDelay(1) was not
        // enough: it only sleeps to the next tick boundary, which right after
        // a flash write can be microseconds away. Two ticks guarantee one whole
        // tick per 2 KB chunk for lower-priority work.
        vTaskDelay(2);
    }

    const PMOta::OtaFinishResult finish = ota->finishUpload();
    if (finish == PMOta::OtaFinishResult::VALIDATION_FAILED)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA image validation failed");
        return ESP_FAIL;
    }
    if (finish != PMOta::OtaFinishResult::OK)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to set boot partition");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    if (factory_reset)
    {
        httpd_resp_sendstr(
            req, "{\"status\":\"ok\",\"message\":\"OTA update applied, resetting settings and "
                 "rebooting...\"}");
    }
    else
    {
        httpd_resp_sendstr(req,
                           "{\"status\":\"ok\",\"message\":\"OTA update applied, rebooting...\"}");
    }

    // After the response: quiesce, the optional settings wipe, then the restart.
    ota->rebootIntoUpdate(kApiRestartResponseGraceMs);
    return ESP_OK; // unreachable
}

// ============================================================================
// POST /api/ota/pull
// ============================================================================

/// Update now: the miner reads the release manifest itself and installs what it offers
/// (firmware_update_service.h); the client follows status.system.update, then the restart.
esp_err_t HttpServer::handlePostOtaPull(httpd_req_t *req)
{
    if (!PMGateway::FirmwareUpdateService::instance().requestInstall())
    {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "This board does not pull firmware updates");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"status\":\"accepted\"}");
}

// ============================================================================
// POST /api/ota/check
// ============================================================================

/// Check for updates: the miner reads the release manifest soon and never installs; the client
/// follows status.system.update until checking is false.
esp_err_t HttpServer::handlePostOtaCheck(httpd_req_t *req)
{
    PMGateway::FirmwareUpdateService &updates = PMGateway::FirmwareUpdateService::instance();
    if (!updates.isSupported())
    {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "This board does not pull firmware updates");
        return ESP_FAIL;
    }
    updates.requestCheck();
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"status\":\"accepted\"}");
}

// ============================================================================
// POST /api/reboot
// ============================================================================

esp_err_t HttpServer::handlePostReboot(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_reboot");
    ESP_LOGW(TAG, "Reboot requested via API");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"message\":\"Rebooting...\"}");

    restartAfterResponse("api reboot");
}

// ============================================================================
// Faults and remediation actions
// ============================================================================

/// Acknowledge and action requests are a few dozen bytes of JSON.
static constexpr size_t kMaxSmallPostBodyBytes = 256U;

/**
 * @brief Send a JSON error with an explicit status line
 *
 * httpd_resp_send_err() has no 409, and these endpoints want a JSON body the
 * web app can show as-is.
 */
static esp_err_t sendJsonError(httpd_req_t *req, const char *status_line, const char *message)
{
    char body[160] = {};
    (void)std::snprintf(body, sizeof(body), "{\"status\":\"error\",\"message\":\"%s\"}",
                        (message != nullptr) ? message : "Request failed");
    httpd_resp_set_status(req, status_line);
    httpd_resp_set_type(req, "application/json");
    (void)httpd_resp_sendstr(req, body);
    return ESP_FAIL;
}

/**
 * @brief Read and parse a small JSON object body
 *
 * Reuses the gateway POST buffer: httpd runs one handler at a time.
 */
static esp_err_t readSmallJsonBody(httpd_req_t *req, cJSON **out_root)
{
    *out_root = nullptr;
    if (req->content_len <= 0)
    {
        return sendJsonError(req, "400 Bad Request", "Empty body");
    }
    if (req->content_len > static_cast<int>(kMaxSmallPostBodyBytes))
    {
        return sendJsonError(req, "400 Bad Request", "Body too large");
    }

    char *buf = s_config_post_body;
    const size_t expected_len = static_cast<size_t>(req->content_len);
    const PMWebUI::BodyRecvResult body =
        PMWebUI::receiveExactly(requestBody(req, kBodyMaxConsecutiveRecvTimeouts), buf, expected_len);
    if (body.status == PMWebUI::BodyRecvStatus::TIMED_OUT)
    {
        return sendJsonError(req, "408 Request Timeout", "Body read timed out");
    }
    if (body.status != PMWebUI::BodyRecvStatus::OK)
    {
        return sendJsonError(req, "400 Bad Request", "Incomplete body");
    }
    buf[body.received] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return sendJsonError(req, "400 Bad Request", "Body must be a JSON object");
    }
    *out_root = root;
    return ESP_OK;
}

// GET /api/faults
esp_err_t HttpServer::handleGetFaults(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_get_faults");
    auto *gateway = getDeviceGateway();
    if (gateway == nullptr)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gateway unavailable");
        return ESP_FAIL;
    }

    char *json_str = nullptr;
    const esp_err_t err = gateway->buildFaultsJson(&json_str);
    return sendBuiltJson(req, err, json_str, "Failed to build faults JSON");
}

// POST /api/faults  {"acknowledge": "<code>" | "all"}
esp_err_t HttpServer::handlePostFaults(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_faults");
    cJSON *root = nullptr;
    if (readSmallJsonBody(req, &root) != ESP_OK)
    {
        return ESP_FAIL;
    }

    const cJSON *ack = cJSON_GetObjectItem(root, "acknowledge");
    if (!cJSON_IsString(ack) || (ack->valuestring == nullptr))
    {
        cJSON_Delete(root);
        return sendJsonError(req, "400 Bad Request", "Expected {\\\"acknowledge\\\": code}");
    }

    PMCore::FaultRegistry &faults = PMCore::FaultRegistry::instance();
    size_t acknowledged = 0U;
    if (std::strcmp(ack->valuestring, "all") == 0)
    {
        acknowledged = faults.acknowledgeAll();
    }
    else
    {
        PMCore::FaultCode code = PMCore::FaultCode::COUNT;
        if (!PMCore::faultCodeFromId(ack->valuestring, &code))
        {
            cJSON_Delete(root);
            return sendJsonError(req, "400 Bad Request", "Unknown fault code");
        }
        const esp_err_t ack_err = faults.acknowledge(code);
        if (ack_err == ESP_ERR_NOT_FOUND)
        {
            cJSON_Delete(root);
            return sendJsonError(req, "409 Conflict", "That fault is not outstanding");
        }
        if (ack_err == ESP_ERR_NOT_SUPPORTED)
        {
            cJSON_Delete(root);
            return sendJsonError(req, "409 Conflict", "That fault cannot be dismissed");
        }
        if (ack_err == ESP_ERR_INVALID_STATE)
        {
            cJSON_Delete(root);
            return sendJsonError(req, "409 Conflict",
                                 "That fault is still active; it can be dismissed once it clears");
        }
        acknowledged = (ack_err == ESP_OK) ? 1U : 0U;
    }
    cJSON_Delete(root);

    char response[64] = {};
    (void)std::snprintf(response, sizeof(response), "{\"status\":\"ok\",\"acknowledged\":%lu}",
                        static_cast<unsigned long>(acknowledged));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

// POST /api/debug/inject  {"fault": "<name>" | "clear", "duration_s": N}
// Registered only in test images (CONFIG_PM_DEBUG_FAULT_INJECTION).
esp_err_t HttpServer::handlePostDebugInject(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_inject");
    cJSON *root = nullptr;
    if (readSmallJsonBody(req, &root) != ESP_OK)
    {
        return ESP_FAIL;
    }

    const cJSON *fault = cJSON_GetObjectItem(root, "fault");
    const cJSON *duration = cJSON_GetObjectItem(root, "duration_s");
    if (!cJSON_IsString(fault) || (fault->valuestring == nullptr))
    {
        cJSON_Delete(root);
        return sendJsonError(req, "400 Bad Request", "Expected {\\\"fault\\\": name, \\\"duration_s\\\": N}");
    }

    char response[96] = {};
    if (std::strcmp(fault->valuestring, "vr_current_limit_ma") == 0)
    {
        // Not a fault: a real limit, so a real over-current trip can be provoked.
        const cJSON *value = cJSON_GetObjectItem(root, "value");
        if (!cJSON_IsNumber(value) || (value->valuedouble < 0.0) || (value->valuedouble > 60000.0))
        {
            cJSON_Delete(root);
            return sendJsonError(req, "400 Bad Request", "value: 0 (board) .. 60000 mA");
        }
        const uint32_t limit_ma = static_cast<uint32_t>(value->valuedouble);
        PMCore::requestInjectedCurrentLimit(limit_ma);
        cJSON_Delete(root);
        ESP_LOGW(TAG, "Current limit requested: %lu mA (0 = board)",
                 static_cast<unsigned long>(limit_ma));
        (void)std::snprintf(response, sizeof(response),
                            "{\"status\":\"ok\",\"vr_current_limit_ma\":%lu}",
                            static_cast<unsigned long>(limit_ma));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, response);
    }
    if (std::strcmp(fault->valuestring, "debug_panic") == 0)
    {
        // A genuine abnormal reset, for the boot-loop guard: answer first, then
        // abort() (counted as a panic by the boot record).
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        (void)httpd_resp_sendstr(req, "{\"status\":\"ok\",\"fault\":\"debug_panic\"}");
        ESP_LOGE(TAG, "debug_panic: aborting on purpose");
        vTaskDelay(pdMS_TO_TICKS(300));
        abort();
    }
    if (std::strcmp(fault->valuestring, "debug_factory_reset_failed") == 0)
    {
        // As if a factory reset could not erase the settings: the next boot raises
        // system_factory_reset_failed, whose remedy runs the factory reset again.
        cJSON_Delete(root);
        PMCore::bootRecordMarkFactoryResetFailed();
        httpd_resp_set_type(req, "application/json");
        (void)httpd_resp_sendstr(req,
                                 "{\"status\":\"ok\",\"fault\":\"debug_factory_reset_failed\"}");
        ESP_LOGW(TAG, "debug_factory_reset_failed: restarting with the flag set");
        restartAfterResponse("debug inject");
    }
    if (std::strcmp(fault->valuestring, "debug_boot_fail") == 0)
    {
        // Persisted: the *next* boot fails before the hash rail starts, which is
        // how safe mode is exercised. Safe mode keeps this endpoint, so it can be
        // turned off again over the network.
        const cJSON *value = cJSON_GetObjectItem(root, "value");
        // 1: fail before the hash rail starts (safe mode); 2: fail the rail's
        // start (degraded boot); anything else turns it off.
        const uint32_t enabled =
            (cJSON_IsNumber(value) && ((value->valuedouble == 1.0) || (value->valuedouble == 2.0)))
                ? static_cast<uint32_t>(value->valuedouble)
                : 0U;
        auto &cfg = PMCore::ConfigManager::instance();
        esp_err_t err = cfg.setUint32(PMCore::NVS_KEY_DEBUG_BOOT_FAIL, enabled);
        if (err == ESP_OK)
        {
            err = cfg.commit();
        }
        cJSON_Delete(root);
        if (err != ESP_OK)
        {
            return sendJsonError(req, "500 Internal Server Error", "NVS write failed");
        }
        ESP_LOGW(TAG, "Next boot will %s (debug_boot_fail)", (enabled != 0U) ? "FAIL" : "run normally");
        (void)std::snprintf(response, sizeof(response),
                            "{\"status\":\"ok\",\"debug_boot_fail\":%lu}",
                            static_cast<unsigned long>(enabled));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, response);
    }
    if (std::strcmp(fault->valuestring, "debug_peripheral_fail") == 0)
    {
        // Persisted bitmask: on the next boot each set bit makes that optional
        // type's init fail (1 display, 2 pixel_led, 4 physical_ui,
        // 8 pixel_led_ui, 16 telemetry). 0 turns it off.
        const cJSON *value = cJSON_GetObjectItem(root, "value");
        const uint32_t mask = (cJSON_IsNumber(value) && (value->valuedouble >= 0.0) &&
                               (value->valuedouble <= 31.0))
                                  ? static_cast<uint32_t>(value->valuedouble)
                                  : 0U;
        auto &cfg = PMCore::ConfigManager::instance();
        esp_err_t err = cfg.setUint32(PMCore::NVS_KEY_DEBUG_PERIPHERAL_FAIL, mask);
        if (err == ESP_OK)
        {
            err = cfg.commit();
        }
        cJSON_Delete(root);
        if (err != ESP_OK)
        {
            return sendJsonError(req, "500 Internal Server Error", "NVS write failed");
        }
        ESP_LOGW(TAG, "Next boot fails optional peripherals 0x%02lx (debug_peripheral_fail)",
                 static_cast<unsigned long>(mask));
        (void)std::snprintf(response, sizeof(response),
                            "{\"status\":\"ok\",\"debug_peripheral_fail\":%lu}",
                            static_cast<unsigned long>(mask));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, response);
    }
    if (std::strcmp(fault->valuestring, "clear") == 0)
    {
        PMCore::clearInjectedFaults();
        cJSON_Delete(root);
        ESP_LOGW(TAG, "Fault injection cleared");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"status\":\"ok\",\"fault\":\"clear\"}");
    }

    PMCore::InjectedFault which = PMCore::InjectedFault::COUNT;
    if (!PMCore::injectedFaultFromName(fault->valuestring, &which))
    {
        cJSON_Delete(root);
        return sendJsonError(req, "400 Bad Request", "Unknown fault name");
    }
    const double seconds = cJSON_IsNumber(duration) ? duration->valuedouble : 30.0;
    if ((seconds < 0.0) ||
        (seconds > (static_cast<double>(PMCore::kInjectedFaultMaxDurationMs) / 1000.0)))
    {
        cJSON_Delete(root);
        return sendJsonError(req, "400 Bad Request", "duration_s out of range");
    }
    const uint32_t duration_ms = static_cast<uint32_t>(seconds * 1000.0);
    PMCore::injectFault(which, duration_ms);
    ESP_LOGW(TAG, "Fault injected: %s for %lu ms", PMCore::injectedFaultName(which),
             static_cast<unsigned long>(duration_ms));
    (void)std::snprintf(response, sizeof(response),
                        "{\"status\":\"ok\",\"fault\":\"%s\",\"duration_ms\":%lu}",
                        PMCore::injectedFaultName(which), static_cast<unsigned long>(duration_ms));
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

// POST /api/actions  {"action": "<verb>", "confirm": true}
esp_err_t HttpServer::handlePostActions(httpd_req_t *req)
{
    StackWatermarkScope stack_scope("http_post_actions");
    cJSON *root = nullptr;
    if (readSmallJsonBody(req, &root) != ESP_OK)
    {
        return ESP_FAIL;
    }

    const cJSON *action_json = cJSON_GetObjectItem(root, "action");
    const bool confirmed = cJSON_IsTrue(cJSON_GetObjectItem(root, "confirm"));
    PMCore::FaultAction action = PMCore::FaultAction::NONE;
    const bool known = cJSON_IsString(action_json) && (action_json->valuestring != nullptr) &&
                       PMCore::faultActionFromId(action_json->valuestring, &action);
    cJSON_Delete(root);

    if (!known || PMCore::isFaultActionWebOnly(action))
    {
        return sendJsonError(req, "400 Bad Request", "Unknown action");
    }
    if (!PMCore::isFaultActionAvailable(action))
    {
        return sendJsonError(req, "404 Not Found", "That action is not available on this miner");
    }
    if ((action == PMCore::FaultAction::FACTORY_RESET) && !confirmed)
    {
        return sendJsonError(req, "400 Bad Request", "Factory reset needs \\\"confirm\\\": true");
    }

    ESP_LOGW(TAG, "Action requested via API: %s", PMCore::faultActionId(action));

    // Reboot and factory reset never return, so they answer first. Every other
    // handler is quick (it defers its own slow work) and its result is reported.
    const bool never_returns = (action == PMCore::FaultAction::REBOOT) ||
                               (action == PMCore::FaultAction::FACTORY_RESET);
    if (never_returns)
    {
        httpd_resp_set_type(req, "application/json");
        const esp_err_t send_err = httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
        (void)PMCore::runFaultAction(action);
        return send_err;
    }

    const esp_err_t action_err = PMCore::runFaultAction(action);
    if (action_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Action %s failed: %s", PMCore::faultActionId(action),
                 esp_err_to_name(action_err));
        char message[96] = {};
        (void)std::snprintf(message, sizeof(message), "Action failed (%s)",
                            esp_err_to_name(action_err));
        return sendJsonError(req, "409 Conflict", message);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
}

} // namespace PMWebUI

