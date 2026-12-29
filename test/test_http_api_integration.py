#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Integration checks for the HTTP API, OTA and the gateway JSON behind them."""

import pathlib
import re
import sys
import unittest

import yaml

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from pipeline_loader import load_build_pipeline  # noqa: E402
from source_text import (ROOT_DIR, extract_function_body, relative_path,  # noqa: E402
                         scrub_comments_and_literals)
from system_sources import DEVICE_GATEWAY_PARTS, HTTP_SERVER, SYSTEM_INIT, Source  # noqa: E402
from test_misra_compliance import source_files  # noqa: E402

OTA_IMAGE_IDENTITY_H = ROOT_DIR / "components" / "ota" / "ota_image_identity.h"
OTA_IMAGE_IDENTITY_CPP = ROOT_DIR / "components" / "ota" / "ota_image_identity.cpp"
OTA_MANAGER_CPP = ROOT_DIR / "components" / "ota" / "ota_manager.cpp"
TOP_LEVEL_CMAKE = ROOT_DIR / "CMakeLists.txt"
SDKCONFIG_DEFAULTS = ROOT_DIR / "sdkconfig.defaults"
TASK_MANAGER = ROOT_DIR / "main" / "task_manager.cpp"
PIPELINE = load_build_pipeline()
NVS_ERASE_PARTITION_CALL = re.compile(r"\bnvs_flash_erase_partition\s*\(")


def extract_route_table(http_server_source: str) -> str:
    """The body of HttpRouteTable: every route."""
    return extract_function_body(http_server_source, re.compile(r"struct HttpRouteTable\s*\{"))


def extract_route_rows(http_server_source: str):
    """(uri, method, handler, when) of every row of the route table, in order."""
    return re.findall(
        r'\{"(/[^"]*)",\s*(HTTP_\w+),\s*([\w:]+),\s*RouteWhen::(\w+)\}',
        extract_route_table(http_server_source),
    )


def extract_registered_routes(http_server_source: str):
    """Extract the URI strings of the route table."""
    return [row[0] for row in extract_route_rows(http_server_source)]


class HttpApiIntegrationTests(unittest.TestCase):
    http_server = Source(HTTP_SERVER)
    ota_image_identity_h = Source(OTA_IMAGE_IDENTITY_H)
    ota_image_identity = Source(OTA_IMAGE_IDENTITY_CPP)
    ota_manager = Source(OTA_MANAGER_CPP)
    device_gateway = Source(*DEVICE_GATEWAY_PARTS)
    top_level_cmake = Source(TOP_LEVEL_CMAKE)
    sdkconfig_defaults = Source(SDKCONFIG_DEFAULTS)
    system_init = Source(SYSTEM_INIT)
    task_manager = Source(TASK_MANAGER)

    def test_http_server_registers_expected_routes(self):
        routes = extract_registered_routes(self.http_server)
        # The dashboard pages have no routes of their own: the catch-all serves every SPA path
        # (isSpaPath is host-tested in the policy test).
        for page in ("/", "/settings", "/config", "/pool", "/logs", "/about"):
            self.assertNotIn(page, routes)
        self.assertNotIn("handleWebAppRoot", self.http_server)
        for route in (
            "/api/status",
            "/api/config",
            "/api/gateway",
            "/api/metrics",
            "/api/scoreboard",
            "/api/logs",
            "/api/wifi/scan",
            "/api/timezones",
            "/api/timezone/suggest",
            "/api/reboot",
            "/*",
        ):
            self.assertIn(route, routes)

        self.assertEqual(routes.count("/api/status"), 1)
        self.assertEqual(routes.count("/api/config"), 2)  # GET + POST
        self.assertEqual(routes.count("/api/gateway"), 2)  # GET + POST
        self.assertEqual(routes.count("/api/metrics"), 1)
        self.assertEqual(routes.count("/api/scoreboard"), 1)
        self.assertEqual(routes.count("/api/logs"), 1)
        self.assertEqual(routes.count("/api/wifi/scan"), 1)
        self.assertEqual(routes.count("/api/timezones"), 1)
        self.assertEqual(routes.count("/api/timezone/suggest"), 1)
        self.assertEqual(routes.count("/api/reboot"), 1)
        self.assertEqual(routes.count("/*"), 2)  # GET + HEAD

    def test_wifi_scan_endpoint_streams_visible_networks(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetWifiScan(httpd_req_t *req)",
        )
        # Answers from the background scan cache; never a blocking scan in httpd.
        self.assertIn("wifi->getScannedNetworks(", body)
        self.assertIn("wifi->requestNetworkScan()", body)
        self.assertNotIn("esp_wifi_scan_start", body)
        # The server's own query reader (percent-decoding, any query length).
        self.assertIn('readQueryParam(req->uri, "refresh", value, sizeof(value))', body)
        self.assertNotIn("httpd_query_key_value", self.http_server)
        self.assertNotIn("httpd_req_get_url_query_str", self.http_server)
        self.assertIn('\\"scanning\\":%s,\\"age_s\\"', body)
        self.assertIn('\\"networks\\":[', body)
        self.assertIn("sendJsonEscapedStringChunked(req, networks[i].ssid)", body)
        self.assertIn("wifiAuthModeToString", body)
        self.assertIn('"/api/wifi/scan"', self.http_server)

    def test_metrics_are_sampled_in_background_not_per_request(self):
        # History must exist even while no browser polls /api/metrics.
        builder = self.device_gateway.split("esp_err_t DeviceGateway::buildMetricsJson(", 1)[1]
        builder = builder.split("esp_err_t DeviceGateway::copyHashrateHistory(", 1)[0]
        self.assertNotIn("collectMetricsSample(", builder)
        sampler_json = extract_function_body(self.device_gateway,
                                             "esp_err_t GatewayMetricsSampler::buildMetricsJson(")
        self.assertNotIn("collectMetricsSample(", sampler_json)
        self.assertIn("history_.buildMetricsJsonLocked(out_json)", sampler_json)
        self.assertIn('xTaskCreateStatic(metricsSamplerTask, "metrics_hist"', self.device_gateway)
        # PSRAM stack and history; only the TCB and mutex are internal (static members of the
        # sampler and its history).
        flat = re.sub(r"\s+", " ", self.device_gateway)
        self.assertIn("EXT_RAM_BSS_ATTR StackType_t GatewayMetricsSampler::metrics_task_stack_[", flat)
        self.assertIn("EXT_RAM_BSS_ATTR HashrateHistory GatewayMetricsHistory::hashrate_history_ = {};",
                      flat)
        self.assertIn("EXT_RAM_BSS_ATTR MetricsSample GatewayMetricsHistory::metrics_ring_[", flat)

    def test_headline_hashrate_is_sampler_trailing_mean(self):
        # One A3197 hash-counting window carries ~4.4 % counting noise; people read the 30 s mean.
        self.assertIn('cJSON_AddNumberToObject(mining, "hashrate_avg_hs",', self.device_gateway)
        self.assertRegex(self.device_gateway,
                         r'cJSON_AddNumberToObject\(\s*mining, "hashrate_avg_window_s",')
        self.assertIn("const uint64_t total_hashrate_hs = metrics.averagedHashrateHs(coordinator);",
                      self.device_gateway)
        # Computed once per sampler tick, never per display tick.
        self.assertIn("PMGateway::trailingAveragerAdd(&hashrate_averager_,", self.device_gateway)
        self.assertIn("EXT_RAM_BSS_ATTR TrailingAverager GatewayMetricsHistory::hashrate_averager_",
                      self.device_gateway)

    def test_chip_power_is_sampler_trailing_mean(self):
        # Raw VR power on every UI tick made power and J/TH jump beside a steady hashrate.
        self.assertIn("EXT_RAM_BSS_ATTR TrailingAverager GatewayMetricsHistory::power_averager_",
                      self.device_gateway)
        self.assertIn("&power_averager_, sample.timestamp_s,", self.device_gateway)

    def test_metrics_history_endpoint_streams_without_heap(self):
        self.assertIn(("/api/metrics/history", "HTTP_GET", "HttpServer::handleGetMetricsHistory", "ALWAYS"),
                      extract_route_rows(self.http_server))
        handler = self.http_server.split("esp_err_t HttpServer::handleGetMetricsHistory(", 1)[1]
        handler = handler.split("// GET /api/logs", 1)[0]
        self.assertNotIn("cJSON", handler)
        self.assertNotIn("malloc", handler)
        self.assertIn("copyHashrateHistory(", handler)
        self.assertIn("EXT_RAM_BSS_ATTR static PMGateway::HashrateHistoryPoint", self.http_server)

    def test_scoreboard_endpoint_serves_top_shares_without_heap(self):
        self.assertIn(("/api/scoreboard", "HTTP_GET", "HttpServer::handleGetScoreboard", "ALWAYS"),
                      extract_route_rows(self.http_server))
        handler = self.http_server.split("esp_err_t HttpServer::handleGetScoreboard(", 1)[1]
        handler = handler.split("// GET /api/logs", 1)[0]
        self.assertNotIn("cJSON", handler)
        self.assertNotIn("malloc", handler)
        self.assertIn("copyTopShares(", handler)
        # Integer literal, not a JSON double, so difficulties above 2^53 stay exact.
        self.assertIn('\\"difficulty\\":%llu', handler)
        self.assertIn('\\"ntime\\":%lu', handler)

    def test_page_handler_gets_the_path_without_the_query_string(self):
        # One path copy for the server and the route rules, host-tested in
        # test_setup_page_routes.cpp.
        body = extract_function_body(self.http_server, "static esp_err_t handleWebRoute")
        self.assertLess(body.index("PMWebUI::copyUriPath(req->uri, path, sizeof(path));"),
                        body.index("sendPage(req, path)"))
        self.assertNotIn("copyUriWithoutQuery", self.http_server)

    def test_status_and_config_endpoints_delegate_to_gateway_sections(self):
        status_body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetStatus(httpd_req_t *req)",
        )
        cfg_body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetConfig(httpd_req_t *req)",
        )
        self.assertIn("sendGatewaySection(req, PMGateway::GatewaySection::STATUS)", status_body)
        self.assertIn("sendGatewaySection(req, PMGateway::GatewaySection::CONFIG)", cfg_body)
        # One section is built and printed once, not the whole payload built, printed, re-parsed and
        # printed again.
        send = extract_function_body(self.http_server, "static esp_err_t sendGatewaySection(")
        self.assertIn("gateway->buildSectionJson(section, &json_str)", send)
        self.assertIn('sendBuiltJson(req, err, json_str, "Gateway unavailable")', send)
        self.assertNotIn("cJSON_Parse", send)
        self.assertNotIn("loadGatewayRootJson", self.http_server)
        build = extract_function_body(self.device_gateway, "esp_err_t DeviceGateway::buildSectionJson(")
        status = build[build.index("if (section == GatewaySection::STATUS)"):]
        self.assertIn("status_json_.populateStatusJson(root);", status[:status.index("else")])
        self.assertIn("config_json_.populateConfigJson(root, PMCore::ConfigManager::instance());",
                      status[status.index("else"):])
        self.assertIn("cJSON_PrintUnformatted(root)", build)
        unified = extract_function_body(self.device_gateway, "esp_err_t DeviceGateway::buildUnifiedJson(")
        self.assertIn('status_json_.populateStatusJson(status_json);', unified)
        self.assertIn('config_json_.populateConfigJson(config_json, cfg);', unified)

    def test_get_gateway_uses_unified_gateway_json(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetGateway(httpd_req_t *req)",
        )
        self.assertIn("buildUnifiedJson(&json_str)", body)
        self.assertIn('sendBuiltJson(req, err, json_str, "Failed to build gateway JSON")', body)

    def test_metrics_endpoint_uses_gateway_metrics_builder(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetMetrics(httpd_req_t *req)",
        )
        self.assertIn("getDeviceGateway()", body)
        self.assertIn("buildMetricsJson(&json_str)", body)
        self.assertIn('sendBuiltJson(req, err, json_str, "Failed to build metrics JSON")', body)

    def test_logs_endpoint_reads_recent_entries_from_log_mirror(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetLogs(httpd_req_t *req)",
        )
        # The mirror is bound by the composition root, not looked up per request.
        self.assertIn("PMLogging::TcpLogMirror *log_mirror = s_deps.log_mirror;", body)
        self.assertNotIn("getComponent", body)
        bind = extract_function_body(
            self.http_server, "void HttpServer::bindLogMirror(PMLogging::TcpLogMirror *log_mirror)")
        self.assertIn("s_deps.log_mirror = log_mirror;", bind)
        telemetry = extract_function_body(self.system_init, "static esp_err_t createTelemetry()")
        self.assertLess(telemetry.index('registerComponent("telemetry", &log_mirror)'),
                        telemetry.index("PMWebUI::HttpServer::bindLogMirror(&log_mirror);"))
        self.assertIn("getRecentLogs(g_logs_json_entries, kGatewayLogsMaxEntries, &entry_count)", body)
        self.assertIn('"{\\"schema_version\\":1,\\"available\\":%s,\\"count\\":%lu,\\"logs\\":["', body)
        self.assertIn("sendJsonEscapedStringChunked(req, g_logs_json_entries[i].message)", body)

    def test_post_config_aliases_to_unified_gateway_post(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostConfig(httpd_req_t *req)",
        )
        self.assertIn("return handlePostGateway(req);", body)

    def test_post_gateway_reads_complete_http_body(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostGateway(httpd_req_t *req)",
        )
        self.assertIn("kMaxConfigPostBodyBytes", self.http_server)
        self.assertIn("receiveGatewayBody(req, buf, static_cast<size_t>(req->content_len))", body)
        # The loop is request_body_reader's receiveExactly (host-tested).
        read = extract_function_body(self.http_server, "static __attribute__((noinline)) esp_err_t receiveGatewayBody(")
        self.assertIn("PMWebUI::receiveExactly(requestBody(req, kBodyMaxConsecutiveRecvTimeouts), buf, expected_len)",
                      read)
        self.assertIn('"Incomplete body"', read)
        self.assertIn("buf[body.received] = '\\0';", read)

    def test_post_gateway_applies_unified_json_and_post_actions(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostGateway(httpd_req_t *req)",
        )
        self.assertIn("gateway->applyUnifiedJson(buf, &apply_result)", body)
        self.assertIn("gateway->runPostResponseActions(apply_result)", body)
        self.assertIn('httpd_resp_set_type(req, "application/json")', body)
        # A runtime failure (500) still runs the follow-ups of the sections it applied;
        # a 400 applied nothing and runs none.
        error_branch = body[body.find("if (apply_err != ESP_OK)"):body.find("return apply_err;")]
        self.assertIn("if (!apply_result.bad_request)", error_branch)
        self.assertIn("runPostResponseActions(apply_result)", error_branch)

    def test_http_server_decodes_percent_encoded_query_params(self):
        self.assertIn("decodePercentEncoded", self.http_server)
        read_body = extract_function_body(self.http_server, "bool readQueryParam(")
        self.assertIn("decodePercentEncoded(raw, out, out_size)", read_body)
        timezones_body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetTimezones",
        )
        self.assertIn('readQueryParam(req->uri, "q", query, sizeof(query))', timezones_body)

    def test_http_server_has_no_captive_portal(self):
        # No captive portal: no OS probe handlers, no host-based redirect, no DNS server.
        config_body = extract_function_body(self.http_server, "static httpd_config_t makeHttpdConfig(")
        self.assertIn("config.uri_match_fn = uri_match_wildcard_strip_query", config_body)
        for gone in ("registerCaptiveProbes", "handleCaptiveProbe", "captiveProbePath",
                     "answerProvisioningRedirect", "getRequestHost", "/api/capport"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, self.http_server)
        self.assertFalse((ROOT_DIR / "components" / "http_api" / "captive_portal_policy.cpp").exists())
        table = extract_route_table(self.http_server)
        catch_all = table[table.index("kCatchAll[]"):]
        for route in (
            '{"/*", HTTP_GET, handleWebRoute, RouteWhen::ALWAYS}',
            '{"/*", HTTP_HEAD, handleWebRoute, RouteWhen::ALWAYS}',
        ):
            self.assertIn(route, catch_all)
        # The catch-all is registered last: httpd takes the first match.
        start_body = extract_function_body(self.http_server, "esp_err_t HttpServer::start()")
        routes = start_body.index("registerRequiredRoutes(server_, HttpRouteTable::kRoutes,")
        catch_reg = start_body.index("registerRequiredRoutes(server_, HttpRouteTable::kCatchAll,")
        self.assertLess(routes, catch_reg)

    def test_fault_and_action_endpoints_are_registered(self):
        start_body = extract_function_body(self.http_server, "esp_err_t HttpServer::start()")
        rows = extract_route_rows(self.http_server)
        for row in (
            ("/api/faults", "HTTP_GET", "HttpServer::handleGetFaults", "ALWAYS"),
            ("/api/faults", "HTTP_POST", "HttpServer::handlePostFaults", "ALWAYS"),
            ("/api/actions", "HTTP_POST", "HttpServer::handlePostActions", "ALWAYS"),
        ):
            self.assertIn(row, rows)
        # The web API owns the Reboot remedy.
        self.assertIn("registerFaultActionHandler(PMCore::FaultAction::REBOOT", start_body)

    def test_web_api_restarts_through_one_sequence(self):
        # /api/reboot, the Reboot remedy and the inject test's restart share one quiesce +
        # esp_restart pair.
        restart = extract_function_body(self.http_server, "[[noreturn]] static void restartAfterResponse(")
        self.assertLess(restart.index("PMCore::runCoordinatedQuiesce(reason, kApiRestartResponseGraceMs);"),
                        restart.index("esp_restart();"))
        code = scrub_comments_and_literals(self.http_server)
        self.assertEqual(code.count("esp_restart("), 1)
        self.assertEqual(code.count("runCoordinatedQuiesce("), 1)
        reboot = extract_function_body(self.http_server, "esp_err_t HttpServer::handlePostReboot(")
        self.assertLess(reboot.index("httpd_resp_sendstr("), reboot.index('restartAfterResponse("api reboot");'))
        self.assertIn('restartAfterResponse("api action reboot");',
                      extract_function_body(self.http_server, "static esp_err_t rebootActionHandler("))
        inject = extract_function_body(self.http_server, "esp_err_t HttpServer::handlePostDebugInject(")
        flagged = inject[inject.index('"debug_factory_reset_failed") == 0'):]
        self.assertLess(flagged.index("httpd_resp_sendstr("), flagged.index('restartAfterResponse("debug inject");'))

    def test_actions_answer_before_never_returning_and_require_confirmation(self):
        handler = extract_function_body(self.http_server, "esp_err_t HttpServer::handlePostActions(")
        self.assertIn("isFaultActionAvailable(action)", handler)
        self.assertIn("FaultAction::FACTORY_RESET) && !confirmed", handler)
        # Reboot and factory reset must send the response before they run.
        never_returns = handler.split("if (never_returns)", 1)[1]
        self.assertLess(never_returns.index("httpd_resp_sendstr"), never_returns.index("runFaultAction"))

    def test_http_server_uri_handler_budget(self):
        source = self.http_server

        def slot_count(name: str) -> int:
            match = re.search(rf"static constexpr uint16_t {name} = (\d+)U;", source)
            self.assertIsNotNone(match, msg=f"missing constant {name}")
            return int(match.group(1))

        # The slot counts are derived from the route table.
        for name, expr in (
            ("kHttpUriHandlerSlotsRoutes", "countRoutes(HttpRouteTable::kRoutes, RouteWhen::ALWAYS)"),
            ("kHttpUriHandlerSlotsOta", "countRoutes(HttpRouteTable::kRoutes, RouteWhen::OTA_ENABLED)"),
            ("kHttpUriHandlerSlotsDebug",
             "kDebugFaultInjection ? countRoutes(HttpRouteTable::kRoutes, RouteWhen::DEBUG_INJECT) : 0U"),
            ("kHttpUriHandlerSlotsCatchAll", "countRoutes(HttpRouteTable::kCatchAll, RouteWhen::ALWAYS)"),
        ):
            self.assertRegex(source, rf"static constexpr uint16_t {name} =\s*{re.escape(expr)};")
        rows = extract_route_rows(source)
        registered = len(rows)
        handler_max = slot_count("kHttpUriHandlerMax")

        self.assertGreaterEqual(handler_max, 64)
        self.assertLess(registered, handler_max)
        self.assertIn(
            "static_assert(kHttpUriHandlerSlotsRegistered < kHttpUriHandlerMax",
            source,
        )
        self.assertIn("uri_match_wildcard_strip_query", source)
        self.assertNotIn("kHttpUriHandlerSlotsCaptiveProbe", source)

    def test_http_server_core_routes_are_required(self):
        # Every table route is registered through registerRequiredRoutes(), which stops
        # the server on the first failure; start() then reports it.
        register = extract_function_body(self.http_server, "static esp_err_t registerRequiredRoutes(")
        self.assertIn("registerUriHandler(server, &uri_desc, label, true)", register)
        self.assertIn("return err;", register)
        start_body = extract_function_body(self.http_server, "esp_err_t HttpServer::start()")
        failed = start_body[start_body.index("if (err != ESP_OK)\n    {\n        // registerUriHandler"):]
        self.assertIn("server_ = nullptr;", failed)
        self.assertIn("return err;", failed)
        rows = {(uri, method): when for uri, method, _, when in extract_route_rows(self.http_server)}
        for uri, method in (
            ("/api/status", "HTTP_GET"),
            ("/api/config", "HTTP_GET"), ("/api/config", "HTTP_POST"),
            ("/api/gateway", "HTTP_GET"), ("/api/gateway", "HTTP_POST"),
            ("/api/metrics", "HTTP_GET"),
            ("/api/logs", "HTTP_GET"),
            ("/api/wifi/scan", "HTTP_GET"),
            ("/api/timezones", "HTTP_GET"),
            ("/api/timezone/suggest", "HTTP_GET"),
            ("/api/reboot", "HTTP_POST"),
            ("/*", "HTTP_GET"), ("/*", "HTTP_HEAD"),
        ):
            self.assertEqual(rows.get((uri, method)), "ALWAYS", f"{uri} {method}")
        self.assertEqual(rows.get(("/api/ota", "HTTP_POST")), "OTA_ENABLED")
        self.assertEqual(rows.get(("/api/ota/pull", "HTTP_POST")), "OTA_ENABLED")
        self.assertEqual(rows.get(("/api/ota/check", "HTTP_POST")), "OTA_ENABLED")
        enabled = extract_function_body(self.http_server, "static bool routeEnabled(")
        self.assertIn("case RouteWhen::OTA_ENABLED:\n        return isOtaEnabled();", enabled)

    def test_gateway_post_requires_complete_body_before_apply(self):
        body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostGateway(httpd_req_t *req)",
        )
        apply_index = body.find("gateway->applyUnifiedJson")
        read_index = body.find("if (receiveGatewayBody(req, buf, ")
        self.assertGreaterEqual(apply_index, 0)
        self.assertGreaterEqual(read_index, 0)
        self.assertLess(read_index, apply_index)
        self.assertIn("return ESP_FAIL;", body[read_index:apply_index])
        # The read is bounded. It retried socket timeouts forever, so a client that went quiet
        # mid-body held the single httpd task.
        read = extract_function_body(self.http_server, "static __attribute__((noinline)) esp_err_t receiveGatewayBody(")
        self.assertNotIn("httpd_req_recv", body + read)
        self.assertNotIn("continue;", body + read)
        self.assertIn("if (body.status != PMWebUI::BodyRecvStatus::OK)", read)
        self.assertIn('"Incomplete body"', read)
        timed_out = read.index("if (body.status == PMWebUI::BodyRecvStatus::TIMED_OUT)")
        self.assertIn('httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Body read timed out");',
                      read[timed_out:])
        self.assertRegex(self.http_server, r"static constexpr uint32_t kBodyMaxConsecutiveRecvTimeouts = [1-9]U;")
        small = extract_function_body(self.http_server, "static esp_err_t readSmallJsonBody(")
        self.assertIn("receiveExactly(requestBody(req, kBodyMaxConsecutiveRecvTimeouts)", small)
        source = extract_function_body(self.http_server, "PMWebUI::BodyRecvSource PMWebUI::requestBody(")
        self.assertIn("return {httpdRecv, req, HTTPD_SOCK_ERR_TIMEOUT, max_timeouts};", source)
        # httpd_req_recv is called in one place only: the reader's source.
        self.assertEqual(scrub_comments_and_literals(self.http_server).count("httpd_req_recv("), 1)

    def test_provisioning_detection_is_a_flag_not_a_gateway_build(self):
        # It runs on every page request: a flag read, never a gateway JSON build.
        body = extract_function_body(self.http_server, "static bool isProvisioningAPActive()")
        self.assertIn("wifi->isProvisioningAPActive()", body)
        self.assertNotIn("cJSON", body)
        self.assertNotIn("loadGatewayRootJson", body)

    def test_web_root_redirects_to_settings_when_provisioning_ap_active(self):
        # The catch-all serves the pages (/, /config, ...).
        body = extract_function_body(
            self.http_server,
            "static esp_err_t handleWebRoute(httpd_req_t *req)",
        )
        redirect = body.index("if (setup_hotspot && PMWebUI::redirectsToSetupPage(req->uri))")
        page = body.index("sendPage(req, path)")
        spa = body.index("if (PMWebUI::isSpaPath(req->uri))")
        other = body.index("if (setup_hotspot)\n")
        not_found = body.index("HTTPD_404_NOT_FOUND")
        self.assertEqual(sorted([redirect, page, spa, other, not_found]),
                         [redirect, page, spa, other, not_found])

    def ota_handler_body(self):
        return extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostOta(httpd_req_t *req)",
        )

    def ota_manager_body(self, signature):
        return extract_function_body(self.ota_manager, signature)

    def test_ota_endpoint_uses_esp_idf_ota_api(self):
        # The image is OtaManager's; the handler only moves bytes.
        begin = self.ota_manager_body("OtaBeginResult OtaManager::openUpdateSlot(")
        self.assertIn("esp_ota_get_next_update_partition", begin)
        self.assertIn("esp_ota_begin", begin)
        self.assertIn("esp_ota_write", self.ota_manager_body("OtaWriteResult OtaManager::writeChunk("))
        finish = self.ota_manager_body("OtaFinishResult OtaManager::finishUpload(")
        self.assertIn("esp_ota_end", finish)
        self.assertIn("esp_ota_set_boot_partition", finish)
        self.assertLess(finish.index("esp_ota_end"), finish.index("esp_ota_set_boot_partition"))
        self.assertIn("esp_ota_abort", self.ota_manager_body("void OtaManager::abortUpload("))
        # The header magic check, pinned to ESP-IDF's constant.
        feed = extract_function_body(self.ota_image_identity,
                                     "OtaPrefixVerdict OtaImagePrefixGate::feed(")
        self.assertIn("kEspImageHeaderMagic", feed)
        self.assertIn("kEspImageHeaderMagic == ESP_IMAGE_HEADER_MAGIC", self.ota_manager)

        body = self.ota_handler_body()
        self.assertIn("PMOta::OtaManager *ota = getOtaManager();", body)
        self.assertLess(body.index("ota->beginUpload("), body.index("ota->writeChunk("))
        self.assertLess(body.index("ota->writeChunk("), body.index("ota->finishUpload()"))
        # No OTA API in the transport.
        self.assertNotIn("esp_ota_", scrub_comments_and_literals(self.http_server))
        self.assertNotIn("esp_image_header_t", self.http_server)

    def test_ota_endpoint_enforces_board_identity(self):
        """A wrong-board image must be refused before anything is committed."""
        feed = extract_function_body(self.ota_image_identity,
                                     "OtaPrefixVerdict OtaImagePrefixGate::feed(")
        self.assertIn("checkOtaImageBoardIdentity", feed)
        self.assertIn("OtaImageIdentity::MATCH", feed)
        self.assertIn("received_ == sizeof(prefix_)", feed)
        self.assertIn("uint8_t prefix_[kOtaImagePrefixBytes]", self.ota_image_identity_h)
        # The header is checked before the identity.
        self.assertLess(feed.index("kEspImageHeaderMagic"), feed.index("checkOtaImageBoardIdentity"))

        # The board's own token, read for every upload.
        begin = self.ota_manager_body("OtaBeginResult OtaManager::openUpdateSlot(")
        self.assertIn("getBoardInfo()", begin)
        self.assertIn("->ota_id", begin)
        self.assertIn("gate_.reset(", begin)

        # A refused chunk is aborted, never written.
        write = self.ota_manager_body("OtaWriteResult OtaManager::writeChunk(")
        feed_index = write.index("gate_.feed(")
        write_index = write.index("esp_ota_write(")
        self.assertLess(feed_index, write_index)
        self.assertGreaterEqual(write[feed_index:write_index].count("abortUpload();"), 2)
        self.assertIn("OtaPrefixVerdict::IDENTITY_REJECTED", write[feed_index:write_index])

        # The handler refuses a body too short to carry the descriptor, answers a
        # refusal with 400 and never reaches the boot switch after one.
        body = self.ota_handler_body()
        self.assertIn("content_len < PMOta::kOtaImagePrefixBytes", body)
        wrong_board = body.index("PMOta::OtaWriteResult::WRONG_BOARD")
        self.assertIn("ota->formatRejection(message, sizeof(message));",
                      body[wrong_board:body.index("return ESP_FAIL;", wrong_board)])
        self.assertLess(wrong_board, body.index("ota->finishUpload()"))

        # There is no override: the escape hatch for a mislabelled image is USB.
        for code in (body, self.ota_manager, self.ota_image_identity, self.ota_image_identity_h):
            self.assertNotRegex(scrub_comments_and_literals(code).lower(), r"\bforce")

    def test_ota_image_identity_pins_esp_idf_layout(self):
        header = self.ota_image_identity_h
        self.assertIn("kEspAppDescMagicWord = 0xABCD5432", header)
        self.assertIn("kEspImageHeaderBytes = 24", header)
        self.assertIn("kEspImageSegmentHeaderBytes = 8", header)
        self.assertIn("kEspAppDescBytes = 256", header)
        self.assertIn("kEspAppDescVersionOffset = 16", header)
        self.assertIn("kEspAppDescVersionBytes = 32", header)
        self.assertIn("kEspImageHeaderMagicOffset = 0", header)
        self.assertIn("kEspImageHeaderMagic = 0xE9", header)

        # The byte offsets above must be static_assert-ed against the real structs.
        self.assertIn("sizeof(esp_app_desc_t)", self.ota_manager)
        self.assertIn("offsetof(esp_app_desc_t, version)", self.ota_manager)
        self.assertIn("ESP_APP_DESC_MAGIC_WORD", self.ota_manager)
        self.assertIn("offsetof(esp_image_header_t, magic)", self.ota_manager)
        self.assertIn("ESP_IMAGE_HEADER_MAGIC", self.ota_manager)

    def test_ota_endpoint_bounds_recv_stalls(self):
        """A vanished client must not hold the single httpd task forever."""
        body = self.ota_handler_body()
        self.assertRegex(body, r"PMWebUI::receiveSome\(\s*requestBody\(req, kOtaMaxConsecutiveRecvTimeouts\)")
        self.assertIn("static constexpr uint32_t kOtaMaxConsecutiveRecvTimeouts = 12U;", self.http_server)
        # A stalled or broken upload releases the OTA handle.
        stall = body.index('"OTA upload stalled"')
        self.assertIn("ota->abortUpload();", body[body.rindex("{", 0, stall):stall])
        interrupted = body.index('"OTA upload interrupted"')
        self.assertIn("ota->abortUpload();", body[stall:interrupted])

        config_body = extract_function_body(self.http_server, "static httpd_config_t makeHttpdConfig(")
        self.assertIn("config.keep_alive_enable = true;", config_body)
        self.assertIn("config.lru_purge_enable = true;", config_body)
        self.assertIn("httpd_sess_update_lru_counter", body)

    def test_no_firmware_source_calls_nvs_flash_erase_partition(self):
        """AGENTS.md: NVS wipes use ConfigManager::eraseAll(), never nvs_flash_erase_partition.

        It discards the phy namespace (RF calibration). Checked on comment- and
        literal-scrubbed source, so prose explaining the rule does not match.
        """
        offenders = []
        for path in source_files():
            code = scrub_comments_and_literals(path.read_text(encoding="utf-8", errors="replace"))
            if NVS_ERASE_PARTITION_CALL.search(code):
                offenders.append(relative_path(path))
        self.assertEqual(offenders, [])

    def test_ota_endpoint_sequences_optional_factory_reset(self):
        """Erase NVS only after the image is committed and the response is sent."""
        body = self.ota_handler_body()
        self.assertIn('readQueryParam(req->uri, "factory_reset"', body)
        self.assertIn("ota->beginUpload(content_len, factory_reset)", body)

        # The erase must stay namespace-scoped: the pm_miner namespace holds user settings, while
        # the rest of the partition is ESP-IDF's (notably "phy", this unit's cached RF calibration,
        # which is hardware characterisation rather than configuration). One wipe routine with
        # FactoryReset::execute(): retried, failure recorded, no reseed by the old image.
        # test_no_firmware_source_calls_nvs_flash_erase_partition covers every file.
        reboot = self.ota_manager_body("void OtaManager::rebootIntoUpdate(")
        self.assertIn(
            "PMCore::FactoryReset::eraseSettings(PMCore::ConfigManager::instance(), false)", reboot)
        self.assertIn("if (reset_settings_)", reboot)
        self.assertNotIn(".eraseAll()", reboot)
        # Keep the reason next to the code so it cannot be quietly dropped.
        self.assertIn("phy", reboot)
        self.assertIn("reset_settings_ = reset_settings;",
                      self.ota_manager_body("OtaBeginResult OtaManager::openUpdateSlot("))

        # Handler: the boot switch, then the response, then the reboot.
        finish_index = body.index("ota->finishUpload()")
        # Anchored after the boot switch: earlier httpd_resp_sendstr calls belong
        # to error paths (e.g. the pending-verify 409), not the success path.
        respond_index = body.index("httpd_resp_sendstr", finish_index)
        reboot_index = body.index("ota->rebootIntoUpdate(kApiRestartResponseGraceMs);")
        self.assertLess(finish_index, respond_index)
        self.assertLess(respond_index, reboot_index)

        # Manager: quiesce, then the wipe, then the restart.
        quiesce_index = reboot.index('PMCore::runCoordinatedQuiesce("ota"')
        erase_index = reboot.index("FactoryReset::eraseSettings(")
        restart_index = reboot.rindex("esp_restart()")
        # Quiescing first means stop()-path NVS commits land and are then wiped.
        self.assertLess(quiesce_index, erase_index)
        self.assertLess(erase_index, restart_index)

    def test_project_version_embeds_board_identity_before_idf_project(self):
        cmake = self.top_level_cmake
        self.assertIn('include("${GENERATED_DIR}/board_identity.cmake")', cmake)
        # The image tag ("qc-" for a production-test image) sits after the separator.
        self.assertIn('set(PROJECT_VER "${PM_BOARD_OTA_ID}@${PM_IMAGE_TAG}${PM_GIT_DESCRIBE}${PM_VERSION_SUFFIX}")', cmake)

        # PROJECT_VER must be set before ESP-IDF derives its own version.
        version_index = cmake.index('set(PROJECT_VER "${PM_BOARD_OTA_ID}')
        include_index = cmake.index("include($ENV{IDF_PATH}/tools/cmake/project.cmake)")
        self.assertLess(version_index, include_index)

        # The board token must precede the separator so that ESP-IDF's silent
        # 31-character truncation can only ever damage the git description.
        version_line = cmake[version_index:cmake.index("\n", version_index)]
        self.assertLess(
            version_line.index("PM_BOARD_OTA_ID"),
            version_line.index("@"),
        )

        # Over-long tokens must fail loudly rather than be silently truncated.
        length_index = cmake.index("string(LENGTH \"${PM_BOARD_OTA_ID}\" PM_BOARD_OTA_ID_LENGTH)")
        self.assertLess(length_index, version_index)
        self.assertIn("FATAL_ERROR", cmake[length_index:version_index])

        # project(pm-miner) must stay put: renaming it changes PROJECT_BIN and
        # breaks the hardcoded pm-miner.bin path in the merge step.
        self.assertIn("project(pm-miner)", cmake)

    def test_rollback_protection_is_enabled_and_confirmed_off_the_network(self):
        self.assertIn("CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y", self.sdkconfig_defaults)
        # Anti-rollback burns eFuses and needs a secure_version scheme.
        self.assertNotIn("CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y", self.sdkconfig_defaults)

        # A build-directory sdkconfig overrides sdkconfig.defaults, so a stale build tree must fail
        # the build rather than silently ship without it. The guard lives with the rollback code it
        # protects.
        self.assertIn("#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)", self.ota_manager)
        guard = self.ota_manager.index("#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)")
        self.assertIn("#error", self.ota_manager[guard:self.ota_manager.index("#endif", guard)])

        # The per-board defaults are generated here rather than read from the gitignored
        # components/core/generated/, which is absent on a fresh clone.
        board_files = sorted(PIPELINE.board_files().values())
        self.assertTrue(board_files)
        for board_file in board_files:
            with self.subTest(board=board_file.stem):
                board_config = yaml.safe_load(board_file.read_text(encoding="utf-8"))
                generated = PIPELINE.generate_board_sdkconfig_defaults(board_config)
                self.assertNotIn("CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=n", generated)
                self.assertNotIn(
                    "# CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is not set", generated
                )

        # Confirmation must be gated on PENDING_VERIFY, or otadata is rewritten
        # on every boot.
        body = extract_function_body(self.ota_manager, "void OtaManager::markImageValidIfPending()")
        self.assertIn("esp_ota_get_state_partition", body)
        self.assertIn("ESP_OTA_IMG_PENDING_VERIFY", body)
        self.assertIn("esp_ota_mark_app_valid_cancel_rollback", body)
        self.assertLess(body.index("ESP_OTA_IMG_PENDING_VERIFY"),
                        body.index("esp_ota_mark_app_valid_cancel_rollback"))

        # Confirmation must NOT depend on network state: a headless board or a
        # missing AP would then revert on the next ordinary power cycle. The OTA
        # component cannot even see the network.
        for token in ("wifi", "WiFi", "isConnected", "connectivity"):
            self.assertNotIn(token, body)
        for line in self.ota_manager.splitlines():
            if line.startswith("#include"):
                self.assertNotIn("wifi", line.lower())
                self.assertNotIn("connectivity", line.lower())
        ota_cmake = (ROOT_DIR / "components" / "ota" / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertNotIn("wifi", ota_cmake)

        # The stats task asks after two clean cycles, through the bound manager
        # (serviceBootHealth(), one step of the cycle).
        self.assertIn("serviceBootHealth(stats_cycles, &ota_image_confirmed);",
                      extract_function_body(self.task_manager,
                                            "void TaskManager::statsTask(void *arg)"))
        stats = extract_function_body(self.task_manager, "void serviceBootHealth(")
        confirm = stats.index("s_deps.ota->markImageValidIfPending();")
        self.assertIn("stats_cycles >= kOtaConfirmStatsCycles", stats[:confirm])
        for token in ("wifi", "WiFi", "isConnected"):
            self.assertNotIn(token, stats[stats.rindex("if (", 0, confirm):confirm])
        self.assertIn("task_deps.ota = &otaManager();", self.system_init)

    def test_boot_reseeds_shipped_nvs_defaults_when_empty(self):
        """An OTA factory reset relies on the next boot reseeding board defaults."""
        factory_reset = (ROOT_DIR / "components" / "core"
                         / "factory_reset.cpp").read_text(encoding="utf-8")
        body = extract_function_body(
            factory_reset,
            "void FactoryReset::reseedShippedNvsDefaultsIfEmpty(ConfigManager &cfg_mgr)",
        )
        self.assertIn("getUsedEntryCount", body)
        self.assertIn("applyShippedNvsDefaults", body)

        # Ordering within systemInit: reseed after NVS is open, before anything
        # reads persisted settings.
        init_index = self.system_init.index("err = cfg_mgr.initialize();")
        reseed_index = self.system_init.index(
            "PMCore::FactoryReset::reseedShippedNvsDefaultsIfEmpty(cfg_mgr);", init_index
        )
        load_index = self.system_init.index("DvfsController::loadPersistedAtBoot()", reseed_index)
        self.assertLess(init_index, reseed_index)
        self.assertLess(reseed_index, load_index)


if __name__ == "__main__":
    unittest.main()
