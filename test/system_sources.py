# SPDX-License-Identifier: GPL-3.0-only
"""The firmware sources the system suites read as text, and helpers to read them by."""

import functools
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from source_text import (ROOT_DIR, SOURCE_ROOTS, extract_function_body, inline_helper_calls,  # noqa: E402
                         relative_path)

MAIN_CMAKE = ROOT_DIR / "main" / "CMakeLists.txt"
BUTTON_ROUTER_CPP = ROOT_DIR / "components" / "ui_devices" / "input" / "button_input_router.cpp"
SYSTEM_INIT = ROOT_DIR / "main" / "system_init.cpp"
# The driver creation every composition root shares.
DRIVER_BRINGUP_CPP = ROOT_DIR / "components" / "boot" / "driver_bringup.cpp"
OPTIONAL_BRINGUP_CPP = ROOT_DIR / "components" / "boot" / "optional_bringup.cpp"


@functools.lru_cache(maxsize=1)
def driver_bringup_source() -> str:
    return DRIVER_BRINGUP_CPP.read_text(encoding="utf-8")
# systemInit() calls one helper per boot phase. The boot pins read boot_sequence(): systemInit()
# with each of these helpers' bodies put where it is called, so an order rule between two phases
# still holds and a phase that is not called fails.
SYSTEM_INIT_BOOT_PHASES = (
    "startBootPreamble",
    "initConfiguration",
    "bringUpHal",
    "bringUpPowerDomainsEarly",
    "createComponents",
    "bringUpUserInterface",
    "checkBootLoopGuard",
    "bringUpAuxRails",
    "bringUpHashEngines",
    "reportBootPowerDomainFailure",
    "applyBootHashPowerGateDecision",
    "bringUpGateway",
    "bringUpRemainingComponents",
    "reportSelfTestSkipped",
    "bindStatsTask",
)
SYSTEM_INIT_BOOT_STEPS = SYSTEM_INIT_BOOT_PHASES + (
    "createProduct",
    "logAsicSequencingGroups",
    "startHashRailAndChips",
    "applyAsicInitVariant",
    "runBootSelfTest",
)


def button_inputs(system_init: str) -> str:
    """createButtonInputs()'s body with its per-button helper inlined."""
    body = extract_function_body(system_init, "static esp_err_t createButtonInputs()")
    return inline_helper_calls(body, system_init, ("createButtonInput",))


# createThermal() calls one helper per step.
CREATE_THERMAL_STEPS = ("applyZoneThresholds", "attachThermalDevices", "addVrTempAdapters",
                        "addAsicTempAdapters")


def create_thermal(system_init: str) -> str:
    """createThermal()'s body with its step helpers inlined."""
    body = extract_function_body(system_init, "static esp_err_t createThermal()")
    return inline_helper_calls(body, system_init, CREATE_THERMAL_STEPS)

# TaskManager::statsTask() runs one helper per step of a cycle.
STATS_TASK_STEPS = ("serviceBootHealth", "checkInternalHeap", "checkLiveness", "logMiningStats",
                    "logThermalStats", "logVrTelemetry", "logWifiStats")


def stats_task(task_manager: str) -> str:
    """statsTask()'s body with its step helpers inlined."""
    body = extract_function_body(task_manager, "void TaskManager::statsTask(void *arg)")
    return inline_helper_calls(body, task_manager, STATS_TASK_STEPS)

def boot_sequence(system_init: str) -> str:
    """systemInit()'s body with its phase helpers inlined in call order."""
    body = extract_function_body(system_init, "esp_err_t systemInit()")
    body = inline_helper_calls(body, system_init, SYSTEM_INIT_BOOT_STEPS)
    return body
MINING_COORDINATOR = ROOT_DIR / "components" / "mining" / "mining_coordinator.cpp"
DVFS_CONTROLLER = ROOT_DIR / "components" / "mining" / "dvfs_controller.cpp"
MINING_COORDINATOR_H = ROOT_DIR / "components" / "mining" / "mining_coordinator.h"
# Collaborators of MiningCoordinator.
SHARE_STATS = ROOT_DIR / "components" / "mining" / "share_stats.cpp"
SHARE_STATS_H = ROOT_DIR / "components" / "mining" / "share_stats.h"
POOL_LATENCY = ROOT_DIR / "components" / "mining" / "pool_latency.cpp"
ADAPTIVE_WORK_ROTATION = ROOT_DIR / "components" / "mining" / "adaptive_work_rotation.cpp"
RECENT_WORK_RING = ROOT_DIR / "components" / "mining" / "recent_work_ring.cpp"
A3197_DRIVER = ROOT_DIR / "components" / "asic" / "a3197" / "a3197_driver.cpp"
A3197_DRIVER_HEADER = ROOT_DIR / "components" / "asic" / "a3197" / "a3197_driver.h"
STRATUM_CLIENT = ROOT_DIR / "components" / "pool" / "stratum_client.cpp"
STRATUM_CLIENT_H = ROOT_DIR / "components" / "pool" / "stratum_client.h"
SV2_CLIENT = ROOT_DIR / "components" / "pool" / "sv2" / "sv2_client.cpp"
SV2_CLIENT_H = ROOT_DIR / "components" / "pool" / "sv2" / "sv2_client.h"
POOL_CLIENT_BASE = ROOT_DIR / "components" / "pool" / "pool_client_base.cpp"
POOL_TRANSPORT = ROOT_DIR / "components" / "pool" / "pool_transport.cpp"
POOL_CONTROLLER = ROOT_DIR / "components" / "pool" / "pool_controller.cpp"
WIFI_MANAGER = ROOT_DIR / "components" / "wifi" / "wifi_manager.cpp"
STA_DNS_FALLBACK = ROOT_DIR / "components" / "wifi" / "sta_dns_fallback.cpp"
PROVISIONING_IDENTITY = ROOT_DIR / "components" / "wifi" / "provisioning_identity.cpp"
WIFI_SCAN_CACHE = ROOT_DIR / "components" / "wifi" / "wifi_scan_cache.cpp"
WIFI_SCAN_CACHE_H = ROOT_DIR / "components" / "wifi" / "wifi_scan_cache.h"
MDNS_ANNOUNCER = ROOT_DIR / "components" / "wifi" / "mdns_announcer.cpp"
MDNS_ANNOUNCER_H = ROOT_DIR / "components" / "wifi" / "mdns_announcer.h"
CONNECTIVITY_NOTIFIER = ROOT_DIR / "components" / "core" / "connectivity_notifier.cpp"
CONFIG_MANAGER = ROOT_DIR / "components" / "core" / "config_manager.cpp"
CONFIG_MANAGER_H = ROOT_DIR / "components" / "core" / "config_manager.h"
CORE_CMAKE = ROOT_DIR / "components" / "core" / "CMakeLists.txt"
INPUT_VALIDATION_H = ROOT_DIR / "components" / "core" / "input_validation.h"
INPUT_VALIDATION_CPP = ROOT_DIR / "components" / "core" / "input_validation.cpp"
HTTP_SERVER = ROOT_DIR / "components" / "http_api" / "http_server.cpp"
SETUP_BLE_SERVICE = ROOT_DIR / "components" / "bluetooth" / "setup_ble_service.cpp"
TPS53679_DRIVER = (
    ROOT_DIR / "components" / "voltage_regulator" / "tps536" / "tps53679_driver.cpp"
)
SETUP_BLE_PROTOCOL_H = ROOT_DIR / "components" / "bluetooth" / "setup_ble_protocol.h"
DISPLAY_INTERFACE = (
    ROOT_DIR
    / "components"
    / "ui_devices"
    / "display"
    / "display_interface.h"
)
GATEWAY_CMAKE = ROOT_DIR / "components" / "gateway" / "CMakeLists.txt"
DEVICE_GATEWAY = ROOT_DIR / "components" / "gateway" / "device_gateway.cpp"
DEVICE_GATEWAY_HEADER = ROOT_DIR / "components" / "gateway" / "device_gateway.h"
# DeviceGateway and the parts it owns, read by the pins as one text.
DEVICE_GATEWAY_PARTS = [DEVICE_GATEWAY] + [
    ROOT_DIR / "components" / "gateway" / name for name in (
        "config_request.cpp",
        "device_state.cpp",
        "gateway_config_applier.cpp",
        "gateway_config_json.cpp",
        "gateway_config_validator.cpp",
        "gateway_context.cpp",
        "gateway_metrics_history.cpp",
        "gateway_metrics_sampler.cpp",
        "gateway_status_json.cpp",
        "network_services_starter.cpp",
    )
]
HELPERS_CMAKE = ROOT_DIR / "components" / "helpers" / "CMakeLists.txt"
SSD1306_DRIVER = (
    ROOT_DIR
    / "components"
    / "ui_devices"
    / "display"
    / "ssd1306"
    / "ssd1306_driver.cpp"
)
ST7789_DRIVER = (
    ROOT_DIR
    / "components"
    / "ui_devices"
    / "display"
    / "st7789"
    / "st7789_driver.cpp"
)
WIFI_MANAGER_H = ROOT_DIR / "components" / "wifi" / "wifi_manager.h"
TCP_LOG_MIRROR_H = ROOT_DIR / "components" / "logging" / "tcp_log_mirror.h"
TCP_LOG_MIRROR_CPP = ROOT_DIR / "components" / "logging" / "tcp_log_mirror.cpp"


@functools.lru_cache(maxsize=None)
def source_text_of(paths):
    return "\n".join(path.read_text(encoding="utf-8") for path in paths)


def sources_naming(function: str) -> list[str]:
    """The .cpp files of every source root that name `function`, outside generated code."""
    paths = [path for root in SOURCE_ROOTS for name in ("components", "main")
             for path in (root / name).rglob("*.cpp") if "generated" not in path.parts]
    return sorted(relative_path(path) for path in paths
                  if function in path.read_text(encoding="utf-8", errors="ignore"))


class Source:
    """A source file (or the parts of one) read on first use and kept for the run."""

    def __init__(self, *paths):
        self.paths = paths

    def __get__(self, instance, owner):
        return source_text_of(self.paths)


class SystemSources:
    """The firmware sources the system pins read, one lazy attribute each. A file is read when a
    test first asks for it, so a moved or deleted file errors only the tests that read it, not
    every class in this file."""

    main_cmake = Source(MAIN_CMAKE)
    system_init = Source(SYSTEM_INIT)
    optional_bringup = Source(OPTIONAL_BRINGUP_CPP)
    mining_coordinator = Source(MINING_COORDINATOR)
    dvfs_controller = Source(DVFS_CONTROLLER)
    mining_coordinator_h = Source(MINING_COORDINATOR_H)
    share_stats = Source(SHARE_STATS)
    share_stats_h = Source(SHARE_STATS_H)
    pool_latency = Source(POOL_LATENCY)
    adaptive_work_rotation = Source(ADAPTIVE_WORK_ROTATION)
    recent_work_ring = Source(RECENT_WORK_RING)
    a3197_driver = Source(A3197_DRIVER)
    a3197_driver_header = Source(A3197_DRIVER_HEADER)
    stratum_client = Source(STRATUM_CLIENT)
    pool_client_base = Source(POOL_CLIENT_BASE)
    pool_transport = Source(POOL_TRANSPORT)
    pool_controller = Source(POOL_CONTROLLER)
    wifi_manager = Source(WIFI_MANAGER)
    sta_dns_fallback = Source(STA_DNS_FALLBACK)
    provisioning_identity = Source(PROVISIONING_IDENTITY)
    wifi_scan_cache = Source(WIFI_SCAN_CACHE)
    wifi_scan_cache_h = Source(WIFI_SCAN_CACHE_H)
    # wifi_manager.cpp and the parts split out of it, for the pins that say something is gone from
    # the manager.
    wifi_manager_parts = Source(WIFI_MANAGER, STA_DNS_FALLBACK, PROVISIONING_IDENTITY,
                                 WIFI_SCAN_CACHE, MDNS_ANNOUNCER)
    connectivity_notifier = Source(CONNECTIVITY_NOTIFIER)
    config_manager = Source(CONFIG_MANAGER)
    config_manager_h = Source(CONFIG_MANAGER_H)
    core_cmake = Source(CORE_CMAKE)
    input_validation_h = Source(INPUT_VALIDATION_H)
    input_validation_cpp = Source(INPUT_VALIDATION_CPP)
    http_server = Source(HTTP_SERVER)
    display_interface = Source(DISPLAY_INTERFACE)
    gateway_cmake = Source(GATEWAY_CMAKE)
    device_gateway = Source(*DEVICE_GATEWAY_PARTS)
    device_gateway_header = Source(DEVICE_GATEWAY_HEADER)
    helpers_cmake = Source(HELPERS_CMAKE)
    ssd1306_driver = Source(SSD1306_DRIVER)
    st7789_driver = Source(ST7789_DRIVER)
    wifi_manager_h = Source(WIFI_MANAGER_H)
    tcp_log_mirror_h = Source(TCP_LOG_MIRROR_H)
    tcp_log_mirror_cpp = Source(TCP_LOG_MIRROR_CPP)

    def thermal_settings_source(self) -> str:
        return (ROOT_DIR / "components" / "thermal" / "thermal_settings.cpp").read_text(
            encoding="utf-8")

    def _assert_calls_in_order(self, body, calls):
        flat = re.sub(r"\s+", " ", body)
        positions = []
        for call in calls:
            with self.subTest(call=call):
                self.assertIn(call, flat)
            positions.append(flat.find(call))
        self.assertEqual(positions, sorted(positions))
