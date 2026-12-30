#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Integration checks for system component wiring and startup sequencing."""

import os
import pathlib
import re
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from source_text import (ROOT_DIR, SOURCE_ROOTS, extract_function_body, relative_path,  # noqa: E402
                         scrub_comments_and_literals)
from system_sources import (ADAPTIVE_WORK_ROTATION, BUTTON_ROUTER_CPP, DEVICE_GATEWAY,  # noqa: E402
                            DEVICE_GATEWAY_PARTS, HTTP_SERVER, MDNS_ANNOUNCER, MDNS_ANNOUNCER_H,
                            MINING_COORDINATOR, POOL_CONTROLLER, POOL_TRANSPORT,
                            RECENT_WORK_RING, SETUP_BLE_PROTOCOL_H, SETUP_BLE_SERVICE,
                            STRATUM_CLIENT, STRATUM_CLIENT_H, SV2_CLIENT, SV2_CLIENT_H,
                            SYSTEM_INIT, SystemSources, TPS53679_DRIVER, WIFI_MANAGER,
                            WIFI_MANAGER_H, boot_sequence, button_inputs, create_thermal,
                            driver_bringup_source, sources_naming, stats_task)


class MemoryBudgetTests(SystemSources, unittest.TestCase):
    """Task stacks, internal DRAM and heap policy."""

    # Where each task's stack lives, one test per task owner.

    def test_pool_tasks_use_internal_static_stacks(self):
        # The receive task and its CacheSafe stack live in the shared transport; the
        # protocol client keeps only its own JSON scratch.
        self.assertIn("xTaskCreateStaticPinnedToCore", self.pool_transport)
        self.assertIn("INTERNAL_STACK_BSS_ATTR StackType_t", self.pool_transport)
        self.assertIn("s_recv_task_stack", self.pool_transport)
        self.assertIn("ensureRecvTaskStarted", self.pool_transport)
        self.assertNotIn("createPinnedTaskWithDomain", self.pool_transport)
        self.assertIn("esp_err_t PoolTransport::prepareReceiveTask()", self.pool_transport)
        self.assertNotIn("prepareReceiveTask", self.stratum_client)
        self.assertNotIn("createPinnedTaskWithDomain", self.stratum_client)
        self.assertIn("EXT_RAM_BSS_ATTR static PMHelpers::JsonToken s_rx_tokens", self.stratum_client)

        system_init = (ROOT_DIR / "main" / "system_init.cpp").read_text(encoding="utf-8")
        self.assertIn("PMPool::PoolTransport::instance().prepareReceiveTask()", system_init)
        # stratum_ctl resolves pool settings from NVS: its stack stays internal. The
        # controller (TCB, V1 client, reject-window spinlock) is an internal static;
        # its V2 client, supervisor and settings live in PSRAM.
        self.assertIn("INTERNAL_STACK_BSS_ATTR StackType_t", self.pool_controller)
        self.assertIn("s_stratum_control_task_stack", self.pool_controller)
        self.assertIn("EXT_RAM_BSS_ATTR static PMPool::PoolController::ExtState s_pool_ext;",
                      system_init)
        self.assertIn("\nstatic PMPool::PoolController s_pool_controller(s_pool_ext);", system_init)

    def test_mining_tasks_use_the_mining_domain(self):
        mining_coordinator = (
            ROOT_DIR / "components" / "mining" / "mining_coordinator.cpp"
        ).read_text(encoding="utf-8")
        self.assertIn("createPinnedTaskWithDomain", mining_coordinator)
        self.assertIn("TaskMemoryDomain::Mining", mining_coordinator)

    def test_asic_cmd_task_uses_an_internal_static_stack(self):
        asic_cmd = (
            ROOT_DIR / "components" / "asic" / "asic_command_queue.cpp"
        ).read_text(encoding="utf-8")
        self.assertNotIn("createPinnedTaskWithDomain", asic_cmd)
        self.assertIn("xTaskCreateStaticPinnedToCore", asic_cmd)
        # The stack array and the slot count derive from the header's constants (one place to edit),
        # and so does system_init's pool.
        self.assertRegex(
            asic_cmd,
            r"kAsicCmdTaskSlotCount =\s*static_cast<size_t>\(PMAsic::AsicCommandQueue::kMaxInstances\)",
        )
        self.assertRegex(
            asic_cmd,
            r"kAsicCmdTaskStackBytes =\s*"
            r"static_cast<size_t>\(PMAsic::AsicCommandQueue::kTaskStackBytes\)",
        )
        self.assertIn("static INTERNAL_STACK_BSS_ATTR StackType_t", asic_cmd)
        self.assertIn("s_asic_cmd_stacks", asic_cmd)
        # The header's values come from the asic manifest's task.
        asic_cmd_h = (ROOT_DIR / "components" / "asic"
                      / "asic_command_queue.h").read_text(encoding="utf-8")
        self.assertIn("kTaskStackBytes = GeneratedConfig::Asic::kAsicCmdStackSize;", asic_cmd_h)
        self.assertIn("kTaskPriority = GeneratedConfig::Asic::kAsicCmdPriority;", asic_cmd_h)
        asic_manifest = (ROOT_DIR / "components" / "asic"
                         / "manifest.yaml").read_text(encoding="utf-8")
        self.assertRegex(asic_manifest,
                         r"- name: asic_cmd\s+priority: 15\s+stack_size: 12288")
        self.assertNotIn('"asic_cmd"', asic_cmd)
        self.assertIn("s_asic_cmd_task_storage", asic_cmd)
        # Static task: vTaskDeleteWithCaps frees the BSS stack and TCB through the heap.
        self.assertNotIn("deleteTaskWithDomain", asic_cmd)

        asic_cmd_header = (
            ROOT_DIR / "components" / "asic" / "asic_command_queue.h"
        ).read_text(encoding="utf-8")
        # The 12288 lives in the asic manifest (pinned above).
        self.assertIn("kTaskStackBytes = GeneratedConfig::Asic::kAsicCmdStackSize", asic_cmd_header)
        self.assertIn("kMaxInstances = 1U", asic_cmd_header)

        self.assertRegex(
            driver_bringup_source(),
            r"K_MAX_ASIC_QUEUE_INSTANCES =\s*"
            r"static_cast<size_t>\(PMAsic::AsicCommandQueue::kMaxInstances\)",
        )

    def test_gateway_service_tasks_use_cache_safe_caps_stacks(self):
        system_init = (ROOT_DIR / "main" / "system_init.cpp").read_text(encoding="utf-8")
        self.assertIn("timezoneApplyPersisted", system_init)

        timezone_service = (
            ROOT_DIR / "components" / "gateway" / "timezone_service.cpp"
        ).read_text(encoding="utf-8")
        self.assertIn("createTaskWithDomain(timezoneServiceTask", timezone_service)
        self.assertIn("TaskMemoryDomain::CacheSafe", timezone_service)
        self.assertNotIn("EXT_RAM_BSS_ATTR StackType_t", timezone_service)
        # A caps-allocated stack leaks unless the task exits through
        # vTaskDeleteWithCaps; timezoneServiceTask is the one that exits.
        self.assertIn("deleteTaskWithDomain", timezone_service)
        self.assertNotIn("vTaskDelete(nullptr)", timezone_service)

    def test_stats_task_logs_the_heap_snapshot_the_helper_takes(self):
        task_manager = (ROOT_DIR / "main" / "task_manager.cpp").read_text(encoding="utf-8")
        self.assertIn("captureHeapSnapshot", task_manager)
        self.assertIn("formatHeapSnapshot", task_manager)

        heap_helper = (
            ROOT_DIR / "components" / "helpers" / "memory" / "heap_caps_helper.h"
        ).read_text(encoding="utf-8")
        self.assertIn("struct HeapSnapshot", heap_helper)
        self.assertIn("TaskMemoryDomain::CacheSafe", heap_helper)
        self.assertIn("taskStackCapsCacheSafe", heap_helper)
        self.assertIn("INTERNAL_STACK_BSS_ATTR", heap_helper)
        self.assertIn("taskStackDomainAllowsFallback", heap_helper)
        self.assertIn("internal_largest", heap_helper)
        self.assertIn("internal_dma_largest", heap_helper)
        self.assertIn("spiram_largest", heap_helper)

    def test_task_stack_sizes_use_bytes_and_cache_safe_httpd_stays_internal(self):
        http_server = self.http_server
        self.assertIn("kHttpServerStackBytes", http_server)
        self.assertIn("taskStackCapsCacheSafe()", http_server)
        self.assertNotIn("MALLOC_CAP_SPIRAM", http_server)

        stack_bytes_match = re.search(
            r"kHttpServerStackBytes\s*=\s*(\d+)U?", http_server
        )
        self.assertIsNotNone(stack_bytes_match)
        httpd_stack_bytes = int(stack_bytes_match.group(1))
        self.assertEqual(httpd_stack_bytes, 10240)

        display_manifest = (
            ROOT_DIR
            / "components"
            / "ui_devices"
            / "display"
            / "manifest.yaml"
        ).read_text(encoding="utf-8")
        self.assertIn("tasks: []", display_manifest)

        # The async write path had no callers and cost ~9.3 KB of internal DRAM
        # (queue buffer + config_write stack) on every boot; every write is synchronous.
        config_manager = self.config_manager
        self.assertNotIn("s_config_write_task_stack", config_manager)
        self.assertNotIn("xTaskCreateStatic", config_manager)
        self.assertNotIn("queueWrite", self.config_manager_h)

        heap_helper = (
            ROOT_DIR / "components" / "helpers" / "memory" / "heap_caps_helper.h"
        ).read_text(encoding="utf-8")
        self.assertIn("return internalTaskStackCaps();", heap_helper)
        cache_safe_body = extract_function_body(
            heap_helper, "static inline uint32_t taskStackCapsCacheSafe()"
        )
        self.assertNotIn("SPIRAM", cache_safe_body)

    def test_internal_dram_budget_for_bitcube_provisioning_is_preserved(self):
        """Guards the stack sizes that make SoftAP provisioning fit in internal DRAM.

        The httpd task needs one contiguous 10240-byte cache-safe allocation and the Wi-Fi driver
        needs its internal/DMA SoftAP buffers. Growing these stacks takes that memory away, and
        provisioning then serves no web UI at all.
        """
        # stratum_recv must NOT be trimmed on the strength of a low-water mark taken against a
        # stratum+tcp pool: that never runs the mbedTLS handshake, the deep case for this task.
        pool_manifest = (
            ROOT_DIR / "components" / "pool" / "manifest.yaml"
        ).read_text(encoding="utf-8")
        stratum_recv = re.search(
            r"name:\s*stratum_recv.*?stack_size:\s*(\d+)", pool_manifest, re.DOTALL
        )
        self.assertIsNotNone(stratum_recv)
        self.assertEqual(int(stratum_recv.group(1)), 16384)

        # web_ui must stay after wifi in the start order: starting it first lets httpd
        # win the allocation but leaves Wi-Fi unable to get a 752-byte beacon buffer,
        # which panics in a reset loop. web_ui starts through the generated kInitOrder
        # loop; test_real_boards_and_manifests_pass_cross_validation
        # (test_component_manifests.py) pins wifi before web_ui in the real manifests'
        # topological order for every board.

        # The pre-start heap snapshot is the early-warning signal for this budget.
        http_server = self.http_server
        self.assertIn("HTTP server task stack", http_server)
        self.assertIn("heap_before", http_server)

    def test_host_cmake_uses_managed_cjson_fallback_for_idf_v6(self):
        cmake = (ROOT_DIR / "test" / "pm_host_test.cmake").read_text(encoding="utf-8")
        self.assertIn("CJSON_CANDIDATE_DIRS", cmake)
        self.assertIn("managed_components/espressif__cjson/cJSON", cmake)
        self.assertIn("Using cJSON for host tests", cmake)

    def test_component_tasks_take_their_resources_from_the_manifests(self):
        # Wifi and bluetooth already size their tasks from GeneratedConfig; logging declared no task
        # although it creates one.
        logging_manifest = (ROOT_DIR / "components" / "logging"
                            / "manifest.yaml").read_text(encoding="utf-8")
        self.assertRegex(logging_manifest,
                         r"- name: tcp_log_mirror\s+priority: 2\s+stack_size: 4096")
        self.assertIn("GeneratedConfig::Logging::kTcpLogMirrorStackSize", self.tcp_log_mirror_h)
        self.assertIn("GeneratedConfig::Logging::kTcpLogMirrorPriority", self.tcp_log_mirror_h)
        self.assertIn("GeneratedConfig::Logging::kTcpLogMirrorName", self.tcp_log_mirror_cpp)
        self.assertNotIn('"tcp_log_mirror",', self.tcp_log_mirror_cpp)
        ble = (ROOT_DIR / "components" / "bluetooth"
               / "setup_ble_service.cpp").read_text(encoding="utf-8")
        self.assertIn("GeneratedConfig::Bluetooth::kSetupBleSupPriority", ble)
        self.assertIn("SUPERVISOR_STACK_BYTES = GeneratedConfig::Bluetooth::kSetupBleSupStackSize",
                      ble)


class A3197Tests(SystemSources, unittest.TestCase):
    """The A3197 (Avalon) driver's hashrate and pool-target rules."""

    def test_pool_difficulty_updates_reach_avalon_a3197(self):
        body = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::onDifficultyChange(double difficulty)",
        )
        self.assertIn('applyAsicHitDifficulty(target, "pool update")', body)
        self.assertNotIn(
            "only_avalon_a3197",
            body,
            msg="A3197 nonce mask must track pool-safe ASIC hit difficulty.",
        )

    def test_asic_hit_difficulty_application_does_not_skip_avalon_a3197(self):
        body = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::applyAsicHitDifficulty(uint32_t target, const char *reason)",
        )
        self.assertIn("asic->setDifficultyMask(target)", body)
        self.assertNotIn(
            "isAvalonA3197Asic(asic)",
            body,
            msg="A3197 driver clamps unsupported mask values itself.",
        )

    def test_a3197_hashrate_uses_asic_counter_and_active_nonce_mask(self):
        self.assertIn("estimateHashrateFromSpdlogPassCount(uint64_t pass_count", self.a3197_driver)
        self.assertIn("ticket_difficulty", self.a3197_driver)
        self.assertIn("spdlog_timer_start_ms_", self.a3197_driver)
        self.assertIn("spdlog_chip_rate_hps_", self.a3197_driver)
        self.assertIn("publishSpdlogHashrateIfLastChip", self.a3197_driver)

        # The estimator is parameterised by the hardware window (SPDLOG_TIMER[15:0]), never by a
        # wall-clock elapsed time. The old wall-clock fallback normalised a stuck window against
        # a clamp two orders of magnitude too small, so keep that shape from coming back.
        self.assertNotIn("uint64_t elapsed_ms", self.a3197_driver)
        self.assertNotIn("kMaxSpdlogFallbackElapsedMs", self.a3197_driver)
        self.assertNotIn("kSpdlogOverflowPassFailThreshold", self.a3197_driver)

        rate_body = extract_function_body(
            self.a3197_driver,
            re.compile(
                r"void A3197Driver::updateSpdlogChipRateFromPassCount\(uint8_t chip, "
                r"uint32_t pass_count,\s*uint32_t fail_count\)"
            ),
        )
        self.assertIn("spdlog_window_lsb_", rate_body)
        self.assertIn("spdlog_pass_ema_q8_", rate_body)
        self.assertIn("spdlog_fail_ema_q8_", rate_body)
        self.assertIn("kSpdlogEmaShift", rate_body)
        self.assertNotIn("elapsed_ms", rate_body)

    def test_a3197_reports_raw_window_mean_not_a_blend_of_windows(self):
        # "Average hashrate over the last N seconds" is exactly the raw per-window pass count --
        # the chip integrates every qualifying hash across the window. Blending windows would
        # report something else, so the rate must not be derived from the pass EMA.
        rate_body = extract_function_body(
            self.a3197_driver,
            re.compile(
                r"void A3197Driver::updateSpdlogChipRateFromPassCount\(uint8_t chip, "
                r"uint32_t pass_count,\s*uint32_t fail_count\)"
            ),
        )
        self.assertIn("spdlog_chip_rate_hps_[chip] =", rate_body)
        assign = rate_body.split("spdlog_chip_rate_hps_[chip] =", 1)[1].split(";", 1)[0]
        self.assertNotIn("spdlog_pass_ema_q8_", assign)
        self.assertNotIn("Q8", assign)
        # The pass/fail EMAs must stay, because chip quality still uses them.
        self.assertIn("spdlog_pass_ema_q8_", rate_body)
        self.assertIn("chip_quality_cache_[chip]", rate_body)

    def test_a3197_spdlog_window_is_expressed_in_hardware_timer_units(self):
        # SPDLOG_TIMER[15:0] counts 2^20 mid_clk (24 MHz xclk) cycles per LSB = 43.6907 ms, so
        # the vendor value 3000 is 131.072 s and not 3000 ms. The
        # pass-to-hashrate scale must be derived from those units, not hardcoded for one window.
        self.assertIn("SPDLOG_TIMER_MID_CLK_CYCLES_PER_LSB", self.a3197_driver_header)
        self.assertIn("DEFAULT_SPDLOG_WINDOW_LSB", self.a3197_driver_header)
        self.assertIn("SPDLOG_TIMER_ENABLE_BIT", self.a3197_driver_header)
        self.assertIn("SPDLOG_TIMER_VALID_BIT", self.a3197_driver_header)
        self.assertNotIn("SPDLOG_PASS_TO_HPS_SCALE", self.a3197_driver_header)
        self.assertNotIn("SPDLOG_REF_WINDOW_MS", self.a3197_driver_header)
        # static_asserts pin the derived scale so a units change cannot silently rescale hashrate.
        self.assertIn("spdlog scale drift", self.a3197_driver_header)
        self.assertIn("spdlog Q8 scale drift", self.a3197_driver_header)

    def test_a3197_programs_vendor_pool_target_window(self):
        body = extract_function_body(
            self.a3197_driver,
            "esp_err_t A3197Driver::applyTargetFromWork(const MiningWork *work)",
        )
        self.assertIn("work->target[11U]", body)
        self.assertIn("work->target[4U]", body)
        self.assertIn("writeRegister(CHIP_BROADCAST, TARGET_LOW, lo)", body)
        self.assertIn("writeRegister(CHIP_BROADCAST, TARGET_HIGH, hi)", body)
        self.assertNotIn("(void)work", body)
        self.assertNotIn("const uint32_t lo = 0xFFFFFFFFU", body)
        self.assertNotIn("const uint32_t hi = 0xFFFFFFFFU", body)


class ThermalTests(SystemSources, unittest.TestCase):
    """Thermal bring-up, fan limits and the thermal drivers."""

    def test_thermal_shutdown_is_a_noop_while_hash_power_is_gated(self):
        # Cutting hash power that is already off only stops the task that can
        # re-arm it, latching mining dead until reboot. The handler lives in
        # the PowerSupervisor since S8a.
        supervisor = (ROOT_DIR / "components" / "supervision"
                      / "power_supervisor.cpp").read_text(encoding="utf-8")
        self.assertIn("isHashPowerGated()", supervisor)
        idx = supervisor.find("THERMAL SHUTDOWN triggered")
        self.assertNotEqual(idx, -1)
        window = supervisor[max(0, idx - 1200):idx]
        self.assertIn("isHashPowerGated()", window)

    def test_thermal_config_checks_are_written_once(self):
        # Initialize() and setConfig() share validateConfig(); each keeps its own threshold-order
        # message.
        source = (ROOT_DIR / "components" / "thermal" / "thermal_controller.cpp").read_text(
            encoding="utf-8")
        self.assertEqual(source.count("validateFanBounds("), 2)  # validateConfig + definition
        self.assertEqual(source.count('"Invalid fan/PID bounds"'), 1)
        self.assertRegex(extract_function_body(source, "esp_err_t ThermalController::initialize()"),
                         r"validateConfig\(config_,\s*\"Invalid thermal thresholds: warning")
        self.assertIn('validateConfig(config, "Invalid thermal thresholds")', extract_function_body(
            source, "esp_err_t ThermalController::setConfig("))

    def test_create_thermal_loads_fan_speed_limits_from_nvs(self):
        # The load lives in PMThermal::loadThermalConfig().
        body = create_thermal(self.system_init)
        self.assertIn("PMThermal::loadThermalConfig(cfg_mgr, true)", body)
        load = extract_function_body(self.thermal_settings_source(),
                                     "ThermalConfig loadThermalConfig(")
        self.assertIn("boardFanSpeedBounds(", load)
        self.assertIn("cfg.getUint8(kNvsKeyFanMinSpeed", load)
        self.assertIn("cfg.getUint8(kNvsKeyFanMaxSpeed", load)
        self.assertIn("thermal_cfg.min_fan_speed", load)
        self.assertIn("thermal_cfg.max_fan_speed", load)

    def test_pid_output_limits_use_fan_bounds_only(self):
        settings_post = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostConfig(httpd_req_t *req)",
        )

        self.assertIn("handlePostGateway(req)", settings_post)
        cooling = (ROOT_DIR / "components" / "gateway" / "gateway_thermal_config.cpp").read_text(
            encoding="utf-8")
        self.assertIn("fan_min_speed must be <= fan_max_speed", cooling)

    def test_create_thermal_assigns_sensor_zones(self):
        body = create_thermal(self.system_init)
        # Board sensors carry their YAML zone through the generated pairing
        # table; the behavioural coverage lives in thermal_registry_tests.
        self.assertRegex(
            body,
            re.compile(r"addSensor\(\s*entry\.facets\.sensor\s*,\s*entry\.zone\s*\)"),
            msg="Thermal devices should use YAML-defined zone mapping.",
        )
        # The zone travels with the facets from the shared driver creation.
        bringup = extract_function_body(driver_bringup_source(), "esp_err_t createThermalDevices(")
        self.assertIn("device_cfg.sensor->zone", bringup)
        self.assertIn(
            "kZoneVoltageRegulator",
            body,
            msg="VR temperature adapters should be auto-assigned to voltage_regulator zone.",
        )
        self.assertIn(
            "kZoneAsic",
            body,
            msg="ASIC temperature adapters should be auto-assigned to asic zone.",
        )

    def test_create_thermal_dispatches_through_the_registry(self):
        # The strcmp platform chains and per-driver pools moved into the
        # drivers' own ThermalRegistry factories; system_init must not know
        # thermal platform names any more.
        body = create_thermal(self.system_init)
        bringup = extract_function_body(driver_bringup_source(), "esp_err_t createThermalDevices(")
        self.assertIn("ThermalRegistry::instance().createDriver", bringup)
        self.assertIn("getThermalDeviceConfigs()", bringup)
        for platform in ("tmp1075", "emc2101", "emc2302", '"pwm"'):
            self.assertNotIn(platform, body)
            self.assertNotIn(platform, bringup)

    def test_create_thermal_runs_its_steps_in_order(self):
        # One helper per step; the controller is registered last, after every sensor and fan it
        # monitors.
        body = extract_function_body(self.system_init, "static esp_err_t createThermal()")
        order = ["s_thermal_controller.emplace(thermal_cfg);",
                 "applyZoneThresholds(controller, cfg_mgr)",
                 "DriverBringup::createThermalDevices(&s_drivers)",
                 "attachThermalDevices(controller, s_drivers)",
                 "registerStateCallback(", "registerShutdownCallback(",
                 "addVrTempAdapters(controller, registry, &vr_count)",
                 "addAsicTempAdapters(controller, registry, &asic_adapter_count)",
                 'registry.registerComponent("thermal", controller)']
        positions = [body.find(text) for text in order]
        self.assertTrue(min(positions) >= 0, msg=positions)
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(body.count("if (err != ESP_OK)"), 4)

    def test_create_thermal_loads_zone_thresholds(self):
        body = create_thermal(self.system_init)
        self.assertIn("getThermalZoneThresholdCount", body)
        self.assertIn("getThermalZoneThresholds", body)
        self.assertIn("PMThermal::loadZoneThreshold(cfg_mgr, entry)", body)
        self.assertIn("PMThermal::persistZoneThresholds(cfg_mgr, entry.zone, board_zone_cfg)", body)
        self.assertIn("setZoneThreshold", body)

    def test_create_thermal_loads_pid_defaults_from_board_config(self):
        body = create_thermal(self.system_init)
        self.assertIn("PMThermal::loadThermalConfig(cfg_mgr, true)", body)
        load = extract_function_body(self.thermal_settings_source(),
                                     "ThermalConfig loadThermalConfig(")
        self.assertIn("getThermalPidConfig", load)
        self.assertIn("cfg.getFloat(kNvsKeyPidTarget", load)
        for key in ("kNvsKeyPidKp", "kNvsKeyPidKi", "kNvsKeyPidKd"):
            self.assertIn(f"loadGain(cfg, {key},", load)
        self.assertIn("pid_target_nvs", load)
        self.assertIn("thermal_cfg.pid_target_temp_c", load)
        self.assertIn("&thermal_cfg.pid_kp", load)
        self.assertIn("&thermal_cfg.pid_ki", load)
        self.assertIn("&thermal_cfg.pid_kd", load)

    def test_thermal_nvs_keys_have_one_owner(self):
        # The six cooling keys and the per-zone key scheme were defined in system_init and the
        # gateway alike.
        owner = ROOT_DIR / "components" / "thermal" / "thermal_settings.h"
        literals = ('"fan_min_spd"', '"fan_max_spd"', '"pid_tgt_temp"', '"pid_kp"', '"pid_ki"',
                    '"pid_kd"', '"tz%c_%08lx"')
        roots = [root / name for root in SOURCE_ROOTS for name in ("components", "main")]
        for literal in literals:
            hits = []
            for root in roots:
                for path in root.rglob("*"):
                    if path.suffix not in (".h", ".cpp") or "generated" in path.parts:
                        continue
                    text = path.read_text(encoding="utf-8", errors="replace")
                    # JSON field names share some spellings; count C++ definitions/uses
                    # outside cJSON calls only.
                    for line in text.splitlines():
                        if literal in line and "cJSON" not in line:
                            hits.append(path)
            with self.subTest(key=literal):
                owners = {path.name for path in hits}
                self.assertTrue(owners <= {"thermal_settings.h", "thermal_settings.cpp"},
                                msg=f"{literal} outside PMThermal's settings module: {owners}")
        self.assertTrue(owner.exists())

    def test_every_thermal_driver_registers_its_factory(self):
        # Each driver owns its registration; losing one silently loses that platform on every board
        # using it (ESP_ERR_NOT_SUPPORTED at boot).
        for driver, platform in (
            ("components/thermal/tmp1075/tmp1075_driver.cpp", '"tmp1075"'),
            ("components/thermal/emc2101/emc2101_driver.cpp", '"emc2101"'),
            ("components/thermal/emc2302/emc2302_driver.cpp", '"emc2302"'),
            ("components/thermal/pwm_fan/pwm_fan_driver.cpp", '"pwm"'),
        ):
            with self.subTest(driver=driver):
                source = (ROOT_DIR / driver).read_text(encoding="utf-8")
                self.assertIn("ThermalRegistry::instance().registerDriver", source)
                self.assertIn(platform, source)

    def test_fan_only_emc2101_never_exposes_its_sensor_facet(self):
        # An absent external diode reads invalid and would trip the
        # all-sensors fail-safe; the rule lives in the driver's factory now.
        source = (ROOT_DIR / "components/thermal/emc2101/emc2101_driver.cpp").read_text(
            encoding="utf-8"
        )
        self.assertIn("(cfg.sensor != nullptr) ? driver : nullptr", source)

    def test_temp_sensor_adapters_share_their_passive_half(self):
        # Name copy and no-op lifecycle once, in the base.
        header = (ROOT_DIR / "main" / "temp_sensor_adapters.h").read_text(encoding="utf-8")
        source = (ROOT_DIR / "main" / "temp_sensor_adapters.cpp").read_text(encoding="utf-8")
        self.assertIn("class VRTempAdapter : public PassiveTempSensorAdapter", header)
        self.assertIn("class AsicTempAdapter : public PassiveTempSensorAdapter", header)
        for member in ("getName()", "initialize()", "start()", "stop()"):
            self.assertEqual(len(re.findall(r"\w+TempAdapter::%s" % re.escape(member), source)), 0,
                             msg=member)
            self.assertIn("PassiveTempSensorAdapter::%s" % member, source)
        self.assertEqual(source.count("std::snprintf(name_"), 1)


class WifiProvisioningTests(SystemSources, unittest.TestCase):
    """Wi-Fi manager, setup hotspot and the provisioning web paths."""

    def test_wifi_manager_publishes_network_up_and_down(self):
        body = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::notifyState(WiFiState new_state)",
        )
        self.assertRegex(
            body,
            re.compile(
                r"WiFiState::GOT_IP[\s\S]*publishNetworkState\([\s\S]*NetworkConnectivityState::UP"
            ),
            msg="WiFi GOT_IP should publish network-up notification.",
        )
        self.assertRegex(
            body,
            re.compile(
                r"WiFiState::DISCONNECTED[\s\S]*WiFiState::ERROR[\s\S]*publishNetworkState\([\s\S]*NetworkConnectivityState::DOWN"
            ),
            msg="WiFi DISCONNECTED/ERROR should publish network-down notification.",
        )

    def test_wifi_manager_boots_into_provisioning_ap_when_ssid_not_visible(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::start()",
        )
        self.assertIn("startProvisioningAP(ProvisioningReason::NO_CREDENTIALS)", body)
        self.assertIn("connectToConfiguredNetwork()", body)
        # No boot-time visibility scan: a saved network that is missing is retried.
        self.assertNotIn("isConfiguredNetworkVisible", self.wifi_manager_parts)
        self.assertNotIn("isConfiguredNetworkVisible", self.wifi_manager_h)

    def test_wifi_manager_attempts_sta_connect_before_provisioning_fallback(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::start()",
        )
        connect_pos = body.find("connectToConfiguredNetwork()")
        provisioning_pos = body.find("startProvisioningAP(")
        self.assertNotEqual(connect_pos, -1)
        self.assertNotEqual(provisioning_pos, -1)
        self.assertLess(
            provisioning_pos,
            connect_pos,
            msg="missing SSID should enter provisioning before STA connect",
        )

    def test_wifi_manager_connect_path_sets_sta_mode_and_connecting_state(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::connectToConfiguredNetwork()",
        )
        self.assertIn("esp_wifi_set_mode(WIFI_MODE_STA)", body)
        self.assertIn("configureStaConnection(", body)
        self.assertIn("notifyState(WiFiState::CONNECTING)", body)
        self.assertIn("esp_wifi_connect()", body)

    def test_wifi_manager_applies_public_dns_fallbacks(self):
        init_body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::initialize()",
        )
        self.assertIn("configureStaPersistentFallbackDns(sta_netif_)", init_body)

        got_ip_body = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::onIPEvent(int32_t event_id, void *event_data)",
        )
        self.assertIn("applyStaDnsFallbacks(sta_netif_)", got_ip_body)
        # The servers themselves live in sta_dns_fallback.cpp.
        self.assertIn('#include "sta_dns_fallback.h"', self.wifi_manager)
        self.assertIn("ESP_NETIF_DNS_FALLBACK", self.sta_dns_fallback)
        self.assertIn("ESP_NETIF_DNS_MAIN", self.sta_dns_fallback)
        self.assertIn("ESP_NETIF_DNS_BACKUP", self.sta_dns_fallback)
        self.assertIn("1.1.1.1", self.sta_dns_fallback)
        self.assertIn("8.8.8.8", self.sta_dns_fallback)
        fallback = extract_function_body(self.sta_dns_fallback,
                                         "esp_err_t configureStaPersistentFallbackDns(")
        self.assertIn("setStaDnsV4(netif, ESP_NETIF_DNS_FALLBACK, 8U, 8U, 8U, 8U)", fallback)
        apply = extract_function_body(self.sta_dns_fallback, "void applyStaDnsFallbacks(")
        self.assertIn("setStaDnsV4(netif, ESP_NETIF_DNS_MAIN, 1U, 1U, 1U, 1U)", apply)
        self.assertIn("setStaDnsV4(netif, ESP_NETIF_DNS_BACKUP, 8U, 8U, 8U, 8U)", apply)
        self.assertIn("setStaDnsV4(netif, ESP_NETIF_DNS_BACKUP, 1U, 1U, 1U, 1U)", apply)

    def test_wifi_recovery_is_decided_by_the_policy(self):
        disconnect = extract_function_body(
            self.wifi_manager, "void WiFiManager::onWifiEvent(int32_t event_id, void *event_data)"
        )
        self.assertIn("policy_.onDisconnect(classifyDisconnect(reason), nowMs())", disconnect)
        self.assertIn("applyPolicyDecision(decision)", disconnect)
        # Every write of the pending action holds the lock; none in the event handler.
        self.assertNotIn("reconnect_action_ =", disconnect)
        # DHCP: lost IP handled, the deadline is the policy's.
        self.assertIn("IP_EVENT_STA_LOST_IP", self.wifi_manager)
        self.assertIn("policy_.onAssociated(nowMs())", self.wifi_manager)
        # The remedies the web offers.
        self.assertIn("FaultAction::RECONNECT_WIFI", self.wifi_manager)
        self.assertIn("FaultAction::OPEN_WIFI_SETUP", self.wifi_manager)
        # A stack that will not restart is retried, then the device reboots.
        restart = extract_function_body(self.wifi_manager, "void WiFiManager::performStackRestart()")
        self.assertIn("policy_.onStackRestartResult(false)", restart)
        self.assertIn("notifyState(WiFiState::ERROR)", restart)

    def test_a_roam_keeps_the_address_and_joins_its_target(self):
        # ESP-IDF's station handlers clear the address, and with it every socket, on a disconnect.
        # The hold works only while the linker wraps the two actions they call.
        cmake = (ROOT_DIR / "components" / "wifi" / "CMakeLists.txt").read_text(encoding="utf-8")
        hold = (ROOT_DIR / "components" / "wifi" / "sta_address_hold.cpp").read_text(
            encoding="utf-8")
        for action in ("esp_netif_action_connected", "esp_netif_action_disconnected"):
            self.assertIn(f"-Wl,--wrap={action}", cmake)
            self.assertIn(f"void __wrap_{action}(", hold)
        # With the link down between the access points, a write failed with "no route" and its owner
        # closed the socket: the link goes down and up in one step on the lwIP task, after the join.
        restart = extract_function_body(hold, "esp_err_t restartLink(void *ctx)")
        self.assertLess(restart.index("netif_set_link_down("), restart.index("netif_set_link_up("))
        self.assertEqual(hold.count("netif_set_link_down("), 1)
        self.assertIn("esp_netif_tcpip_exec(&PMWifi::restartLink", hold)
        retry = extract_function_body(
            self.wifi_manager, "void WiFiManager::runStationRetry(ReconnectAction action)")
        leave = retry[retry.index("case ReconnectAction::ROAM:"):]
        self.assertLess(leave.index("armStaAddressHold();"), leave.index("esp_wifi_disconnect()"))
        # The supplicant clears a configured BSSID on every disconnect: the target is set after it.
        self.assertIn("err = joinRoamTarget();", leave[leave.index("ReconnectAction::ROAM_JOIN:"):])
        events = extract_function_body(
            self.wifi_manager, "void WiFiManager::onWifiEvent(int32_t event_id, void *event_data)")
        gone = events[events.index("if (!isStaAddressHeld())\n        {\n            ip_address_ = 0;"):]
        self.assertLess(gone.index("notifyState(WiFiState::DISCONNECTED);"), gone.index("}"))
        # to_rssi belongs to the access point in `to`, and only once it confirmed the address.
        supervise = extract_function_body(self.wifi_manager, "void WiFiManager::superviseRoaming()")
        self.assertIn("roam_awaiting_rssi_ && !isStaAddressHeld()", supervise)
        self.assertIn("std::memcmp(last_roam_.to, ap.bssid", supervise)

    def test_wifi_manager_provisioning_connect_test_keeps_ap_until_success(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::connectFromProvisioningTest()",
        )
        self.assertIn("provisioning_sta_test_active_ = true", body)
        self.assertIn("esp_wifi_set_mode(WIFI_MODE_APSTA)", body)
        self.assertIn("PROVISIONING_TEST_TIMEOUT", body)
        self.assertIn("finalizeProvisioningStaSuccess()", self.wifi_manager)
        self.assertIn("abortProvisioningStaTest()", self.wifi_manager)

    def test_wifi_manager_provisioning_ap_configures_softap_and_notifies_down(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::startProvisioningAP()",
        )
        self.assertIn("buildProvisioningIdentity()", body)
        self.assertIn("buildProvisioningQrPayload()", body)
        self.assertIn("esp_wifi_set_mode(WIFI_MODE_APSTA)", body)
        self.assertIn("esp_wifi_set_config(WIFI_IF_AP, &ap_cfg)", body)
        # No DHCP option 114: RFC 8908 needs HTTPS, and every OS ignores an http:// API.
        self.assertNotIn("ESP_NETIF_CAPTIVEPORTAL_URI", body)
        # No captive portal: the hotspot runs no DNS server.
        self.assertNotIn("captive_dns_", body)
        # Scans before a phone joins, so the setup page never waits on a scan.
        self.assertIn("requestHotspotScan()", body)
        self.assertIn("ap_cfg.ap.authmode = WIFI_AUTH_OPEN", body)
        self.assertIn("notifyState(WiFiState::DISCONNECTED)", body)

    def test_wifi_manager_reads_hotspot_reason_and_verified_from_the_policy(self):
        # WiFiManager kept credentials_verified_ and provisioning_reason_ beside the policy's own
        # copies, synced by hand.
        wifi_h = (ROOT_DIR / "components" / "wifi" / "wifi_manager.h").read_text(
            encoding="utf-8")
        for shadow in ("credentials_verified_", " provisioning_reason_"):
            self.assertNotIn(shadow, wifi_h)
            self.assertNotIn(shadow, self.wifi_manager_parts)
        reason = extract_function_body(
            self.wifi_manager, "ProvisioningReason WiFiManager::getProvisioningReason() const")
        self.assertIn("policy_.apReason()", reason)
        self.assertIn("portENTER_CRITICAL(&policy_lock_)", reason)
        verified = extract_function_body(
            self.wifi_manager, "bool WiFiManager::areCredentialsVerified() const")
        self.assertIn("policy_.credentialsVerified()", verified)
        self.assertIn("portENTER_CRITICAL(&policy_lock_)", verified)

    def test_wifi_retry_backoff_and_test_join_rule_live_in_the_policy(self):
        # WiFiManager computed the backoff and counted the attempts and the test-join auth retries
        # itself; it now only executes.
        for gone in ("reconnect_count_", "provisioning_test_attempt_count_",
                     "kReconnectBaseDelayMs", "kMaxAuthRecoveryAttempts",
                     "kProvisioningConnectTest"):
            self.assertNotIn(gone, self.wifi_manager_h)
            self.assertNotIn(gone, self.wifi_manager_parts)
        schedule = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::scheduleReconnect(ReconnectAction action, uint32_t min_delay_ms)")
        self.assertIn("policy_.scheduleRetry(min_delay_ms)", schedule)
        self.assertNotIn("*= 2U", schedule)
        count = extract_function_body(
            self.wifi_manager, "uint8_t WiFiManager::getReconnectCount() const")
        self.assertIn("policy_.retryAttempts()", count)
        test_join = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::handleProvisioningTestDisconnect(wifi_err_reason_t reason)")
        self.assertIn("policy_.onTestJoinDisconnect(", test_join)

    def test_wifi_last_resort_reboot_quiesces_on_the_restart_worker(self):
        # The REBOOT case runs in reconnectTimerCallback, on the shared FreeRTOS timer service task;
        # the quiesce blocks for hundreds of ms and restart_sequence.h forbids it there. It goes to
        # the parked worker, and runs inline only when there is no worker.
        start = self.wifi_manager.index("    case ReconnectAction::REBOOT:")
        end = self.wifi_manager.index("    default:", start)
        reboot = self.wifi_manager[start:end]
        self.assertIn('PMCore::FactoryReset::instance().requestRestart("wifi stack failed")',
                      reboot)
        self.assertLess(reboot.index("requestRestart("), reboot.index("runCoordinatedQuiesce("))
        self.assertIn("if (!PMCore::FactoryReset::instance().requestRestart(", reboot)

    def test_wifi_manager_exposes_deduplicated_visible_scan_api(self):
        # The list itself (dedupe, strongest first) is behaviour-tested in test_wifi_disconnect.cpp.
        scan_list_h = (ROOT_DIR / "components" / "wifi" / "wifi_scan_list.h").read_text(
            encoding="utf-8")
        self.assertIn("struct ScannedNetwork", scan_list_h)
        self.assertIn('#include "wifi_scan_list.h"', self.wifi_manager_h)
        # The scan and its cache are wifi_scan_cache.{h,cpp}.
        self.assertIn('#include "wifi_scan_cache.h"', self.wifi_manager_h)
        self.assertIn("WifiScanCache scan_cache_;", self.wifi_manager_h)
        self.assertIn("static constexpr size_t kMaxScannedNetworks = 16;", self.wifi_scan_cache_h)
        self.assertIn("esp_err_t requestNetworkScan();", self.wifi_manager_h)
        self.assertIn("void getScannedNetworks(", self.wifi_manager_h)
        self.assertNotIn("scanAvailableNetworks", self.wifi_manager_h)
        request = extract_function_body(self.wifi_manager,
                                        "esp_err_t WiFiManager::requestNetworkScan()")
        self.assertIn("(mode != WIFI_MODE_STA) && (mode != WIFI_MODE_APSTA)", request)
        self.assertIn("provisioning_sta_test_active_", request)
        self.assertIn("return scan_cache_.startScan();", request)
        start = extract_function_body(self.wifi_scan_cache, "esp_err_t WifiScanCache::startScan()")
        self.assertIn("scan_cfg.show_hidden = false", start)
        # Non-blocking: a blocking scan held the single httpd task while phones probed.
        self.assertIn("esp_wifi_scan_start(&scan_cfg, false)", start)
        self.assertNotIn("esp_wifi_scan_start(&scan_cfg, true)", self.wifi_manager_parts)
        self.assertIn("kScanMinIntervalMs", start)
        # Driver dwell times while Bluetooth is enabled (AGENTS.md): the guard needs sdkconfig.
        self.assertIn("applyScanTiming(scan_cfg);", start)
        self.assertIn('#include "sdkconfig.h"', self.wifi_scan_cache)
        timing = extract_function_body(self.wifi_scan_cache, "static void applyScanTiming(")
        self.assertIn("#if defined(CONFIG_BT_ENABLED)", timing)
        done = extract_function_body(
            self.wifi_scan_cache,
            "void WifiScanCache::onScanDone(const wifi_event_sta_scan_done_t *done)",
        )
        self.assertIn("esp_wifi_scan_get_ap_records(&record_count, s_scan_records)", done)
        self.assertIn("esp_wifi_clear_ap_list()", done)
        self.assertIn("upsertScannedNetwork", done)
        self.assertIn("sortScannedNetworksBySignal", done)
        self.assertIn("EXT_RAM_BSS_ATTR static ScannedNetwork s_scan_cache[", self.wifi_scan_cache)
        events = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::onWifiEvent(int32_t event_id, void *event_data)",
        )
        self.assertIn("case WIFI_EVENT_SCAN_DONE:", events)
        self.assertIn("scan_cache_.onScanDone(", events)

    def test_wifi_manager_builds_wifi_qr_payload_for_provisioning_ap(self):
        self.assertIn("buildProvisioningQrPayload", self.wifi_manager)
        self.assertIn("getProvisioningQrPayload", self.wifi_manager)
        # The payload itself is built in provisioning_identity.cpp (host test
        # test_provisioning_identity).
        build = extract_function_body(self.wifi_manager,
                                      "void WiFiManager::buildProvisioningQrPayload()")
        self.assertIn("buildWifiQrPayload(provisioning_ssid_, provisioning_qr_payload_,", build)
        self.assertIn('append_text("WIFI:T:nopass;S:")', self.provisioning_identity)
        self.assertIn('append_text(";;")', self.provisioning_identity)
        self.assertIn("escapeQrToken", self.provisioning_identity)
        self.assertRegex(
            self.provisioning_identity,
            re.compile(
                r"const bool escape = .*c == '\\\\'.*c == ';'.*c == ','.*c == ':'.*c == '\"'",
                re.DOTALL,
            ),
        )

    def test_wifi_manager_header_exposes_provisioning_api(self):
        self.assertIn("isProvisioningAPActive() const", self.wifi_manager_h)
        self.assertIn("isProvisioningClientConnected() const", self.wifi_manager_h)
        self.assertIn("getProvisioningAPIPAddress() const", self.wifi_manager_h)
        self.assertIn("getProvisioningSSID", self.wifi_manager_h)
        self.assertIn("getProvisioningPassword", self.wifi_manager_h)
        self.assertIn("getProvisioningQrPayload", self.wifi_manager_h)
        self.assertIn("getProvisioningSettingsUrl", self.wifi_manager_h)
        self.assertNotIn("capport", self.wifi_manager_h)

    def test_wifi_manager_switches_provisioning_qr_to_settings_when_client_connected(self):
        body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::getProvisioningQrPayload(char *buf, size_t buf_len) const",
        )
        self.assertIn("provisioningQrText(provisioning_client_count_, provisioning_qr_payload_)",
                      body)
        text = extract_function_body(self.provisioning_identity, "const char *provisioningQrText(")
        self.assertIn("client_count > 0U", text)
        self.assertIn("return kSetupSettingsUrl;", text)
        self.assertIn("return wifi_qr_payload;", text)

    def test_setup_ssid_is_the_board_prefix_and_the_sta_mac(self):
        # <wifi.ap_ssid_prefix>-XXXXXX from the STA MAC (AGENTS.md "Setup SSID"); the format itself
        # is host-tested in test_provisioning_identity.
        name = extract_function_body(self.wifi_manager, "void formatProvisioningName(")
        self.assertIn("formatStaMacSuffix(mac_suffix, sizeof(mac_suffix))", name)
        self.assertIn("composeProvisioningName((wifi_cfg != nullptr) ? wifi_cfg->ap_ssid_prefix",
                      name)
        suffix = extract_function_body(self.wifi_manager, "esp_err_t formatStaMacSuffix(")
        self.assertIn("esp_read_mac(mac, ESP_MAC_WIFI_STA)", suffix)
        self.assertIn("formatMacSuffix(mac, out, out_len)", suffix)
        # The mDNS "mac" TXT record carries the same suffix (mdns_announcer.cpp).
        mdns = (ROOT_DIR / "components" / "wifi" / "mdns_announcer.cpp").read_text(encoding="utf-8")
        mdns_start = extract_function_body(mdns, "void MdnsAnnouncer::start(")
        self.assertIn("(void)formatStaMacSuffix(mac_suffix, sizeof(mac_suffix));", mdns_start)
        self.assertIn('{"mac", mac_suffix},', mdns_start)

    def test_wifi_manager_tracks_provisioning_ap_client_associations(self):
        body = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::onWifiEvent(int32_t event_id, void *event_data)",
        )
        self.assertIn("WIFI_EVENT_AP_STACONNECTED", body)
        self.assertIn("WIFI_EVENT_AP_STADISCONNECTED", body)
        self.assertIn("provisioning_client_count_", body)

    def test_setup_hotspot_has_no_captive_portal(self):
        # No captive portal: a modern phone will not open a sign-in sheet for a portal without a
        # valid certificate, which a local setup hotspot cannot have. A phone opens the setup page
        # from the screen's QR code or the typed address.
        wifi_dir = ROOT_DIR / "components" / "wifi"
        for name in ("captive_dns_server.cpp", "captive_dns_server.h",
                     "captive_dns_response.cpp", "captive_dns_response.h"):
            with self.subTest(file=name):
                self.assertFalse((wifi_dir / name).exists())
        self.assertNotIn("CaptiveDns", self.wifi_manager_h)
        self.assertNotIn("captive_dns_", self.wifi_manager)
        self.assertNotIn("WIFI_CAPTIVE_DNS_FAILED",
                         (ROOT_DIR / "components" / "core" / "fault_codes.h").read_text(encoding="utf-8"))
        self.assertNotIn("wifi_captive_dns",
                         (wifi_dir / "manifest.yaml").read_text(encoding="utf-8"))
        self.assertFalse((ROOT_DIR / "components" / "http_api" / "captive_portal_policy.cpp").exists())
        self.assertNotIn("Captive", self.http_server)
        self.assertNotIn("captive", self.http_server.lower())

    def test_http_server_routes_have_no_legacy_gatekeeping_helpers(self):
        self.assertNotIn("applyWeb(", self.http_server)
        for signature in (
            "esp_err_t HttpServer::handleGetStatus(httpd_req_t *req)",
            "esp_err_t HttpServer::handleGetConfig(httpd_req_t *req)",
            "esp_err_t HttpServer::handleGetGateway(httpd_req_t *req)",
            "esp_err_t HttpServer::handlePostConfig(httpd_req_t *req)",
            "esp_err_t HttpServer::handlePostGateway(httpd_req_t *req)",
            "esp_err_t HttpServer::handlePostOta(httpd_req_t *req)",
            "esp_err_t HttpServer::handlePostReboot(httpd_req_t *req)",
            "static esp_err_t handleWebRoute(httpd_req_t *req)",
        ):
            body = extract_function_body(self.http_server, signature)
            self.assertNotIn("applyWeb", body)

    def test_http_server_status_and_config_endpoints_expose_provisioning_metadata(self):
        status_body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handleGetStatus(httpd_req_t *req)",
        )
        post_cfg_body = extract_function_body(
            self.http_server,
            "esp_err_t HttpServer::handlePostConfig(httpd_req_t *req)",
        )

        self.assertIn("sendGatewaySection(req, PMGateway::GatewaySection::STATUS)", status_body)
        self.assertIn("sendGatewaySection(req, PMGateway::GatewaySection::CONFIG)", self.http_server)
        self.assertNotIn('cJSON *web = cJSON_GetObjectItem(root, "web");', post_cfg_body)
        self.assertNotIn("Web credentials updated", post_cfg_body)

    def test_http_server_setup_hotspot_sends_its_entry_points_to_the_setup_page(self):
        config_body = extract_function_body(self.http_server, "static httpd_config_t makeHttpdConfig(")
        route_body = extract_function_body(
            self.http_server,
            "static esp_err_t handleWebRoute(httpd_req_t *req)",
        )
        self.assertIn("config.uri_match_fn = uri_match_wildcard_strip_query", config_body)
        self.assertIn('{"/*", HTTP_GET, handleWebRoute, RouteWhen::ALWAYS}', self.http_server)
        self.assertNotIn("/api/capport", self.http_server)
        self.assertIn("const bool setup_hotspot = isProvisioningAPActive();", route_body)
        self.assertIn("if (setup_hotspot && PMWebUI::redirectsToSetupPage(req->uri))", route_body)
        self.assertIn("sendRedirect(req, PMWebUI::SETUP_PAGE_URL)", route_body)

    def test_wifi_manager_validates_credentials_and_hostname(self):
        set_creds_body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::setCredentials(const char *ssid, const char *password,",
        )
        set_host_body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::setHostname(const char *hostname)",
        )
        load_body = extract_function_body(
            self.wifi_manager,
            "esp_err_t WiFiManager::loadCredentialsFromNVS()",
        )

        self.assertIn("PMCore::isValidWiFiSsid(ssid, false)", set_creds_body)
        self.assertIn("PMCore::isValidWiFiPassword(resolved_password, true)", set_creds_body)
        self.assertIn("PMCore::isValidDhcpHostname(hostname, true)", set_host_body)
        # The credential store is the only reader and writer of wifi_ssid / wifi_pass, with one
        # validated board-default fallback.
        self.assertIn("loadCurrentCredentials(", load_body)
        store = (ROOT_DIR / "components" / "wifi" / "wifi_credential_store.cpp").read_text(
            encoding="utf-8")
        current = extract_function_body(store, "CurrentCredentials loadCurrentCredentials(")
        self.assertIn("PMCore::isValidWiFiSsid(ssid, false)", current)
        self.assertIn("PMCore::isValidWiFiSsid(default_ssid, false)", current)
        self.assertIn("PMCore::isValidWiFiPassword(password, true)", current)
        ble = (ROOT_DIR / "components" / "bluetooth" / "setup_ble_service.cpp").read_text(
            encoding="utf-8")
        for path_text in (self.wifi_manager_parts, ble):
            self.assertNotIn("NVS_KEY_WIFI_SSID", path_text)
            self.assertNotIn("NVS_KEY_WIFI_PASS", path_text)
        self.assertIn("PMWifi::loadCurrentCredentials(cfg, ssid.data", ble)


class PoolTests(SystemSources, unittest.TestCase):
    """Pool clients, transport and the pool supervisor."""

    def test_pool_supervisor_owns_every_reconnect(self):
        # Retry, network, link-down and settings paths only wake the control task.
        for signature, event in (
            ("esp_err_t PoolController::onRetryAction(void *ctx)", "kEventRetry"),
            ("void PoolController::onNetworkChange(PMCore::NetworkConnectivityState state, void *ctx)",
             "kEventNetwork"),
            ("void PoolController::onLinkDown(void *ctx)", "kEventLinkDown"),
            ("void PoolController::requestReconnect(void *ctx)", "kEventConfig"),
        ):
            body = extract_function_body(self.pool_controller, signature)
            self.assertIn(f"signal({event})", body, msg=signature)
            self.assertNotIn("connectToPool(", body, msg=signature)
            self.assertNotIn("disconnect()", body, msg=signature)
        self.assertIn(
            "registerFaultActionHandler(PMCore::FaultAction::RETRY_POOL",
            self.pool_controller,
        )
        # The only connect call site is the supervisor's CONNECT command.
        self.assertEqual(self.pool_controller.count("connectToPool(settings.url"), 1)
        self.assertNotIn("connectToPool(", self.system_init)
        # The transport never reconnects by itself.
        self.assertNotIn("attemptReconnect", self.pool_transport)
        self.assertNotIn("reconnect_interval", self.pool_transport)

    def test_pool_faults_come_from_the_supervisor_only(self):
        # No gateway-side bridge raises connectivity faults any more: the pool
        # supervisor and the Wi-Fi manager publish their own.
        self.assertNotIn("updateConnectivityFaultBridge", self.device_gateway)
        self.assertNotIn("FaultCode::POOL_", self.device_gateway)
        self.assertNotIn("FaultCode::WIFI_", self.device_gateway)
        apply_body = extract_function_body(self.pool_controller, "void PoolController::applyFaults()")
        for code in (
            "POOL_DNS_FAILED", "POOL_CONNECT_FAILED", "POOL_TLS_FAILED", "POOL_AUTH_REJECTED",
            "POOL_HANDSHAKE_TIMEOUT", "POOL_PROTOCOL_ERROR", "POOL_ON_FALLBACK", "POOL_STALE_JOB",
            "POOL_NOT_CONFIGURED", "POOL_HIGH_REJECT_RATE", "POOL_NO_WORK_HASH_PAUSED",
        ):
            self.assertIn(f"PMCore::FaultCode::{code}", apply_body, msg=code)

    def test_extranonce2_rolls_through_one_helper(self):
        # One big-endian increment (stratum_work) for V1 and V2, and one V1 take, in
        # generateNextWork(); mining.notify dispatches through it, held until the worker is
        # authorized.
        sv2 = SV2_CLIENT.read_text(encoding="utf-8")
        for source in (self.stratum_client, sv2):
            self.assertNotRegex(source, re.compile(r"\+\+extranonce2?_counter_\["))
            self.assertIn("incrementBigEndianCounter(extranonce", source)
        self.assertIn("nextExtranonce2Locked(en2_snapshot, &en2_size)",
                      extract_function_body(self.stratum_client,
                                            "esp_err_t StratumClient::generateNextWork("))
        self.assertEqual(self.stratum_client.count("nextExtranonce2Locked(en2_snapshot"), 1)
        self.assertIn("generateNextWork(&work)",
                      extract_function_body(self.stratum_client,
                                            "void StratumClient::dispatchCurrentJob("))
        notify = extract_function_body(self.stratum_client,
                                       "void StratumClient::handleMiningNotify(")
        self.assertIn("parseNotifyParams(view, params, &job, s_coinb2_store[parse_slot], &clean_jobs)",
                      notify)
        self.assertIn("dispatchCurrentJob(clean_jobs || extranonce_changed)", notify)

    def test_bip320_version_rule_is_written_once_in_pool(self):
        # (base & ~mask) | ((bits << ctz(mask)) & mask) and the 0x1fffe000 mask live in
        # stratum_work; both clients and validateNonce use them.
        pool_dir = ROOT_DIR / "components" / "pool"
        ctz_sites = []
        for path in sorted(pool_dir.rglob("*.cpp")):
            text = path.read_text(encoding="utf-8")
            ctz_sites += [path.name for _ in re.finditer(r"__builtin_ctz\(", text)]
        self.assertEqual(ctz_sites, ["stratum_work.cpp"])
        work = (pool_dir / "stratum_work.cpp").read_text(encoding="utf-8")
        self.assertIn("__builtin_ctz(", extract_function_body(
            work, "uint32_t rolledVersionBits(uint16_t version_bits, uint32_t version_mask)"))
        sv2 = SV2_CLIENT.read_text(encoding="utf-8")
        # A share is packed with its own work's mask, which the coordinator copies into the result,
        # not the session's current one.
        self.assertIn("applyRolledVersionBits(base_version, result.version_bits, result.version_mask)",
                      sv2)
        self.assertIn("applyRolledVersionBits(work.version, version_bits, version_mask)", work)
        self.assertIn("const uint32_t vmask = result.version_mask;", self.stratum_client)
        self.assertIn("rolledVersionBits(result.version_bits, vmask)", self.stratum_client)
        self.assertIn("enriched.version_mask = work.version_mask;", extract_function_body(
            MINING_COORDINATOR.read_text(encoding="utf-8"), "void MiningCoordinator::submitShare("))
        self.assertIn("kBip320VersionRollingMask", self.stratum_client)
        self.assertNotIn('\\"1fffe000\\"', self.stratum_client)
        self.assertNotIn("kSv2VersionRollingMask", SV2_CLIENT_H.read_text(encoding="utf-8"))

    def test_difficulty_floor_search_is_written_once(self):
        # One binary search, instantiated for 32 and 64 bits.
        work = (ROOT_DIR / "components" / "pool" / "stratum_work.cpp").read_text(encoding="utf-8")
        self.assertEqual(work.count("while (low <= high)"), 1)
        self.assertNotIn("computeDifficultyFloorFromHash64", work)
        self.assertIn("computeDifficultyFloorFromHash<uint32_t>(hash)", work)
        self.assertIn("computeDifficultyFloorFromHash<uint64_t>(hash)", work)

    def test_stratum_response_dispatch_reads_the_request_ids_once(self):
        # HandleResponse() reads the four request ids under one mutex take and dispatches to one
        # helper per reply kind. What the replies do (suggested difficulty after authorize; a
        # suggest_difficulty reply, refused or acknowledged, is not a share) is tested in
        # test_stratum_client_errors.cpp.
        body = extract_function_body(
            self.stratum_client,
            "void StratumClient::handleResponse(int id, const PMHelpers::JsonView &view,",
        )
        self.assertIn("const RequestIds ids = snapshotRequestIds();", body)
        self.assertNotIn("xSemaphoreTake", body)
        order = [body.index(token) for token in (
            "handleErrorResponse(", "id == ids.configure", "id == ids.subscribe",
            "id == ids.authorize", "id == ids.suggest_difficulty", "handleShareResult(")]
        self.assertEqual(order, sorted(order))
        host_tests = (ROOT_DIR / "test" / "test_stratum_client_errors.cpp").read_text(
            encoding="utf-8")
        for name in ("authorize_sends_the_configured_suggested_difficulty",
                     "a_refused_suggested_difficulty_is_not_a_share_reject",
                     "an_acknowledged_suggested_difficulty_is_not_a_share"):
            self.assertIn(f"TEST({name})", host_tests)

    def test_connect_to_pool_applies_suggested_difficulty_to_asic_filter(self):
        body = extract_function_body(
            self.pool_controller,
            "esp_err_t PoolController::connectToPool(const char *pool_url, const char *pool_user,",
        )
        self.assertRegex(
            body,
            re.compile(r"mining->setHitDifficulty\s*\(\s*suggest_difficulty\s*\)"),
            msg="connectToPool() should align ASIC hit filter with configured suggested difficulty.",
        )

    def test_connectivity_notifier_supports_network_and_pool_subscriptions(self):
        self.assertIn("subscribeNetwork", self.connectivity_notifier)
        self.assertIn("subscribePool", self.connectivity_notifier)
        self.assertIn("publishNetworkState", self.connectivity_notifier)
        self.assertIn("publishPoolState", self.connectivity_notifier)

    def test_stratum_client_publishes_pool_connectivity_on_authorized_transitions(self):
        # Both clients' state machine is PoolClientBase's.
        body = extract_function_body(
            self.pool_client_base,
            "void PoolClientBase::setStateLocked(PoolState new_state)",
        )
        self.assertIn("state_ == PoolState::AUTHORIZED", body)
        self.assertIn("new_state == PoolState::AUTHORIZED", body)
        self.assertIn("publishPoolState", body)

    def test_pool_clients_share_one_session_lifecycle(self):
        # Connect, disconnect, state, failure, callbacks, statistics and link-down are written once,
        # in PoolClientBase; the clients keep framing, codecs and handshakes, and provide
        # resetSessionLocked/prepareConnectLocked.
        shared = ("connect(", "disconnect(", "isConnected(", "getState(", "lastFailure(",
                  "recordFailureLocked(", "endSession(", "setStateLocked(", "onLinkDown(",
                  "setWorkCallback(", "setDifficultyCallback(", "setShareResponseCallback(",
                  "getStatistics(")
        for cls_name, source_path, header_path in (
                ("StratumClient", STRATUM_CLIENT, STRATUM_CLIENT_H),
                ("Sv2Client", SV2_CLIENT, SV2_CLIENT_H)):
            source = source_path.read_text(encoding="utf-8")
            header = header_path.read_text(encoding="utf-8")
            self.assertIn(f"class {cls_name} final : public PoolClientBase", header)
            for name in shared:
                self.assertNotIn(f"{cls_name}::{name}", source, msg=f"{cls_name}::{name}")
            self.assertIn(f"void {cls_name}::resetSessionLocked()", source)
            self.assertIn(f"void {cls_name}::prepareConnectLocked(", source)
            # disconnect() reaches resetSessionLocked() through onLinkDown(), so each
            # client disconnects in its own destructor, not in the base's.
            self.assertIn("disconnect();", extract_function_body(source, f"{cls_name}::~{cls_name}()"))
        for name in shared:
            self.assertIn(f"PoolClientBase::{name}", self.pool_client_base, msg=name)
        self.assertNotIn("disconnect()", extract_function_body(
            self.pool_client_base, "PoolClientBase::~PoolClientBase()"))
        connect = extract_function_body(self.pool_client_base,
                                        "esp_err_t PoolClientBase::connect(const PoolConfig &config)")
        self.assertRegex(connect, re.compile(
            r"resetSessionLocked\(\);[\s\S]*prepareConnectLocked\(&transport_cfg\);[\s\S]*"
            r"setStateLocked\(PoolState::CONNECTING\);[\s\S]*xSemaphoreGive\(mutex_\);[\s\S]*"
            r"transport\.attach\(this, transport_cfg\)"))

    def test_create_mining_subscribes_to_connectivity_notifier(self):
        body = extract_function_body(
            self.system_init,
            "static esp_err_t createMining()",
        )
        self.assertIn("subscribeNetwork", body)
        self.assertIn("onNetworkConnectivityChange", body)
        self.assertIn("subscribePool", body)
        self.assertIn("onPoolConnectivityChange", body)

    def test_pool_controller_subscribes_to_network_notifier(self):
        body = extract_function_body(self.pool_controller, "esp_err_t PoolController::start()")
        self.assertIn("subscribeNetwork(onNetworkChange, this)", body)
        self.assertIn("s_pool_controller.start()", self.system_init)

    def test_pool_transport_error_counter_excludes_manual_disconnects(self):
        connect_body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::openLink()",
        )
        send_body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::sendAllLocked(const void *data, size_t len)",
        )
        receive_body = extract_function_body(
            self.pool_transport,
            "void PoolTransport::receiveLoop()",
        )
        disconnect_body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::close(PoolLinkDownReason reason)",
        )

        self.assertIn("recordTransportError();", connect_body)
        self.assertIn("stats_.transport_error_count++;", send_body)
        self.assertIn("ESP_LOGE(TAG, \"Receive error: %d\", received);", receive_body)
        self.assertIn("stats_.transport_error_count++;", receive_body)
        self.assertIn("Connection closed by pool", receive_body)
        self.assertNotIn("transport_error_count", disconnect_body)

    def test_pool_client_selection_follows_url_scheme(self):
        body = extract_function_body(
            self.pool_controller,
            "IPoolClient *PoolController::selectClient(PMCore::PoolUrlScheme scheme,",
        )
        self.assertIn("&v1_client_", body)
        self.assertIn("&ext_.sv2_client", body)
        # An unsupported scheme must return nullptr so connectToPool() can report
        # ESP_ERR_NOT_SUPPORTED and connectStratumPipeline() still tries the
        # fallback pool instead of leaving the miner idle.
        self.assertIn("return nullptr;", body)

        connect_body = extract_function_body(
            self.pool_controller,
            "esp_err_t PoolController::connectToPool(const char *pool_url, const char *pool_user,",
        )
        self.assertIn("return ESP_ERR_NOT_SUPPORTED;", connect_body)
        # Stratum V2 has no TLS mode; a board default must not wrap it in TLS.
        self.assertIn("if (force_tls && !is_stratum_v2)", connect_body)

    def test_system_init_sanitizes_pool_values_before_connection(self):
        resolve_body = extract_function_body(
            self.pool_controller,
            "bool resolvePoolCredentials(",
        )
        connect_body = extract_function_body(
            self.pool_controller,
            "esp_err_t PoolController::connectToPool(const char *pool_url, const char *pool_user,",
        )

        self.assertIn("PMCore::parseAndValidateStratumUrl(out_url", resolve_body)
        self.assertIn("PMCore::isValidPoolUsername(out_user)", resolve_body)
        self.assertIn("PMCore::doesPoolRequireAddressUsername(out_url)", resolve_body)
        self.assertIn("PMCore::isValidAddressWorkerUsername(out_user)", resolve_body)
        self.assertIn("PMCore::isValidPoolPassword(out_pass)", resolve_body)
        self.assertIn("PMCore::isValidPoolUsername(pool_user)", connect_body)
        self.assertIn("PMCore::doesPoolRequireAddressUsername(pool_url)", connect_body)
        self.assertIn("PMCore::isValidAddressWorkerUsername(pool_user)", connect_body)
        self.assertIn("PMCore::isValidPoolPassword(pool_pass)", connect_body)
        # connectToPool parses through PMCore directly (no local forwarder).
        self.assertIn("PMCore::parseAndValidatePoolUrl(pool_url, hostname, sizeof(hostname), &port,",
                      connect_body)
        self.assertNotIn("parsePoolUrl(", self.pool_controller)

    def test_tls_pool_connection_wires_cert_verify_flags_and_certificate_bundle(self):
        connect_body = extract_function_body(
            self.pool_controller,
            "esp_err_t PoolController::connectToPool(const char *pool_url, const char *pool_user,",
        )
        resolve_target_body = extract_function_body(
            self.pool_controller,
            "void PoolController::resolveTarget(PoolTarget target)",
        )
        socket_body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::openLink()",
        )

        self.assertIn("stratum_cfg.skip_cert_verify = skip_cert_verify;", connect_body)
        self.assertIn(
            "const PoolEndpointKeys &keys = primary ? POOL_PRIMARY_KEYS : POOL_FALLBACK_KEYS;",
            resolve_target_body)
        self.assertIn("cfg.getBool(keys.skip_cert_verify, &out.skip_cert_verify, false);",
                      resolve_target_body)
        self.assertIn("tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;", socket_body)
        self.assertIn("CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY", socket_body)
        # The bypass is built in so the per-pool flag works; verified stays the default because
        # skip_cert_verify defaults to false.
        sdkconfig_defaults = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        self.assertIn("CONFIG_ESP_TLS_INSECURE=y", sdkconfig_defaults)
        self.assertIn("CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY=y", sdkconfig_defaults)


class DisplayUiTests(SystemSources, unittest.TestCase):
    """Display, layout, templates, touch and pixel-LED UI wiring."""

    def test_create_display_uses_registry_factory_and_component_type(self):
        body = extract_function_body(driver_bringup_source(), "esp_err_t createDisplay(")

        self.assertRegex(
            body,
            re.compile(r"DisplayRegistry::instance\(\)\.createDriver"),
            msg="createDisplay() must construct display drivers via DisplayRegistry",
        )
        self.assertRegex(
            body,
            re.compile(r'registerComponent\("display",\s*driver(?:\s*,[\s\S]*?)?\)'),
            msg="createDisplay() must register display drivers under type 'display'",
        )
        # Displays register once: the second "physical_ui_output" entry only fed an unreachable
        # lookup fallback.
        self.assertNotIn("PHYSICAL_UI_OUTPUT_COMPONENT_TYPE", body)

    def test_create_physical_ui_inputs_wires_press_actions(self):
        body = button_inputs(self.system_init)
        self.assertIn("short_press_action", body)
        self.assertIn("long_press_action", body)
        self.assertIn("extra_long_press_action", body)
        router = BUTTON_ROUTER_CPP.read_text(encoding="utf-8")
        add_button = extract_function_body(router, "esp_err_t ButtonInputRouter::addButton(")
        # One mapping from the board entry to the device's Config, shared with the
        # production-test boot; the router only adds its handler.
        self.assertIn("GpioButtonInputDevice::configFromBoard(config, onButtonPress, &binding)",
                      add_button)
        button = (ROOT_DIR / "components" / "ui_devices" / "input" / "gpio_button"
                  / "gpio_button_input_device.cpp").read_text(encoding="utf-8")
        config_from_board = extract_function_body(
            button, "GpioButtonInputDevice::Config GpioButtonInputDevice::configFromBoard(")
        for field in ("long_press_ms", "extra_long_press_ms", "cfg.press_handler = press_handler;",
                      "cfg.press_handler_context = press_handler_context;"):
            self.assertIn(field, config_from_board)

    def test_physical_ui_button_press_dispatch_resolves_action_and_can_factory_reset(self):
        # The router decides (host-tested in test_touch_input_router.cpp); system_init binds the
        # factory reset request as its hook.
        router = BUTTON_ROUTER_CPP.read_text(encoding="utf-8")
        press_body = extract_function_body(router, "void ButtonInputRouter::routeButtonPress(")
        self.assertIn("action = binding.extra_long_press_action", press_body)
        self.assertIn("action = binding.long_press_action", press_body)
        self.assertIn("action = binding.short_press_action", press_body)
        self.assertIn("BoardConfig::PhysicalUiInputAction::FactoryReset", press_body)
        self.assertIn("hooks_.request_factory_reset()", press_body)
        create = button_inputs(self.system_init)
        self.assertIn(".request_factory_reset = []() { (void)PMCore::FactoryReset::instance().request(); }",
                      create)
        self.assertNotIn("execute()", create)
        self.assertIn("BoardConfig::PhysicalUiInputAction::NextScreen", press_body)
        self.assertIn("BoardConfig::PhysicalUiInputAction::PreviousScreen", press_body)
        self.assertIn("requestNextScreen()", press_body)
        self.assertIn("requestPreviousScreen()", press_body)


class GatewayTests(SystemSources, unittest.TestCase):
    """Device gateway: status/config JSON, settings apply and network services."""

    # The Bitcube screen's supplemental services (BTC market, timezone, wall clock), split by what
    # each pin guards.

    def test_a_board_shown_as_another_reports_its_public_name_and_keeps_its_ota_token(self):
        # A board may be shown as another one (board.public_name); the OTA board lock still
        # needs its own token, so board_ota_id and esp_app_desc's version keep it.
        status_json = (ROOT_DIR / "components" / "gateway" / "gateway_status_json.cpp").read_text(encoding="utf-8")
        identity = extract_function_body(status_json, "static void appendBoardIdentityJson(cJSON *root)")
        self.assertIn("has_public_name ? board_info->public_name : board_info->name", identity)
        self.assertIn('cJSON_AddStringToObject(root, "board_ota_id", board_info->ota_id);', identity)
        mdns_start = extract_function_body(MDNS_ANNOUNCER.read_text(encoding="utf-8"),
                                           "void MdnsAnnouncer::start(")
        self.assertIn("board_id = board->public_name;", mdns_start)
        self.assertIn("shown_as_another_board ? std::strchr(version, '@') : nullptr", mdns_start)
        ota_manager = (ROOT_DIR / "components" / "ota" / "ota_manager.cpp").read_text(encoding="utf-8")
        self.assertIn("gate_.reset((board_info != nullptr) ? board_info->ota_id : nullptr);", ota_manager)
        self.assertNotIn("public_name", ota_manager)

    def test_network_services_start_from_network_up_timer(self):
        start_body = extract_function_body(self.device_gateway, "esp_err_t DeviceGateway::start()")
        stop_body = extract_function_body(self.device_gateway, "esp_err_t DeviceGateway::stop()")
        self.assertIn("wallClockSyncInit", start_body)
        self.assertIn("network_services_.start(context_.wifi(), context_.extension())", start_body)
        self.assertIn("network_services_.stop();", stop_body)
        # The network-up start and the hotspot stop are NetworkServicesStarter's.
        gateway_start_body = start_body
        start_body = extract_function_body(self.device_gateway,
                                           "esp_err_t NetworkServicesStarter::start(")
        starter_stop_body = extract_function_body(self.device_gateway,
                                                  "void NetworkServicesStarter::stop(")
        self.assertNotIn("timezoneServiceInit", gateway_start_body)
        self.assertNotIn("btcMarketStatusInit", gateway_start_body)

        # Timezone detection needs internet, so it is started from a network-up callback rather than
        # at boot: internal stacks held through SoftAP provisioning break the provisioning portal
        # once Bluetooth is also enabled. start() must wire the subscription, and the callback must
        # be the thing that starts the services.
        self.assertNotIn("timezoneServiceInit", start_body)
        self.assertNotIn("btcMarketStatusInit", start_body)
        self.assertIn("subscribeNetwork", start_body)
        self.assertIn("xTimerCreateStatic", start_body)

        # The UP event only *arms* a timer. Starting the tasks inline fires while
        # the provisioning SoftAP is still up alongside the new STA link, where the
        # largest free internal block can be smaller than a task stack. The first attempt must be delayed, and a
        # failed attempt must be retried rather than lost.
        armed_body = extract_function_body(
            self.device_gateway,
            "void NetworkServicesStarter::onNetworkUpStartServices(",
        )
        self.assertIn("NetworkConnectivityState::UP", armed_body)
        self.assertIn("xTimerStart", armed_body)
        self.assertNotIn("timezoneServiceInit", armed_body)
        self.assertNotIn("btcMarketStatusInit", armed_body)

        retry_body = extract_function_body(
            self.device_gateway, "void NetworkServicesStarter::networkServicesTimerCb("
        )
        self.assertIn("timezoneServiceInit", retry_body)
        self.assertIn("self.extension_->startNetworkServices()", retry_body)
        self.assertIn("xTimerStart", retry_body)
        self.assertIn("kNetworkServiceMaxAttempts", retry_body)
        self.assertIn("wallClockSyncShutdown", stop_body)
        self.assertIn("timezoneServiceShutdown", starter_stop_body)
        self.assertIn("extension_->stopNetworkServices()", starter_stop_body)
    def test_setup_hotspot_stops_the_network_services(self):
        # A setup hotspot (fallback or on request) stops both again, so BLE setup
        # gets their 24 KB of internal stacks back; the network-up path restarts
        # them. The hook runs on the Wi-Fi timer task, so it only shuts down.
        start_body = extract_function_body(self.device_gateway,
                                           "esp_err_t NetworkServicesStarter::start(")
        self.assertIn("setSetupHotspotListener(&onSetupHotspotOpened", start_body)
        hotspot_body = extract_function_body(
            self.device_gateway, "void NetworkServicesStarter::onSetupHotspotOpened("
        )
        self.assertIn("timezoneServiceShutdown", hotspot_body)
        self.assertIn("self.extension_->stopNetworkServices()", hotspot_body)
        self.assertIn("xTimerStop", hotspot_body)
        self.assertNotIn("Init()", hotspot_body)

    def test_network_service_tasks_free_their_caps_stack(self):
        # Restartable: each task clears its own handle before freeing its caps
        # stack, or Init would trust a task that already exited.
        tz = (ROOT_DIR / "components" / "gateway" / "timezone_service.cpp").read_text(encoding="utf-8")
        self.assertRegex(tz, r"service_task_ = nullptr;\s*PMHelpers::deleteTaskWithDomain")
    def test_gateway_builds_the_network_services(self):
        self.assertIn("wall_clock_sync.cpp", self.gateway_cmake)
        self.assertIn("timezone_service.cpp", self.gateway_cmake)
        self.assertIn("esp_http_client", self.gateway_cmake)

    def test_wall_clock_sync_starts_sntp_on_network_up(self):
        time_sync = (ROOT_DIR / "components" / "gateway" / "wall_clock_sync.cpp").read_text(
            encoding="utf-8"
        )
        self.assertIn("0.pool.ntp.org", time_sync)
        self.assertIn("3.pool.ntp.org", time_sync)
        self.assertIn("esp_sntp_init", time_sync)
        self.assertIn("boardHasWifiSupport", time_sync)
        self.assertNotIn("isMarketWanted", time_sync)
        self.assertIn("ConnectivityNotifier::instance().subscribeNetwork", time_sync)

    def test_https_clients_use_dynamic_external_tls_buffers(self):
        sdkconfig_defaults = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        self.assertIn("CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y", sdkconfig_defaults)
        self.assertIn("CONFIG_MBEDTLS_DYNAMIC_BUFFER=y", sdkconfig_defaults)
        self.assertIn("CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384", sdkconfig_defaults)
        self.assertIn("CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=2048", sdkconfig_defaults)
        self.assertIn("CONFIG_MBEDTLS_HARDWARE_AES=n", sdkconfig_defaults)
        self.assertIn("CONFIG_MBEDTLS_HARDWARE_SHA=n", sdkconfig_defaults)

    def test_certificate_bundle_accepts_a_root_sent_cross_signed(self):
        # Some servers send GTS Root R4 signed by GlobalSign Root CA, which the bundle does not
        # hold; without this their handshakes fail.
        sdkconfig_defaults = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        self.assertIn("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY=y", sdkconfig_defaults)

    def test_trim_availability_tracks_driver_support(self):
        # Trim availability comes from the primary control driver's own hasVoltageTrim() answer
        # (derived from getVoltageTrimStepsRange), not from a platform-name list the drivers could
        # drift away from. The per-driver answers are pinned in the driver host suites.
        gateway = self.device_gateway
        body = extract_function_body(gateway, "bool boardHasVrTrimSupport(")
        self.assertIn("hasVoltageTrim()", body)
        self.assertNotIn("strcmp", body)
        for platform in ("sic450", "tps53679", "tps53647", "ds4412"):
            self.assertNotIn(platform, body)
        self.assertIn(
            'cJSON_AddBoolToObject(availability, "mining_trim", boardHasVrTrimSupport(ctx))',
            gateway,
        )

    def test_vr_frequency_availability_tracks_driver_support(self):
        # Mining_vr_frequency was "the board has a VR", so bitaxe_gamma (TPS546D24A) offered a
        # control their regulator refuses. It now asks the primary control VR, like trim and slew.
        gateway = self.device_gateway
        body = extract_function_body(gateway, "bool boardHasVrFrequencySupport(")
        self.assertIn("ctx.primaryVoltageControlVr()", body)
        self.assertIn("hasSwitchingFrequencyControl()", body)
        self.assertIn(
            'cJSON_AddBoolToObject(availability, "mining_vr_frequency", boardHasVrFrequencySupport(ctx))',
            gateway,
        )

    def test_gateway_status_json_sections_keep_their_field_order(self):
        # PopulateStatusJson is one helper per section. The order of the calls is the order of the
        # fields in GET /api/status, which the dashboards and the apps read (external contract).
        gateway = self.device_gateway

        def body(signature):
            return extract_function_body(gateway, signature)

        def noinline_body(name):
            return extract_function_body(gateway, re.compile(
                r"static __attribute__\(\(noinline\)\) void\s+" + name + r"\("))

        self._assert_calls_in_order(body("void GatewayStatusJson::populateStatusJson("), (
            "appendBoardIdentityJson(root);",
            'cJSON_AddNumberToObject(root, "uptime_s"',
            "appendSystemStatusJson(ctx, root);",
            "appendAvailabilityStatusJson(root, coordinator, thermal, stratum_client, wifi);",
            "appendMiningStatusJson(ctx, metrics, root, coordinator, thermal);",
            "appendThermalStatusJson(root, thermal);",
            "appendPoolStatusJson(ctx, root, coordinator, stratum_client);",
            "appendWifiStatusJson(root, wifi);",
            "appendSupplementalStatusJson(ctx, root);",
        ))
        self._assert_calls_in_order(
            noinline_body("appendSystemStatusJson"), (
                'cJSON_AddNumberToObject(sys, "free_heap"',
                "appendInternalHeapStatusJson(sys);",
                'cJSON_AddStringToObject(sys, "sdk_version"',
                "appendBootRecordJson(sys);",
                "appendFirmwareStatusJson(ctx, sys);",
                '"flash_size_mb"',
                '"psram_size_mb"',
            ))
        self._assert_calls_in_order(
            noinline_body("appendMiningStatusJson"), (
                "appendMiningCountersJson(metrics, mining, coordinator);",
                "appendAsicStatusJson(ctx, mining, coordinator, thermal);",
                "appendVrStatusJson(ctx, metrics, mining, coordinator);",
                'cJSON_AddNullToObject(mining, "efficiency_j_th");',
            ))
        self._assert_calls_in_order(body("static void appendAsicStatusJson("), (
            "appendAsicStatusArray(mining, asic_comps, coordinator, asic_zone_temp_c);",
            "appendChipStatusArray(mining, asic_comps, asic_zone_temp_c, asic_rail_per_asic_v);",
            'cJSON_AddNumberToObject(mining, "frequency", first_asic->getFrequency());',
        ))
        self._assert_calls_in_order(
            noinline_body("appendPoolStatusJson"), (
                '"connected", pool_connected',
                '"fallback_active"',
                "appendPoolSupervisorStatusJson(ctx, pool_json);",
                '"difficulty", pool_difficulty',
                "appendPoolIdentityStatusJson(ctx, pool_json);",
                "appendPoolShareStatusJson(pool_json, coordinator);",
                "appendPoolClientStatusJson(pool_json, stratum_client);",
            ))
        # Both client snapshots are taken before either is written.
        self._assert_calls_in_order(body("static void appendPoolClientStatusJson("), (
            "stratum_client->getTelemetry(&telemetry)",
            "stratum_client->getStatistics(&pool_stats)",
            "appendPoolTelemetryJson(pool_json, have_telemetry, telemetry);",
            "appendPoolStatisticsJson(pool_json, have_stats, pool_stats);",
        ))
        self._assert_calls_in_order(
            noinline_body("appendWifiStatusJson"), (
                '"reconnect_count"',
                "appendWifiNamesJson(wifi_json, wifi);",
                "appendWifiLinkStatusJson(wifi_json, wifi);",
                "appendSetupHotspotStatusJson(wifi_json, wifi);",
                "appendProvisioningApStatusJson(wifi_json, wifi);",
                "appendStationAddressJson(wifi_json, wifi);",
            ))

    def test_gateway_config_json_sections_keep_their_field_order(self):
        # PopulateConfigJson is one helper per section. The order of the calls is the order of the
        # fields in GET /api/config (external contract).
        gateway = self.device_gateway

        def body(signature):
            return extract_function_body(gateway, signature)

        self._assert_calls_in_order(extract_function_body(
                gateway, "void GatewayConfigJson::populateConfigJson("), (
            "appendConfigAvailabilityJson(ctx, root);",
            "appendPoolConfigJson(root, cfg);",
            "appendWifiConfigJson(root, cfg);",
            "ctx.extension().appendConfig(root, cfg);",
            "appendTimeConfigJson(root);",
            "appendPowerDomainConfigJson(root, cfg);",
            "appendMiningConfigJson(ctx, root, cfg);",
            "appendThermalConfigJson(ctx, root, cfg);",
            "appendSystemConfigJson(ctx, root, cfg);",
        ))
        # One endpoint helper, primary first, then the fallback object.
        self._assert_calls_in_order(body("static void appendPoolConfigJson("), (
            "appendPoolEndpointJson(pool, cfg, PMPool::POOL_PRIMARY_KEYS,",
            'cJSON *fallback = cJSON_AddObjectToObject(pool, "fallback");',
            "appendPoolEndpointJson(fallback, cfg, PMPool::POOL_FALLBACK_KEYS,",
        ))
        self._assert_calls_in_order(body("static void appendPoolEndpointJson("), (
            'cJSON_AddStringToObject(endpoint, "url", url);',
            'cJSON_AddStringToObject(endpoint, "username", user);',
            'cJSON_AddBoolToObject(endpoint, "password_set", pass[0] != \'\\0\');',
            'cJSON_AddBoolToObject(endpoint, "use_tls", use_tls);',
            'cJSON_AddBoolToObject(endpoint, "skip_cert_verify", skip_cert_verify);',
            'cJSON_AddNumberToObject(endpoint, "suggest_difficulty", suggest_difficulty);',
        ))
        self._assert_calls_in_order(body("static void appendMiningConfigJson("), (
            "appendMiningModeConfigJson(mining, cfg);",
            "appendAsicConfigJson(mining, cfg);",
            "appendVrConfigJson(ctx, mining, cfg);",
        ))
        self._assert_calls_in_order(body("static void appendVrConfigJson("), (
            "appendTrimStepsConfigJson(ctx, mining, cfg, primary_vr_cfg);",
            '"asic_init_mask"',
            'cJSON_AddNumberToObject(mining, "voltage",',
            "appendVrSwitchingFrequencyJson(ctx, mining, cfg, primary_vr_cfg, vr_comps);",
            "appendVrSlewRateJson(mining, cfg, primary_vr_cfg, vr_comps);",
            "appendVrConfigArray(mining);",
            '"min_voltage"',
            '"max_voltage"',
            "appendTrimStepsRangeJson(mining, vr_comps);",
        ))
        self._assert_calls_in_order(body("static void appendThermalConfigJson("), (
            "PMGateway::addFanSpeedJson(thermal_json, fan_min_speed, fan_max_speed);",
            '"pid_kd", pid_kd',
            "appendZoneThresholdConfigJson(thermal_json, thermal, cfg);",
        ))

    def test_gateway_parts_own_their_state(self):
        # DeviceGateway owns its parts by value and hands each the GatewayContext it binds; no part
        # keeps the bound components in a file global.
        gateway_dir = ROOT_DIR / "components" / "gateway"
        header = self.device_gateway_header
        context_h = (gateway_dir / "gateway_context.h").read_text(encoding="utf-8")
        code = scrub_comments_and_literals(self.device_gateway)
        # One deps struct, copied once; bind() is the instance's.
        for gone in ("BoundDeps", "s_deps", "boardHasTouchInput", "boardHasTouchSensitivity"):
            with self.subTest(gone=gone):
                self.assertIsNone(re.search(rf"\b{gone}\b", code))
                self.assertIsNone(re.search(rf"\b{gone}\b", scrub_comments_and_literals(header)))
        self.assertIn("struct GatewayDeps", context_h)
        self.assertNotIn("struct GatewayDeps", header)
        self.assertIn("    GatewayContext context_;", header)
        self.assertIn("    esp_err_t bind(const GatewayDeps &deps);", header)
        self.assertIn("    void bindOta(PMOta::OtaManager *ota);", header)
        self.assertIn("context_.bind(deps);",
                      extract_function_body(self.device_gateway, "esp_err_t DeviceGateway::bind("))
        bind = extract_function_body(self.system_init, "static esp_err_t bindGatewayDeps()")
        self.assertIn("s_device_gateway->bind(deps);", bind)
        # The metrics sampler: its task, lock, rings and display means are its members.
        self.assertIn("    GatewayMetricsSampler metrics_{context_};", header)
        gateway_cpp = scrub_comments_and_literals(DEVICE_GATEWAY.read_text(encoding="utf-8"))
        for gone in ("s_metrics_task", "s_metrics_mutex", "g_metrics_ring", "g_hashrate_history",
                     "g_hashrate_averager", "g_power_averager", "s_display_avg_mux",
                     "collectMetricsSample", "metricsSamplerTask"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        for member in ("return metrics_.start();", "metrics_.stop();"):
            self.assertIn(member, gateway_cpp)
        for gone in ("copyString", "formatHashrateText", "resolveStartupPhase",
                     "populateFaultDisplayStatus", "kPersonalBestLedMs"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        # The status JSON and GET /api/faults.
        self.assertIn("    GatewayStatusJson status_json_{context_, metrics_};", header)
        self.assertIn("status_json_.populateStatusJson(status_json);",
                      extract_function_body(gateway_cpp, "esp_err_t DeviceGateway::buildUnifiedJson("))
        self.assertEqual(
            extract_function_body(gateway_cpp, "esp_err_t DeviceGateway::buildFaultsJson(").strip(),
            "return status_json_.buildFaultsJson(out_json);")
        for gone in ("appendSystemStatusJson", "appendFaultHealthJson", "s_fault_json_scratch",
                     "asicStatusToString", "primaryVrPerAsicVolts"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        # The config JSON.
        self.assertIn("    GatewayConfigJson config_json_{context_};", header)
        self.assertIn("config_json_.populateConfigJson(config_json, cfg);",
                      extract_function_body(gateway_cpp, "esp_err_t DeviceGateway::buildUnifiedJson("))
        for gone in ("appendConfigAvailabilityJson", "appendVrConfigJson", "kNvsKeyAsicFrequency",
                     "urlImpliesTls"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        # The validator.
        self.assertIn("    GatewayConfigValidator validator_{context_};", header)
        for gone in ("validateUnifiedJsonRequest(context_", "validatePoolUrlNode", "ProjectedZone",
                     "s_validate_touch_status", "validateTouchRequest"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        # The applier, and the deferred Wi-Fi reconnect it schedules after the response.
        self.assertIn("    GatewayConfigApplier applier_{context_};", header)
        for gone in ("ApplySession", "applyWifiSection", "applied_sections_",
                     "g_wifi_reconnect_task", "deferredWifiReconnectTask"):
            with self.subTest(gone=gone):
                self.assertNotIn(gone, gateway_cpp)
        applier_cpp = (gateway_dir / "gateway_config_applier.cpp").read_text(encoding="utf-8")
        self.assertRegex(applier_cpp, r"INTERNAL_STACK_BSS_ATTR StackType_t\s+"
                                      r"GatewayConfigApplier::wifi_reconnect_task_stack_\[")
        self.assertIn('xTaskCreateStatic(\n        deferredWifiReconnectTask, "wifi_reconnect_api", '
                      'kWifiReconnectTaskStackBytes,', applier_cpp.replace("\r\n", "\n"))
        self.assertIn("return applier_.scheduleWifiReconnect();", extract_function_body(
            gateway_cpp, "esp_err_t DeviceGateway::runPostResponseActions("))
        # The network services starter; its callbacks get the starter, not a global.
        self.assertIn("    NetworkServicesStarter network_services_;", header)
        starter_cpp = (gateway_dir / "network_services_starter.cpp").read_text(encoding="utf-8")
        self.assertIn("this, networkServicesTimerCb, &network_services_timer_storage_)", starter_cpp)
        self.assertIn("subscribeNetwork(\n            onNetworkUpStartServices, this);",
                      starter_cpp.replace("\r\n", "\n"))
        self.assertIn("setSetupHotspotListener(&onSetupHotspotOpened, this);", starter_cpp)
        # What is left at file scope in device_gateway.cpp: the log tag and the body parse
        # applyUnifiedJson inlines.
        file_statics = sorted(re.findall(r"^static [^;(=]*?\b(\w+)\s*(?:=|\(|;)", gateway_cpp, re.M))
        self.assertEqual(file_statics, ["TAG", "parseConfigRoot"])

    def test_gateway_component_collects_wifi_and_pool_status(self):
        self.assertIn('cJSON_AddObjectToObject(root, "wifi")', self.device_gateway)
        self.assertIn('"hostname"', self.device_gateway)
        self.assertIn('"mac"', self.device_gateway)
        self.assertIn('"gateway"', self.device_gateway)
        self.assertIn('"dns"', self.device_gateway)
        self.assertIn('cJSON_AddObjectToObject(root, "pool")', self.device_gateway)
        self.assertIn('cJSON_AddStringToObject(wifi_json, "mode", "provisioning_ap")', self.device_gateway)
        self.assertIn('cJSON_AddBoolToObject(pool_json, "connected", pool_connected)', self.device_gateway)
        self.assertIn('"fallback_active"', self.device_gateway)
        self.assertIn('"difficulty"', self.device_gateway)
        self.assertIn('cJSON_AddStringToObject(pool_json, "url", pool_url)', self.device_gateway)
        self.assertIn('cJSON_AddStringToObject(pool_json, "username", pool_username)', self.device_gateway)
        self.assertIn('cJSON_AddStringToObject(pool_json, "worker", pool_worker)', self.device_gateway)
        # Primary and fallback share one endpoint helper per direction, given that pool's keys
        # (PMPool::POOL_PRIMARY_KEYS / POOL_FALLBACK_KEYS).
        self.assertIn('cJSON_AddNumberToObject(endpoint, "suggest_difficulty", suggest_difficulty)',
                      self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(endpoint, "suggest_difficulty")', self.device_gateway)
        self.assertIn('cJSON_AddObjectToObject(pool, "fallback")', self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(pool, "fallback")', self.device_gateway)
        pool_keys = (ROOT_DIR / "components" / "pool" / "pool_nvs_keys.h").read_text(encoding="utf-8")
        pool_keys = re.sub(r"\s+", " ", pool_keys)
        self.assertIn(
            "POOL_FALLBACK_KEYS = { NVS_KEY_POOL_FALLBACK_URL, NVS_KEY_POOL_FALLBACK_USER, "
            "NVS_KEY_POOL_FALLBACK_PASS, NVS_KEY_POOL_FALLBACK_SUGGEST_DIFFICULTY, "
            "NVS_KEY_POOL_FALLBACK_SKIP_CERT_VERIFY};", pool_keys)
        self.assertIn(
            "POOL_PRIMARY_KEYS = { NVS_KEY_POOL_URL, NVS_KEY_POOL_USER, NVS_KEY_POOL_PASS, "
            "NVS_KEY_POOL_SUGGEST_DIFFICULTY, NVS_KEY_POOL_SKIP_CERT_VERIFY};", pool_keys)
        endpoint_apply = re.sub(r"\s+", " ", extract_function_body(
            self.device_gateway, "static bool applyPoolEndpoint("))
        for call in ("cfg.setString(keys.url, url->valuestring)",
                     "cfg.setString(keys.user, user->valuestring)",
                     "cfg.setString(keys.pass, pass->valuestring)",
                     "cfg.setUint32(keys.suggest_difficulty, sdiff)",
                     "cfg.setBool(keys.skip_cert_verify, cJSON_IsTrue(skip_cert_verify))"):
            self.assertIn(call, endpoint_apply)
        pool_apply = re.sub(r"\s+", " ", extract_function_body(
            self.device_gateway, "static void applyPoolSection("))
        self.assertIn("applyPoolEndpoint(pool, PMPool::POOL_PRIMARY_KEYS, cfg, session)", pool_apply)
        self.assertIn("applyPoolEndpoint(fallback, PMPool::POOL_FALLBACK_KEYS, cfg, session)",
                      pool_apply)
        self.assertIn('cJSON_AddNumberToObject(pool_json, "shares_accepted", pool_shares_accepted)', self.device_gateway)
        self.assertIn('cJSON_AddNumberToObject(pool_json, "shares_rejected", pool_shares_rejected)', self.device_gateway)
        self.assertIn('cJSON_AddNullToObject(pool_json, "shares_stale")', self.device_gateway)
        self.assertIn('cJSON_AddNumberToObject(pool_json, "shares_stale", pool_shares_stale)',
                      self.device_gateway)
        self.assertIn('cJSON_AddNumberToObject(pool_json, "next_retry_s"', self.device_gateway)
        self.assertIn('"active"', self.device_gateway)
        # url/username/worker name the pool in use, not always the primary.
        self.assertIn("resolveActivePoolIdentity(ctx, pool_url", self.device_gateway)
        self.assertNotIn("resolvePrimaryPoolIdentity", self.device_gateway)
        self.assertIn('"last_share_age_s"', self.device_gateway)
        self.assertIn('"latency_ms"', self.device_gateway)
        self.assertIn('"accept_rate_pct"', self.device_gateway)
        self.assertIn('"efficiency_j_th"', self.device_gateway)
        self.assertIn('"best_diff_session"', self.device_gateway)
        self.assertIn('"best_difficulty_lifetime"', self.device_gateway)
        self.assertIn('"hashrate_hs"', self.device_gateway)
        self.assertIn('"accepted"', self.device_gateway)
        self.assertIn('"rejected"', self.device_gateway)
        self.assertIn('"error_pct"', self.device_gateway)
        self.assertIn('"status"', self.device_gateway)
        self.assertIn('"firmware_version"', self.device_gateway)
        self.assertIn('"sdk_version"', self.device_gateway)
        self.assertIn('"build_date"', self.device_gateway)
        self.assertIn('"flash_size_mb"', self.device_gateway)
        self.assertIn('"psram_size_mb"', self.device_gateway)
        self.assertIn('cJSON_AddStringToObject(wifi, "hostname",', self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(wifi, "hostname")', self.device_gateway)
        self.assertIn('cJSON_AddObjectToObject(root, "power_domain")', self.device_gateway)
        self.assertIn('"requested_voltage_mv"', self.device_gateway)
        self.assertIn('"requested_current_ma"', self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(config_root, "power_domain")', self.device_gateway)
        gateway_args = re.sub(r"(\(|,)\s+", r"\1", self.device_gateway)
        self.assertIn("cfg.setUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_VOLTAGE_MV", gateway_args)
        self.assertIn("cfg.setUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_CURRENT_MA", gateway_args)
        self.assertIn('cJSON_AddObjectToObject(thermal_json, "asic")', self.device_gateway)
        self.assertIn('cJSON_AddObjectToObject(thermal_json, "voltage_regulator")',
                      self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(thermal_json, "asic")', self.device_gateway)
        self.assertIn('cJSON_GetObjectItem(thermal_json, "voltage_regulator")',
                      self.device_gateway)
        # The zone-object apply is a named helper.
        thermal_apply = extract_function_body(self.device_gateway,
                                              "static esp_err_t applyThermalSection(")
        self.assertIn('applyZoneObjectUpdate("asic", asic_zone_json, thermal, cfg, session)',
                      thermal_apply)
        self.assertIn(
            'applyZoneObjectUpdate("voltage_regulator", vr_zone_json, thermal, cfg, session)',
            thermal_apply)
        self.assertIn('cJSON_AddNumberToObject(root, "schema_version", 2)', self.device_gateway)

    def test_gateway_component_builds_metrics_timeseries(self):
        self.assertIn("esp_err_t DeviceGateway::buildMetricsJson(char **out_json) const",
                      self.device_gateway)
        self.assertIn('"sample_interval_ms"', self.device_gateway)
        self.assertIn('"sample_count"', self.device_gateway)
        self.assertIn('"hashrate_realtime_hs"', self.device_gateway)
        self.assertIn('"hashrate_10m_hs"', self.device_gateway)
        self.assertIn('"pool_tcp_errors"', self.device_gateway)
        self.assertIn('"wifi_rssi_dbm"', self.device_gateway)
        self.assertIn('stats.transport_error_count - metrics_last_pool_tcp_error_count_',
                      re.sub(r"\s+", " ", self.device_gateway))
        self.assertIn('metrics_has_pool_tcp_error_baseline_', self.device_gateway)
        self.assertIn('"power_w"', self.device_gateway)
        self.assertIn('"vr_temp_c"', self.device_gateway)
        self.assertIn('"fan_percent"', self.device_gateway)
        self.assertIn('"fan_series_count"', self.device_gateway)
        self.assertIn('"fan_rpm%lu"', self.device_gateway)
        self.assertIn('"temp_asic%lu_c"', self.device_gateway)

    def test_gateway_validates_pool_and_wifi_external_strings_before_persist(self):
        self.assertIn("validatePoolUrlNode(url, names.url, true, out_result)", self.device_gateway)
        self.assertIn("validatePoolUsernameNode(user, names.username, false, effective_url",
                      self.device_gateway)
        self.assertIn("validatePoolPasswordNode(pass, names.password, out_result)",
                      self.device_gateway)
        flat_gateway = re.sub(r"\s+", " ", self.device_gateway)
        self.assertIn('kPrimaryPoolFieldNames = { "pool.url", "pool.username", "pool.password", '
                      '"pool.suggest_difficulty", "pool.skip_cert_verify"};', flat_gateway)
        self.assertIn('kFallbackPoolFieldNames = { "pool.fallback.url", "pool.fallback.username", '
                      '"pool.fallback.password", "pool.fallback.suggest_difficulty", '
                      '"pool.fallback.skip_cert_verify"};', flat_gateway)
        self.assertIn("expected <bitcoin_address>.<worker>", self.device_gateway)
        self.assertIn("validateWiFiSsidNode(ssid, \"wifi.ssid\", false, out_result)",
                      self.device_gateway)
        self.assertIn("validateWiFiHostnameNode(hostname, \"wifi.hostname\", true, out_result)",
                      self.device_gateway)
        self.assertIn("validateOptionalUint32Node(suggest_difficulty, names.suggest_difficulty",
                      self.device_gateway)
        self.assertIn("pool.fallback must be an object", self.device_gateway)

    def test_gateway_validates_entire_request_before_mutating_state(self):
        validate_body = extract_function_body(
            self.device_gateway,
            "esp_err_t GatewayConfigValidator::validateUnifiedJsonRequest(",
        )
        apply_body = extract_function_body(
            self.device_gateway,
            "esp_err_t DeviceGateway::applyUnifiedJson(",
        )

        validate_call_pos = apply_body.find(
            "validator_.validateUnifiedJsonRequest(config_root, cfg, out_result)"
        )
        # The apply phase runs after the validator, in its own function, one helper per section, in
        # this order. The writes live in the helpers.
        apply_phase_call_pos = apply_body.find(
            "applier_.applyValidatedSections(*this, root, config_root, cfg, out_result)")
        runner_body = extract_function_body(self.device_gateway,
                                            "esp_err_t GatewayConfigApplier::applyValidatedSections(")
        section_helpers = (
            ("wifi", "static esp_err_t applyWifiSection("),
            ("time", "static esp_err_t applyTimeSection("),
            ("pool", "static void applyPoolSection("),
            ("power_domain", "static void applyPowerDomainSection("),
            ("mining", "static esp_err_t applyMiningSection("),
            ("thermal", "static esp_err_t applyThermalSection("),
            ("system", "static void applySystemSection("),
        )
        call_positions = []
        for section, signature in section_helpers:
            name = signature.split(" ")[-1]
            ctx_arg = "ctx, " if section in ("wifi", "thermal") else ""
            call = f'{name}{ctx_arg}cJSON_GetObjectItem(config_root, "{section}")'
            with self.subTest(section=section):
                self.assertIn(call, runner_body)
            call_positions.append(runner_body.find(call))
        self.assertEqual(call_positions, sorted(call_positions))
        extension_pos = runner_body.find("ctx.extension().apply(config_root, cfg, session)")
        self.assertLess(call_positions[0], extension_pos)
        self.assertLess(extension_pos, call_positions[1])
        self.assertIn("return session.finish(power_domain_update_seen);", runner_body)
        pool_body = extract_function_body(self.device_gateway, "static void applyPoolSection(")
        wifi_body = extract_function_body(self.device_gateway, "static esp_err_t applyWifiSection(")
        self.assertIn("applyPoolEndpoint(pool, PMPool::POOL_PRIMARY_KEYS, cfg, session)", pool_body)
        self.assertIn("wifi_mgr->setCredentials", wifi_body)
        apply_phase = [apply_body, runner_body]
        for signature in [s for _, s in section_helpers] + [
                "static bool applyPoolEndpoint(",
                "static esp_err_t applyModePresets(", "static esp_err_t applyRawResult(",
                "static esp_err_t applyMiningRawWrites(", "static esp_err_t applyCoolingFields(",
                "static esp_err_t applyZoneThresholdsArray(",
                "static esp_err_t applyZoneObjectUpdate(",
                "void ApplySession::markPersistFailure(", "esp_err_t ApplySession::failRuntime(",
                "esp_err_t ApplySession::finish("]:
            apply_phase.append(extract_function_body(self.device_gateway, signature))
        fail_runtime_body = extract_function_body(self.device_gateway,
                                                  "esp_err_t ApplySession::failRuntime(")

        # The validator is one helper per section, in this order.
        validate_sections = (
            ("wifi", "validateWifiSection(", "out_result"),
            ("pool", "validatePoolSection(", "cfg, out_result"),
            ("time", "validateTimeSection(", "out_result"),
            ("power_domain", "validatePowerDomainSection(", "out_result"),
            ("mining", "validateMiningSection(", "out_result"),
            ("thermal", "validateThermalSection(", "out_result"),
            ("system", "validateSystemSection(", "out_result"),
        )
        validate_positions = []
        for section, name, args in validate_sections:
            ctx_arg = "ctx, " if section in ("mining", "thermal") else ""
            call = f'{name}{ctx_arg}cJSON_GetObjectItem(config_root, "{section}"),'
            flat = re.sub(r"\s+", " ", validate_body)
            with self.subTest(section=section):
                self.assertIn(f"{call} {args})", flat)
            validate_positions.append(flat.find(call))
        self.assertEqual(validate_positions, sorted(validate_positions))
        self.assertIn("ctx.extension().validate(config_root, out_result)", validate_body)
        def helper(name):
            return extract_function_body(self.device_gateway, f"static esp_err_t {name}(")

        # always_inline (stack), so not "static esp_err_t name(".
        pool_validate = extract_function_body(
            self.device_gateway, re.compile(r"esp_err_t\s+validatePoolSection\(cJSON \*pool"))
        mining_validate = helper("validateMiningSection")
        presets_validate = helper("validateModePresets")
        raw_validate = helper("validateMiningRawFields")
        vr_validate = helper("validateVrRangeFields")
        thermal_validate = helper("validateThermalSection")
        system_validate = helper("validateSystemSection")
        self.assertIn('cJSON_GetObjectItem(endpoint, "skip_cert_verify")',
                      extract_function_body(self.device_gateway,
                                            re.compile(r"esp_err_t\s+validatePoolEndpoint\(cJSON")))
        flat_pool_validate = re.sub(r"\s+", " ", pool_validate)
        self.assertIn("validatePoolEndpoint(pool, kPrimaryPoolFieldNames, PMPool::POOL_PRIMARY_KEYS,",
                      flat_pool_validate)
        self.assertIn("validatePoolEndpoint(fallback, kFallbackPoolFieldNames, "
                      "PMPool::POOL_FALLBACK_KEYS,", flat_pool_validate)
        self.assertIn('cJSON_GetObjectItem(mining_json, "mode_presets")', mining_validate)
        self.assertIn("validateModePresets(mode_presets, out_result)", mining_validate)
        self.assertIn("validateMiningRawFields(ctx, mining_json, out_result)", mining_validate)
        self.assertIn("validateVrRangeFields(ctx, mining_json, out_result)", mining_validate)
        self.assertIn("mining.mode_presets must be an array", presets_validate)
        self.assertIn("mining.mode_presets contains duplicate id", presets_validate)
        self.assertIn("mining.mode_presets[].frequency_mhz out of range", presets_validate)
        self.assertIn("mining.mode_presets[].voltage_mv out of range", presets_validate)
        self.assertNotIn("mining.mode_presets[].fan_min_speed", self.device_gateway)
        self.assertIn("trim_steps out of range [-63,63]", raw_validate)
        # Cooling fields (fan bounds, PID) are validated by mergeCoolingConfig(), which
        # test_gateway_thermal_config.cpp exercises.
        self.assertIn("PMGateway::mergeCoolingConfig(", thermal_validate)
        # All-or-nothing: every section the apply phase reads is validated up front.
        self.assertIn("asic_init_mask out of range [0,127]", raw_validate)
        self.assertIn("mining.frequency out of range", raw_validate)
        self.assertIn("mining.vr_frequency_khz out of range", vr_validate)
        self.assertIn("mining.vr_slew_rate_mv_per_us out of range", vr_validate)
        self.assertIn("thermal must be an object", thermal_validate)
        # Zone objects are checked against what zone_thresholds leaves behind.
        self.assertIn("validateZoneThresholds(zone_thresholds_json, thermal, projected_zones, "
                      "out_result)", re.sub(r"\s+", " ", thermal_validate))
        zone_thresholds_pos = thermal_validate.find("validateZoneThresholds(")
        for zone in ("asic", "voltage_regulator"):
            zone_object_pos = thermal_validate.find(f'validateZoneObject("{zone}",')
            self.assertGreater(zone_object_pos, zone_thresholds_pos)
        self.assertIn("next_zone_cfg = projected.cfg;", helper("validateZoneObject"))
        self.assertIn("projected.set = true;", helper("validateZoneThresholds"))
        self.assertIn("system must be an object", system_validate)
        self.assertIn('"system.self_test"', system_validate)
        # The apply phase only fails at runtime, through one path that names what was applied.
        for body in apply_phase:
            self.assertNotIn("setBadRequest", body)
        for body in apply_phase[1:-3]:
            self.assertNotIn("bad_request = true", body)
            # An error leaves a section only through failRuntime, which frees the tree.
            self.assertIsNone(re.search(r"return\s+ESP_(?:FAIL|ERR_\w+)\s*;", body))
        self.assertIn("already applied: ", fail_runtime_body)
        self.assertIn("cJSON_Delete(root_);", fail_runtime_body)
        self.assertGreaterEqual(validate_call_pos, 0)
        self.assertGreater(apply_phase_call_pos, validate_call_pos)

    def test_gateway_reports_starvation_telemetry_and_no_cadence_knob(self):
        # Read-only telemetry: hashrate cannot show a starved chip, so the
        # duplicate count is the signal. There must be no way to configure
        # the cadence or register 0x10 on a consumer device.
        self.assertIn('cJSON_AddNumberToObject(mining, "duplicate_nonces"', self.device_gateway)
        self.assertIn('cJSON_AddNumberToObject(mining, "work_rotation_ms"', self.device_gateway)
        # Reported, never read: the report is the key's only use.
        self.assertEqual(self.device_gateway.count('"work_rotation_ms"'), 1)

    def test_gateway_exposes_and_persists_effective_mode_presets(self):
        self.assertIn('cJSON *mode_presets = cJSON_AddArrayToObject(mining, "mode_presets");',
                      self.device_gateway)
        self.assertIn("PMCore::loadEffectiveMiningModePresetByIndex(cfg, i, &effective_preset)",
                      self.device_gateway)
        self.assertNotIn('cJSON_AddNumberToObject(item, "fan_min_speed", effective_preset.fan_min_speed);',
                         self.device_gateway)
        self.assertRegex(self.device_gateway,
                         r"PMCore::persistMiningModePresetFields\(\s*cfg, preset\.index, preset\.id")
        # Ordering, the trim-only rule and persistence live in DvfsController::applyPreset.
        self.assertIn("PMMining::DvfsController::instance().applyPreset(preset, true)",
                      self.device_gateway)

    def test_raw_voltage_and_frequency_writes_never_rewrite_a_mode_preset(self):
        # A raw mining.voltage / mining.frequency write (sweep scripts) must not rewrite the
        # selected mode's NVS preset, or re-applying the mode could not undo it. Presets change only
        # through mining.mode_presets; on boards with modes a raw write is running-only
        # (PMCore::rawMiningSettingsPersist(), host-tested). The raw writes live in DvfsController
        # (test_dvfs_controller pins the behaviour).
        self.assertNotIn("syncActiveMiningModePresetOverride", self.device_gateway)
        self.assertEqual(self.device_gateway.count("PMCore::persistMiningModePresetFields("), 1)
        self.assertNotIn("PMCore::rawMiningSettingsPersist()", self.device_gateway)
        self.assertNotIn("persistMiningModePresetFields", self.dvfs_controller)
        self.assertEqual(self.dvfs_controller.count("PMCore::rawMiningSettingsPersist()"), 2)

    def test_gateway_persists_pool_skip_cert_verify_flags(self):
        # Both pools through one helper, each with its own key.
        gateway_code = re.sub(r"(\(|,)\s+", r"\1 ", self.device_gateway).replace("( ", "(")
        self.assertIn(
            "cfg.setBool(keys.skip_cert_verify, cJSON_IsTrue(skip_cert_verify))", gateway_code)
        self.assertIn("applyPoolEndpoint(pool, PMPool::POOL_PRIMARY_KEYS, cfg, session)",
                      gateway_code)
        self.assertIn("applyPoolEndpoint(fallback, PMPool::POOL_FALLBACK_KEYS, cfg, session)",
                      gateway_code)


class ConfigNvsTests(SystemSources, unittest.TestCase):
    """NVS keys, ConfigManager and input validation."""

    def test_load_persisted_settings_reads_trim_from_nvs(self):
        body = extract_function_body(
            self.dvfs_controller,
            "DvfsController::PersistedSettings DvfsController::loadPersistedSettings("
            "bool repair_nvs)",
        )
        self.assertIn("PMVoltageRegulator::findPrimaryVoltageControlVrConfig()", body)
        self.assertIn("kNvsKeyAsicTrimSteps", body)
        self.assertIn("kNvsKeyVrFrequency", body)
        self.assertIn("kNvsKeyVrSlewRate", body)
        self.assertIn("cfg.getInt32", body)
        self.assertIn("cfg.getUint32", body)
        self.assertIn("cfg.setInt32(kNvsKeyAsicTrimSteps", body)

    def test_load_persisted_settings_migrates_stale_trim_once(self):
        body = extract_function_body(
            self.dvfs_controller,
            "DvfsController::PersistedSettings DvfsController::loadPersistedSettings("
            "bool repair_nvs)",
        )
        # Boards whose VR had no trim support were flashed with a codegen-seeded
        # asic_trim_steps that no driver ever applied. Now that SiC450 applies
        # VOUT_TRIM it has to be reset once, or the rail shifts after an update.
        self.assertIn("kNvsKeyTrimMigration", body)
        migrate = body.find("kNvsKeyTrimMigration")
        reset = body.find("cfg.setInt32(kNvsKeyAsicTrimSteps, default_trim_steps)")
        self.assertNotEqual(reset, -1)
        self.assertLess(migrate, reset)
        self.assertIn("cfg.setUint32(kNvsKeyTrimMigration, 1U)", body)
        # Boot only: the re-arm reads without migrating.
        self.assertIn("if (repair_nvs && (trim_migrated == 0U))", body)

    def test_every_nvs_key_is_defined_once_and_never_spelled_at_a_call(self):
        # Each key has one constant in its owner's header (aliases such as `= Owner::NVS_KEY_X` are
        # fine), and ConfigManager calls name keys only through constants. The key strings are on
        # devices in use: the values must never change.
        #
        # The duplicate check matches any `const char *` constant whose value is a known NVS key,
        # whatever its name. wifi_credential_store.cpp had kKeySsid / kKeyPass = "wifi_ssid" /
        # "wifi_pass" next to the owner's NVS_KEY_WIFI_SSID / NVS_KEY_WIFI_PASS, and the name-based
        # check missed them.
        string_constant = re.compile(
            r'(?:constexpr|const)\s+(?:const\s+)?char\s*\*\s*(?:const\s+)?'
            r'(\w+)\s*=\s*"([^"]+)"')
        literal_call = re.compile(
            r'\b(?:get|set|erase)(?:Uint8|Uint16|Uint32|Uint64|Int8|Int16|Int32|Int64|Float|Bool|'
            r'String|Blob)?\s*\(\s*"[a-z0-9_]+"')
        constants = {}
        known_keys = set()
        literal_calls = []
        for root in [root / name for root in SOURCE_ROOTS for name in ("components", "main")]:
            for path in sorted(root.rglob("*")):
                if path.suffix not in (".h", ".cpp") or "generated" in path.parts:
                    continue
                text = path.read_text(encoding="utf-8", errors="replace")
                rel = relative_path(path)
                for match in string_constant.finditer(text):
                    name, value = match.group(1), match.group(2)
                    constants.setdefault(value, []).append(f"{rel}:{name}")
                    if "NVS" in name or "Nvs" in name:
                        known_keys.add(value)
                for match in literal_call.finditer(text):
                    literal_calls.append(f"{rel}: {match.group(0)}")
        self.assertEqual(literal_calls, [])
        definitions = {key: constants[key] for key in known_keys}
        repeated = {key: where for key, where in definitions.items() if len(where) > 1}
        self.assertEqual(repeated, {})
        # The owners the review proposed, spot-checked with their on-device strings.
        owners = {
            "pool_url": "components/pool/pool_nvs_keys.h",
            "pool_fb_skip_v": "components/pool/pool_nvs_keys.h",
            "wifi_ssid": "components/wifi/wifi_nvs_keys.h",
            "wifi_host": "components/wifi/wifi_nvs_keys.h",
            "pd_req_mv": "components/power_domain/power_domain_nvs_keys.h",
            "mining_mode": "components/core/mining_mode_settings.h",
            "asic_voltage": "components/mining/dvfs_controller.h",
            "asic_init_mask": "components/asic/asic_interface.h",
            "self_test": "components/gateway/device_gateway.h",
            "dbg_bootfail": "components/core/fault_injection.h",
            "pid_kp": "components/thermal/thermal_settings.h",
        }
        for key, owner in owners.items():
            with self.subTest(key=key):
                self.assertEqual(len(definitions.get(key, [])), 1)
                self.assertTrue(definitions[key][0].startswith(owner + ":"), definitions[key])

    def test_core_component_includes_input_validation_module(self):
        self.assertIn("input_validation.cpp", self.core_cmake)
        self.assertIn("parseAndValidateStratumUrl", self.input_validation_h)
        self.assertIn("isValidPoolUsername", self.input_validation_h)
        self.assertIn("isValidAddressWorkerUsername", self.input_validation_h)
        self.assertIn("doesPoolRequireAddressUsername", self.input_validation_h)
        self.assertIn("isValidWiFiSsid", self.input_validation_h)
        self.assertIn("isValidDhcpHostname", self.input_validation_h)

    def test_input_validation_cpp_enforces_url_and_hostname_rules(self):
        self.assertIn("kPoolUrlMaxLength = 127U", self.input_validation_h)
        self.assertIn("kWifiHostnameMaxLength = 31U", self.input_validation_h)
        # One scheme prefix table: prefix, scheme, TLS.
        self.assertIn('{"stratum+ssl://", PoolUrlScheme::STRATUM_V1_TLS, true}', self.input_validation_cpp)
        self.assertIn('{"stratum+tls://", PoolUrlScheme::STRATUM_V1_TLS, true}', self.input_validation_cpp)
        self.assertIn('{"stratum+tcp://", PoolUrlScheme::STRATUM_V1_TCP, false}', self.input_validation_cpp)
        self.assertIn('{"stratum2+noise://", PoolUrlScheme::STRATUM_V2_NOISE, false}', self.input_validation_cpp)
        self.assertIn('{"stratum2+tcp://", PoolUrlScheme::STRATUM_V2_TCP, false}', self.input_validation_cpp)
        self.assertIn("startsWith(url, entry.prefix)", self.input_validation_cpp)
        self.assertIn("containsControlCharacters(url, url_len)", self.input_validation_cpp)
        self.assertIn("containsAsciiWhitespace(url, url_len)", self.input_validation_cpp)
        self.assertIn("parsePort(port_text, &parsed_port)", self.input_validation_cpp)
        self.assertIn("hostEndsWith(host, \"powermining.io\")", self.input_validation_cpp)
        # ckpool takes a bare address too: only our pool forces address.worker.
        self.assertNotIn("hostEndsWith(host, \"ckpool.org\")", self.input_validation_cpp)
        self.assertIn("isValidAddressWorkerUsername", self.input_validation_cpp)
        self.assertIn("isValidDhcpHostname", self.input_validation_cpp)
        # The API's error names what is accepted, bare host and V2 schemes included.
        validator = (ROOT_DIR / "components" / "gateway" /
                     "gateway_config_validator.cpp").read_text(encoding="utf-8")
        self.assertIn('"%s invalid (expected host[:port] or stratum+tcp://, stratum+ssl://, "\n'
                      '                      "stratum2+tcp:// or stratum2+noise:// host[:port])"',
                      validator.replace("\r\n", "\n"))

    def test_config_manager_get_string_handles_invalid_length_safely(self):
        body = extract_function_body(
            self.config_manager,
            re.compile(
                r"esp_err_t\s+ConfigManager::getString\s*\(\s*const\s+char\s*\*\s*key\s*,\s*char\s*\*\s*value\s*,\s*size_t\s*\*\s*length\s*,\s*const\s+char\s*\*\s*default_val\s*,\s*bool\s+persist_if_missing\s*\)"
            ),
        )

        self.assertIn("if (key == nullptr || value == nullptr || length == nullptr || *length == 0U)", body)
        self.assertIn("err == ESP_ERR_NVS_INVALID_LENGTH", body)
        self.assertIn("value[0] = '\\0';", body)
        self.assertIn("*length = 0U;", body)
        self.assertIn("String key '%s' exceeds provided buffer", self.config_manager)

    def test_config_manager_persists_defaults_on_first_read(self):
        self.assertIn("bool persist_if_missing = true", self.config_manager_h)
        get_uint32 = extract_function_body(
            self.config_manager,
            re.compile(
                r"esp_err_t\s+ConfigManager::getUint32\s*\(\s*const\s+char\s*\*\s*key\s*,\s*uint32_t\s*\*\s*value\s*,\s*uint32_t\s+default_val\s*,\s*bool\s+persist_if_missing\s*\)"
            ),
        )
        # Every typed get is one getScalar call: the u32 reader passes the u32 NVS calls, and
        # getScalar persists the default on a miss and commits it.
        self.assertRegex(
            get_uint32,
            r"getScalar<uint32_t>\(\s*key\s*,\s*value\s*,\s*default_val\s*,\s*persist_if_missing\s*,"
            r"\s*&nvs_get_u32\s*,\s*&nvs_set_u32\s*\)",
        )
        get_scalar = extract_function_body(
            self.config_manager, re.compile(r"esp_err_t\s+ConfigManager::getScalar\s*\(")
        )
        miss = get_scalar[get_scalar.index("if (err == ESP_ERR_NVS_NOT_FOUND)"):]
        self.assertIn("*value = default_val;", miss)
        self.assertIn("if (persist_if_missing)", miss)
        self.assertIn("set_fn(nvs_handle_, key, default_val)", miss)
        self.assertIn("nvs_commit(nvs_handle_)", miss)

    def test_sentinel_nvs_reads_opt_out_of_persist_on_miss(self):
        # Anchored on the owner (DvfsController) and tolerant of line wrapping: what matters is the
        # key, the sentinel default and persist_if_missing=false.
        def read_call(method: str, key: str, out: str, default: str) -> re.Pattern[str]:
            return re.compile(
                rf"\b{method}\(\s*{key}\s*,\s*&{re.escape(out)}\s*,\s*{default}\s*,\s*false\s*\)"
            )

        sentinel_reads = (
            read_call("getUint32", "kNvsKeyAsicVoltage", "settings.asic_voltage_mv", "0U"),
            read_call("getInt32", "kNvsKeyAsicTrimSteps", "settings.asic_trim_steps",
                      "TRIM_MISSING_SENTINEL"),
            # The run-time reader: one, in the owner.
            read_call("getUint32", "kNvsKeyAsicVoltage", "rail_mv", "0U"),
        )
        for pattern in sentinel_reads:
            with self.subTest(pattern=pattern.pattern):
                self.assertRegex(self.dvfs_controller, pattern)
        for source in (self.mining_coordinator, self.device_gateway):
            self.assertNotIn("kNvsKeyAsicVoltage", source)

    def test_config_manager_exposes_used_entry_count(self):
        """Needed to detect an erased NVS so board defaults can be reseeded."""
        self.assertIn("esp_err_t getUsedEntryCount(size_t *out_count);", self.config_manager_h)
        self.assertIn("nvs_get_used_entry_count(nvs_handle_", self.config_manager)


class MiningTests(SystemSources, unittest.TestCase):
    """Mining coordinator, hash power gating and result handling."""

    def test_hash_power_gate_touches_only_hash_engine_rails(self):
        body = extract_function_body(self.system_init,
                                     "static esp_err_t hashPowerGateDisableCallback(void *ctx)")
        # The rails come from ctx: s_hash_engines, collected from type "vr" only.
        self.assertIn("rails->vrs[i]", body)
        self.assertIn("static_cast<const HashEngineLists *>(ctx)", body)
        resolve = extract_function_body(self.system_init,
                                        "static void collectHashEngines(PMCore::ComponentRegistry &registry)")
        self.assertIn('collectComponentsOfType(registry, "vr", s_hash_engines.vrs,', resolve)
        self.assertNotIn("vr_aux", resolve)
        mining = extract_function_body(self.system_init, "static esp_err_t createMining()")
        self.assertIn("hashPowerGateEnableCallback, &s_hash_engines);", mining)
        self.assertIn("supportsOutputGating()", body)
        # Auxiliary rails feed fans, display and the ASIC IO domain. Unlike the
        # thermal emergency path this must not merge vr_aux.
        self.assertNotIn("getAllVoltageRegulatorComponents", body)
        # disable(), never stop(): stop() clears running_, which invalidates
        # VRTempAdapter and can drop thermal control to zero valid sensors.
        self.assertIn("vr->disable()", body)
        self.assertNotIn("->stop()", body)

    def test_the_rail_goes_off_before_the_chips_stop(self):
        # An A3197 stopped on a live rail drops its whole load at once and the overshoot trips the
        # SiC450's OV protection (fault + ~13 ms restart).
        quiesce = extract_function_body(self.mining_coordinator,
                                        "void MiningCoordinator::quiesceHashEngines(")
        self.assertLess(quiesce.index("disable_cb(cb_ctx)"), quiesce.index("state.asic->stop()"))
        self.assertLess(quiesce.index("state.asic->stop()"), quiesce.index("state.asic->reset()"))
        for signature in ("static void applyBootHashPowerGate(", "static bool degradeHashBoot("):
            body = extract_function_body(self.system_init, signature)
            with self.subTest(function=signature):
                self.assertLess(body.index("hashPowerGateDisableCallback(&s_hash_engines)"),
                                body.index("asic->stop()"))
        # A chain without a reset pin cycles the rail on every re-init, not only on L2.
        maintenance = extract_function_body(self.mining_coordinator,
                                            "esp_err_t MiningCoordinator::performPeriodicMaintenance(")
        self.assertIn("!asic->hasHardwareReset()", maintenance)
        self.assertLess(maintenance.index("want_vr_cycle = true;"),
                        maintenance.index("quiesceHashEngines(&ctx, queue, can_cycle_vr"))
        # Boot: control pins parked before the VR init cuts the rail (an ESP reset leaves the
        # rail and the chips as they were), and through the queue the registry holds.
        bring_up = extract_function_body(self.system_init, "static esp_err_t bringUpHashEngines(")
        self.assertLess(bring_up.index("prepareAsicPinsBeforePower(asic_comps);"),
                        bring_up.index('registry.initializeByType("vr")'))
        queue_h = (ROOT_DIR / "components" / "asic" / "asic_command_queue.h").read_text(
            encoding="utf-8")
        self.assertIn("return driver_->preparePinsBeforePower();", queue_h)
        self.assertIn("return driver_->hasHardwareReset();", queue_h)

    def test_a_reinit_resumes_on_fresh_work_not_the_work_it_already_hashed(self):
        # A re-initialised chip rolls from the start again, so work from before the maintenance
        # re-finds its own shares and the pool rejects them as duplicates.
        resume = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::resumeWorkAfterMaintenance(")
        self.assertLess(resume.index("ctx->refresh_callback(&next_work"),
                        resume.index("next_work = ctx->resume_work;"))

    def test_chip_telemetry_is_not_polled_while_hash_power_is_gated(self):
        # Through a fault hold a stopped chip answers every
        # temperature/voltage refresh with ESP_ERR_INVALID_STATE, a warning every 10 s.
        refresh = extract_function_body(self.mining_coordinator,
                                        "void MiningCoordinator::refreshAsicTelemetryIfDue(")
        self.assertLess(refresh.index("if (isHashPowerGated())"),
                        refresh.index("asic->readAndCacheVoltages()"))
        self.assertLess(refresh.index("if (isHashPowerGated())"),
                        refresh.index("last_asic_telemetry_ms_ = now_ms;"))

    def test_hash_power_gate_enable_reapplies_persisted_settings(self):
        # DvfsController owns the re-arm; main only wires it.
        callback = extract_function_body(
            self.system_init,
            "static esp_err_t hashPowerGateEnableCallback(uint32_t /*voltage_mv*/, void * /*ctx*/)")
        self.assertIn("DvfsController::instance().rearmHashRail()", callback)
        starter = extract_function_body(self.system_init, "static esp_err_t startHashRails(void *ctx)")
        self.assertIn('startByType("vr")', starter)
        binder = extract_function_body(
            self.system_init,
            "static void bindDvfsController(PMCore::ComponentRegistry &registry)",
        )
        self.assertIn("deps.start_hash_rails = startHashRails;", binder)

        body = extract_function_body(self.dvfs_controller,
                                     "esp_err_t DvfsController::rearmHashRail() const")
        # The boot order: clear faults, switching frequency and slew, rail start,
        # then voltage and trim (start() programs config_.default_voltage, so NVS
        # has to win again).
        clear = body.find("clearFaults()")
        read = body.find("readPersisted()")
        before = body.find("applyPersistedBeforeVrInit(settings)")
        start = body.find("start_hash_rails_(start_hash_rails_ctx_)")
        runtime = body.find("applyPersistedVrRuntime(settings)")
        for index in (clear, read, before, start, runtime):
            self.assertNotEqual(index, -1)
        self.assertLess(clear, before)
        self.assertLess(read, before)
        self.assertLess(before, start)
        self.assertLess(start, runtime)
        # The re-arm never runs the boot migrations (they write NVS).
        self.assertNotIn("loadPersistedAtBoot", body)
        self.assertNotIn("ConfigManager", body)

    def test_hash_power_gate_keys_off_network_not_pool(self):
        body = extract_function_body(
            self.mining_coordinator,
            "bool MiningCoordinator::evaluateHashPowerGateLocked(uint64_t now_ms, bool *out_quiesce,")
        code = " ".join(
            line for line in body.splitlines() if not line.strip().startswith("//")
        )
        self.assertIn("network_connected_", code)
        # Gating power on the pool would cost a rail cycle plus a full chip
        # re-init on every stratum reconnect. Comments may mention it; code
        # must not. The decisions themselves live in hash_gate_policy.cpp and
        # are behaviour-tested in test_hash_gate_policy.cpp.
        self.assertNotIn("pool_connected_", code)
        # HashGateState holds the gate's state and runs the policy; the coordinator hands it the
        # network, work and rail facts.
        self.assertIn("gate_.evaluateLocked(env, now_ms)", code)
        state = (ROOT_DIR / "components" / "mining" / "hash_gate_state.cpp").read_text(
            encoding="utf-8")
        evaluate = extract_function_body(state, "HashGateDecision HashGateState::evaluateLocked(")
        self.assertIn("evaluateHashGate(inputs, &timers, now_ms)", evaluate)
        self.assertIn("inputs.network_connected = env.network_connected;", evaluate)
        state_h = (ROOT_DIR / "components" / "mining" / "hash_gate_state.h").read_text(
            encoding="utf-8")
        environment = state_h[state_h.index("struct HashGateEnvironment"):state_h.index("struct GateArmNote")]
        env_fields = re.findall(r"^\s*\w+\s+(\w+);", environment, re.M)
        self.assertIn("network_connected", env_fields)
        self.assertFalse([f for f in env_fields if "pool" in f], env_fields)
        # No pool work for 120 s with the network up also drops the rail. It keys
        # off the coordinator's own work, so a reconnect never cycles the chips.
        self.assertIn("env.has_work = work_.hasWork();", code)
        # Opt-in per ASIC family.
        self.assertIn("no_work_gate_allowed_", code)
        policy_h = (ROOT_DIR / "components" / "mining" / "hash_gate_policy.h").read_text(
            encoding="utf-8")
        inputs = policy_h[policy_h.index("struct HashGateInputs"):policy_h.index("struct HashGateTimers")]
        fields = re.findall(r"^\s*\w+\s+(\w+);", inputs, re.M)
        self.assertIn("network_connected", fields)
        self.assertFalse([f for f in fields if "pool" in f], fields)
        a3197_manifest = (ROOT_DIR / "components" / "asic" / "a3197" / "manifest.yaml").read_text(
            encoding="utf-8")
        self.assertIn("no_work_hash_gate: true", a3197_manifest)

    def test_gated_paths_refuse_to_reenergise_or_report_stale(self):
        # adjustFrequency() reports and counts; the change itself, and its gate
        # check, live in applyFrequencyChange().
        adjust = extract_function_body(self.mining_coordinator,
                                       "esp_err_t MiningCoordinator::applyFrequencyChange(uint32_t freq_mhz)")
        # The VR power-cycle branch would bring the rail back up behind the gate.
        self.assertIn("hash_gated", adjust)
        # The order of the change (VR cycle or PLL only) is DvfsController's; the coordinator keeps
        # only the guard and the snapshot.
        self.assertIn("DvfsController::applyChainFrequency(", adjust)
        self.assertNotIn("requiresVrCycleOnFreqChange", adjust)
        self.assertLess(adjust.index("hash_gated"),
                        adjust.index("DvfsController::applyChainFrequency("))
        # A refusal for the gate is not a chip failure and must not count toward a re-init.
        wrapper = extract_function_body(self.mining_coordinator,
                                        "esp_err_t MiningCoordinator::adjustFrequency(uint32_t freq_mhz)")
        self.assertLess(wrapper.index("ESP_ERR_INVALID_STATE"),
                        wrapper.index("asic_health_.noteFrequencyChange(freq_mhz, err)"))

        hashrate = extract_function_body(self.mining_coordinator,
                                         "uint64_t MiningCoordinator::getTotalHashrate() const")
        self.assertIn("hash_gated", hashrate)
        # With no work out the drivers' estimates freeze; zero is reported.
        self.assertIn("has_work = work_.hasWork();", hashrate)
        self.assertIn("HashrateHold::report(", hashrate)
        self.assertIn("if (!hold_active && has_work)", hashrate)
        status = (ROOT_DIR / "components" / "gateway" / "gateway_status_json.cpp").read_text(
            encoding="utf-8")
        self.assertIn('cJSON_AddBoolToObject(mining, "hashing", coordinator->isHashing());', status)

        claim = extract_function_body(self.mining_coordinator,
                                      "void MiningCoordinator::claimHeavyPathLocked(")
        # A power-good drop we caused ourselves must not trigger recovery.
        self.assertIn("maintenance_.pgoodRecoveryPending() && !gate_.gated()", claim)

    def test_hash_gate_state_is_owned_by_value_and_reports_through_the_coordinator(self):
        # The gate's flags, timers, holds and arm ladder are one class held by value under the
        # coordinator's mutex. It decides; the coordinator logs and raises or clears the faults
        # (test_hash_gate_state pins the ladder).
        self.assertIn("HashGateState gate_ = {};", self.mining_coordinator_h)
        for member in ("hash_power_gated_", "next_gate_arm_ms_", "gate_arm_failures_",
                       "fault_hold_requested_", "asic_latch_hold_", "hash_gate_reason_"):
            self.assertNotIn(member, self.mining_coordinator_h, msg=member)
        state = (ROOT_DIR / "components" / "mining" / "hash_gate_state.cpp").read_text(
            encoding="utf-8")
        for forbidden in ("FaultRegistry", "ESP_LOG", "xSemaphore", "esp_timer_get_time"):
            self.assertNotIn(forbidden, state, msg=forbidden)
        # Both holds close the gate.
        self.assertIn("inputs.fault_hold = fault_hold_requested_ || recovery_latch_hold_;", state)
        arm = extract_function_body(self.mining_coordinator,
                                    "void MiningCoordinator::noteGateArmResultLocked(")
        note = arm.index("gate_.noteArmResultLocked(rail_up, end_ms)")
        self.assertLess(note, arm.index("FaultCode::VR_ENABLE_FAILED"))
        self.assertLess(arm.index("if (note.latched)"), arm.index("FaultCode::HASH_REARM_FAILED"))
        restart = extract_function_body(self.mining_coordinator,
                                        "void MiningCoordinator::restartAsicRecovery()")
        take = restart.index("xSemaphoreTake(mutex_")
        give = restart.index("xSemaphoreGive(mutex_)")
        for call in ("gate_.releaseRecoveryHoldLocked()", "gate_.resetArmRetriesLocked()"):
            self.assertLess(take, restart.index(call), msg=call)
            self.assertLess(restart.index(call), give, msg=call)

    def test_periodic_maintenance_does_not_leave_a_pgood_recovery_queued(self):
        poll = extract_function_body(self.mining_coordinator,
                                     "bool MiningCoordinator::runPeriodicMaintenanceIfDue(")
        start = poll.index("performPeriodicMaintenance(asics_snapshot, queue, true)")
        end = poll.index("maintenance_err != ESP_OK", start)
        completion = poll[start:end]
        # Maintenance cycles the rail itself; the recovery its own rail-off queued must not run a
        # second full ASIC reset right after mining resumed.
        # MaintenanceState::noteReinitDoneLocked() drops it (test_maintenance_state).
        self.assertIn("maintenance_.noteReinitDoneLocked(maintenance_end_ms);", completion)

    def test_pgood_recovery_completes_like_the_other_reinit_paths(self):
        poll = extract_function_body(self.mining_coordinator,
                                     "void MiningCoordinator::runPgoodRecovery(")
        start = poll.index("performPeriodicMaintenance(asics_snapshot, queue, false)")
        end = poll.index("recovery_err != ESP_OK", start)
        completion = poll[start:end]
        # A full chip re-init: restart the periodic clock and drop the PGOOD loss
        # the reset itself caused, as recovery and maintenance do.
        self.assertIn("maintenance_.noteReinitDoneLocked(recovery_end_ms);", completion)
        self.assertIn("hashrate_hold_.holdAfterReinitLocked(recovery_end_ms);", completion)

    def test_asic_health_ladder_runs_in_its_monitor(self):
        # The tick, the chain readings and the fault and boot-record writes are AsicHealthMonitor's
        # (test_asic_health_monitor pins them). The coordinator keeps the mutex-protected flags, the
        # claim and the re-init.
        self.assertIn("AsicHealthMonitor asic_health_;", self.mining_coordinator_h)
        for member in ("last_asic_health_ms_", "results_dropped_seen_", "freq_failures_",
                       "freq_reinit_requested_", "hw_errors_total_"):
            self.assertNotIn(member, self.mining_coordinator_h, msg=member)
        self.assertNotIn("bootRecord", self.mining_coordinator)
        step = extract_function_body(self.mining_coordinator,
                                     "bool MiningCoordinator::runAsicHealthStep(")
        tick = step.index("asic_health_.tickDue(now_ms)")
        take = step.index("xSemaphoreTake(mutex_")
        give = step.index("xSemaphoreGive(mutex_)")
        self.assertLess(tick, take)
        self.assertLess(take, step.index("asic_recovery_restart_requested_ = false;"))
        self.assertLess(step.index("sample.mining = isHashingLocked();"), give)
        # One "the chips are hashing" rule, also the thermal sensor's.
        self.assertIn("return work_.hasWork() && !gate_.gated() && !maintenance_.inProgress();",
                      extract_function_body(self.mining_coordinator,
                                            "bool MiningCoordinator::isHashingLocked() const"))
        supervisor = (ROOT_DIR / "components" / "supervision" / "power_supervisor.cpp").read_text(
            encoding="utf-8")
        self.assertIn("(!coordinator->isHashing() || coordinator->isFaultHeld())", supervisor)
        self.assertLess(give, step.index("asic_health_.evaluate("))
        monitor = (ROOT_DIR / "components" / "mining" / "asic_health_monitor.cpp").read_text(
            encoding="utf-8")
        evaluate = extract_function_body(monitor, "PMCore::AsicHealthAction AsicHealthMonitor::evaluate(")
        self.assertNotIn("xSemaphore", monitor)
        # The pending L1 request is taken only while mining and when the ladder asks for nothing.
        self.assertRegex(evaluate, r"\(action == PMCore::AsicHealthAction::NONE\) && sample\.mining &&\s*"
                                   r"reinit_requested_\.exchange\(false")
        # "Restart mining" runs before the chain is read.
        self.assertLess(evaluate.index("policy_.restartMining(now_s);"),
                        evaluate.index("getTransportHealth(&transport)"))
        execute = extract_function_body(self.mining_coordinator,
                                        "bool MiningCoordinator::executeAsicHealthAction(")
        self.assertLess(execute.index("asic_health_.reportLatch();"),
                        execute.index("gate_.latchRecoveryHoldLocked();"))

    def test_work_dispatch_state_is_owned_by_value_and_the_coordinator_drives_the_chips(self):
        # The current work, its clock, the version mask, the last job and the new-job flags are
        # WorkDispatchState (test_work_dispatch_state pins the rules); the flush, submit and
        # version-mask writes stay in distributeWork().
        self.assertIn("WorkDispatchState work_ = {};", self.mining_coordinator_h)
        for member in ("current_work_", "has_work_", "current_version_mask_",
                       "last_distributed_job_id_", "new_job_pending_", "clean_job_pending_"):
            self.assertNotIn(member, self.mining_coordinator_h, msg=member)
        distribute = extract_function_body(self.mining_coordinator,
                                           "void MiningCoordinator::distributeWork(")
        plan = distribute.index("work_.planVersionMaskPush(work.version_mask, now_ms)")
        self.assertLess(distribute.index("isHashPowerGated()"), plan)
        self.assertLess(plan, distribute.index("asic->setVersionMask(work.version_mask);"))
        self.assertIn("if (!mask_push.changed && !asic->wantsPeriodicVersionMaskRefresh())", distribute)
        job = distribute.index("work_.noteDispatchedJob(work.job_id)")
        self.assertLess(job, distribute.index("asic->flushWork();"))
        state = (ROOT_DIR / "components" / "mining" / "work_dispatch_state.cpp").read_text(
            encoding="utf-8")
        for forbidden in ("ESP_LOG", "xSemaphore", "esp_timer_get_time", "->submitWork("):
            self.assertNotIn(forbidden, state, msg=forbidden)
        reset = extract_function_body(self.mining_coordinator,
                                      "void MiningCoordinator::resetWorkStateLocked()")
        self.assertIn("work_.resetLocked();", reset)
        self.assertIn("work_ring_.clearLocked();", reset)

    def test_heavy_paths_share_one_claim_and_keep_their_own_epilogues(self):
        # The claim, the maintenance clock, the queued PGOOD recovery and the hashrate hold are
        # MaintenanceState/HashrateHold, held by value. The epilogues stay one per path (they differ
        # on purpose): the gate arm counts as a re-init only when the rail came up, a quiesce never
        # does.
        self.assertIn("MaintenanceState maintenance_ = {};", self.mining_coordinator_h)
        self.assertIn("mutable HashrateHold hashrate_hold_ = {};", self.mining_coordinator_h)
        for member in ("maintenance_in_progress_", "last_maintenance_ms_",
                       "pgood_recovery_reset_pending_", "hashrate_hold_value_hps_"):
            self.assertNotIn(member, self.mining_coordinator_h, msg=member)
        state = (ROOT_DIR / "components" / "mining" / "maintenance_state.cpp").read_text(
            encoding="utf-8")
        done = extract_function_body(state, "void MaintenanceState::noteReinitDoneLocked(")
        self.assertIn("last_ms_ = end_ms;", done)
        self.assertIn("pgood_recovery_pending_ = false;", done)
        for forbidden in ("ESP_LOG", "xSemaphore", "esp_timer_get_time"):
            self.assertNotIn(forbidden, state, msg=forbidden)
        source = self.mining_coordinator
        self.assertNotIn("runRailOperation", source)
        for signature, end in (
                ("void MiningCoordinator::runPgoodRecovery(", "recovery_end_ms"),
                ("bool MiningCoordinator::runPeriodicMaintenanceIfDue(", "maintenance_end_ms"),
                ("bool MiningCoordinator::executeAsicHealthAction(", "end_ms")):
            body = extract_function_body(source, signature)
            self.assertIn("maintenance_.releaseLocked();", body, msg=signature)
            self.assertIn("maintenance_.noteReinitDoneLocked(%s);" % end, body, msg=signature)
            self.assertIn("hashrate_hold_.holdAfterReinitLocked(%s);" % end, body, msg=signature)
        gate = extract_function_body(source, "void MiningCoordinator::runHashGateTransition(")
        armed = gate.index("if (arm_due && !gate_.gated())")
        self.assertGreater(gate.index("maintenance_.noteReinitDoneLocked(gate_end_ms);"), armed)
        self.assertEqual(gate.count("noteReinitDoneLocked("), 1)
        quiesce = extract_function_body(
            source, "esp_err_t MiningCoordinator::quiesceHashPowerForNetworkLoss(")
        self.assertIn("maintenance_.dropPgoodRecoveryLocked();", quiesce)
        self.assertIn("hashrate_hold_.clear();", quiesce)
        self.assertNotIn("noteReinitDoneLocked", quiesce)

    def test_force_deleted_result_task_leaves_the_task_watchdog_first(self):
        # A stop() that force-deletes mine_results must not leave it subscribed to the task WDT,
        # which would then trip every period naming freed memory.
        stop = extract_function_body(self.mining_coordinator, "esp_err_t MiningCoordinator::stop()")
        unsubscribe = stop.index("(void)esp_task_wdt_delete(result_task_snapshot);")
        self.assertLess(unsubscribe, stop.index("PMHelpers::deleteTaskWithDomain(result_task_snapshot);"))
        self.assertGreater(unsubscribe, stop.index("Result task did not exit gracefully, forcing delete"))

    def test_asic_queue_force_delete_never_stops_the_driver(self):
        # A processor task force-deleted while holding the UART bus or a driver lock left it taken,
        # and the driver_->stop() after it hung the restart. The task exits itself on the stop
        # request; a force delete is the last resort and returns before driver_->stop().
        source = (ROOT_DIR / "components" / "asic" / "asic_command_queue.cpp").read_text(
            encoding="utf-8")
        stop = extract_function_body(source, "esp_err_t AsicCommandQueue::stop()")
        delete = stop.index("vTaskDelete(processor_task_snapshot);")
        self.assertGreater(delete, stop.index("waited_ms < kStopWaitMs"))
        flat = re.sub(r"\s+", " ", stop[delete:])
        bail = flat.index("if (force_deleted) { return ESP_ERR_TIMEOUT; }")
        self.assertNotIn("driver_->stop()", flat[:bail])
        self.assertEqual(flat.count("driver_->stop()"), 1)
        self.assertGreater(flat.index("driver_->stop()"), bail)
        # The task checks the request between commands and refuses what is queued behind it.
        task = extract_function_body(source, "void AsicCommandQueue::processorTask(void *arg)")
        self.assertIn("while ((!self->stopRequested()) && (xQueueReceive(", task)
        dispatch = extract_function_body(source,
                                         "void AsicCommandQueue::dispatchCommand(")
        self.assertIn("if (!stopRequested())", dispatch)

    def test_result_polling_task_is_a_one_line_trampoline(self):
        # The static task entry held the whole 600-line loop behind self->; it only hands over to
        # the instance now.
        entry = extract_function_body(self.mining_coordinator,
                                      "void MiningCoordinator::resultPollingTask(void *arg)")
        self.assertEqual(entry.strip(), "static_cast<MiningCoordinator *>(arg)->runPollLoop();")
        self.assertNotIn("self->", self.mining_coordinator)
        loop = extract_function_body(self.mining_coordinator,
                                     "void MiningCoordinator::runPollLoop(")
        self.assertIn("runPollPass(&state);", loop)
        # The liveness beat stays the first thing in a pass.
        poll_pass = extract_function_body(self.mining_coordinator,
                                          "void MiningCoordinator::runPollPass(")
        self.assertLess(poll_pass.index("poll_liveness_.beat();"),
                        poll_pass.index("xSemaphoreTake(mutex_"))
        self.assertLess(poll_pass.index("poll_liveness_.beat();"),
                        poll_pass.index("claimHeavyPathLocked("))

    def test_polling_liveness_reports_once_and_restarts_after_five_minutes(self):
        # PollLivenessMonitor decides (its thresholds are pinned by test_poll_liveness); the
        # coordinator reports. The fault is raised before the restart so the user can see why it
        # happened, and only once per stall.
        check = extract_function_body(self.mining_coordinator,
                                      "bool MiningCoordinator::checkPollingLiveness(")
        self.assertIn("poll_liveness_.check(running_ && !stop_requested_, now_ms)", check)
        self.assertRegex(check, r"if \(verdict\.first_report\)\s*\{[^}]*"
                                r"FaultCode::SYSTEM_TASK_STALLED")
        self.assertLess(check.index("FaultCode::SYSTEM_TASK_STALLED,\n"),
                        check.index("esp_restart();"))
        self.assertRegex(check, r"if \(verdict\.restart\)\s*\{[^}]*esp_restart\(\);")
        self.assertRegex(check, r"if \(verdict\.recovered\)\s*\{[^}]*"
                                r"SYSTEM_TASK_STALLED, false\)")

    def test_tps53679_disable_marks_pgood_low_as_expected_before_rail_off(self):
        driver = (ROOT_DIR / "components" / "voltage_regulator" / "tps536" /
                  "tps53679_driver.cpp").read_text(encoding="utf-8")
        disable = extract_function_body(driver, "esp_err_t TPS53679Driver::disable()")
        # The priority-9 PGOOD task preempts on the falling edge, so the flag has
        # to be up before OPERATION OFF is written, not after.
        self.assertLess(disable.index("pgood_expected_low_ = true;"),
                        disable.index("K_OPERATION_OFF"))
        monitor = extract_function_body(
            driver, "void TPS53679Driver::powerGoodMonitorTask(void *arg)")
        self.assertLess(monitor.index("pgood_expected_low_"),
                        monitor.index("handlePowerGoodPinDrop()"))
        enable = extract_function_body(driver, "esp_err_t TPS53679Driver::enable()")
        self.assertIn("pgood_expected_low_ = false;", enable)

    def test_sic450_power_good_monitor_ignores_our_own_rail_off_and_ramp(self):
        # FUTURE-01: the SiC450 runs the TPS53679's monitor on IO40.
        driver = (ROOT_DIR / "components" / "voltage_regulator" / "sic450" /
                  "sic450_driver.cpp").read_text(encoding="utf-8")
        disable = extract_function_body(driver, "esp_err_t SiC450Driver::disable()")
        self.assertLess(disable.index("pgood_expected_low_ = true;"),
                        disable.index("K_OPERATION_DISABLE"))
        # Expected low through the ramp too: cleared only once the rail is good.
        enable = extract_function_body(driver, "esp_err_t SiC450Driver::enable()")
        self.assertLess(enable.index("pgood_expected_low_ = true;"),
                        enable.index("K_OPERATION_ENABLE"))
        self.assertNotIn("pgood_expected_low_ = false;", enable)
        wait = extract_function_body(driver, "esp_err_t SiC450Driver::waitForPowerGood(")
        self.assertIn("pgood_expected_low_ = false;", wait)
        monitor = extract_function_body(driver, "void SiC450Driver::powerGoodMonitorTask(void *arg)")
        self.assertLess(monitor.index("pgood_expected_low_"),
                        monitor.index("handlePowerGoodPinDrop()"))
        # One slot per declared regulator, stacks in PSRAM (pm_bitcube's DRAM budget).
        self.assertRegex(driver, r"K_PGOOD_MONITOR_SLOT_COUNT\s*=\s*\n?\s*"
                                 r"\(BoardConfig::kVRConfigCount > 0U\)")
        self.assertRegex(driver, r"EXT_RAM_BSS_ATTR static StackType_t\s+s_pgood_monitor_stack\[")

    def test_hash_power_gate_wired_independently_of_trim_only_check(self):
        body = extract_function_body(self.system_init, "static esp_err_t createMining()")
        self.assertIn("setHashPowerGateCallbacks", body)
        # On a trim-only board the voltage-adjustable VR is a feedback DAC that
        # cannot gate power, so this must not sit inside that branch.
        trim_branch = body.find("isTrimOnlyHashVoltageBoard()")
        gate_wire = body.find("setHashPowerGateCallbacks")
        self.assertNotEqual(trim_branch, -1)
        self.assertLess(trim_branch, gate_wire)
        self.assertIn("hashPowerGateAvailable(registry)", body)

    def test_dvfs_callbacks_target_primary_voltage_control_vr(self):
        disable_body = extract_function_body(
            self.system_init,
            "static esp_err_t vrDisableCallback(void *ctx)",
        )
        enable_body = extract_function_body(
            self.system_init,
            "static esp_err_t vrEnableCallback(uint32_t voltage_mv, void *ctx)",
        )
        mining_body = extract_function_body(self.system_init, "static esp_err_t createMining()")

        # The regulator arrives as ctx: createMining() resolves the primary one once.
        for body in (disable_body, enable_body):
            self.assertIn("static_cast<PMVoltageRegulator::IVoltageRegulator *>(ctx)", body)
        self.assertIn("PMVoltageRegulator::findPrimaryVoltageControlVr(s_hash_engines.vrs, "
                      "s_hash_engines.vr_count)", mining_body)
        self.assertIn("setVrPowerCycleCallbacks(vrDisableCallback, vrEnableCallback, primary_vr)",
                      mining_body)

        # There is no voltage-adjust callback: a frequency change must never
        # recompute the VR setpoint from a V/F model. Voltage comes from the
        # mining-mode preset or an explicit override only.
        self.assertNotIn("voltageAdjustCallback", self.system_init)
        self.assertNotIn("setVoltageAdjustCallback", self.system_init)

    def test_create_mining_only_wires_dvfs_when_voltage_control_vr_exists(self):
        body = extract_function_body(
            self.system_init,
            "static esp_err_t createMining()",
        )
        self.assertIn("primary_vr =\n        PMVoltageRegulator::findPrimaryVoltageControlVr(", body)
        # One resolver and one list: no local copy of either.
        self.assertNotIn("findPrimaryVoltageControlVR", self.system_init)
        self.assertIn("if (primary_vr != nullptr)", body)
        self.assertIn("setVrPowerCycleCallbacks", body)

    def test_mining_result_matching_uses_recent_context_and_result_fields(self):
        # handleResult() runs these steps in its own body or in the helpers it calls; each pin
        # follows the code to its helper.
        body = extract_function_body(
            self.mining_coordinator,
            re.compile(
                r"void\s+MiningCoordinator::handleResult\s*\(\s*const\s+"
                r"PMAsic::MiningResult\s*&\s*result\s*,"
                r"\s*PMAsic::IAsicDriver\s*\*\s*asic\s*\)"
            ),
        )
        # The ring and its match are RecentWorkRing's.
        match = extract_function_body(self.recent_work_ring,
                                      "bool RecentWorkRing::findRecentWorkLocked(")
        validate = extract_function_body(self.mining_coordinator,
                                         "bool MiningCoordinator::validateHit(")
        context = extract_function_body(self.mining_coordinator,
                                        "static void applyResultContextToWork(")

        self.assertRegex(
            validate,
            re.compile(
                r"asic->recordNonceOutcome\s*\(\s*result\.chip_id\s*,\s*\*out_share_difficulty\s*\)"
            ),
            msg="handleResult() should report per-chip nonce outcomes to the ASIC driver.",
        )
        self.assertIn("work_ring_.findRecentWorkLocked(result, &work_snapshot, &matched_dispatch_seq)",
                      body)
        self.assertIn("validateHit(result, work_snapshot, asic, &share_difficulty, &validation_trace)",
                      body)

        self.assertRegex(
            match,
            re.compile(r"recent_works_idx_\s*\+\s*kRecentWorksSize\s*-\s*1U"),
            msg="handleResult() should scan recent works newest-first.",
        )
        self.assertRegex(
            match,
            re.compile(r"std::memcmp\s*\(\s*candidate\.extranonce2,\s*result\.extranonce2"),
            msg="handleResult() should match result extranonce2 against candidate work.",
        )
        self.assertRegex(
            context,
            re.compile(r"work->ntime\s*=\s*result\.ntime"),
            msg="handleResult() should validate using result-provided ntime when available.",
        )
        self.assertRegex(
            context,
            re.compile(r"work->extranonce2_len\s*=\s*result\.extranonce2_len"),
            msg="handleResult() should validate using result-provided extranonce2 context.",
        )
        # The context goes onto the work before the re-hash.
        self.assertLess(body.index("applyResultContextToWork(&work_snapshot, result)"),
                        body.index("validateHit(result,"))

    def test_coordinator_snapshots_asics_through_one_helper(self):
        # The asics_ copy with its truncation warning is one helper; every caller holds the mutex
        # around it.
        source = self.mining_coordinator
        self.assertEqual(source.count("ASIC snapshot truncated at %u entries"), 1)
        for signature, call in (
                ("void MiningCoordinator::applyAsicHitDifficulty(", "appendAsicsLocked(&asics_snapshot);"),
                ("uint64_t MiningCoordinator::getTotalHashrate()", "appendAsicsLocked(&snapshot);"),
                ("void MiningCoordinator::captureAsicSnapshot(", "appendAsicsLocked(asics_snapshot);"),
                ("esp_err_t MiningCoordinator::applyFrequencyChange(", "appendAsicsLocked(&snapshot);")):
            body = extract_function_body(source, signature)
            self.assertIn(call, body, msg=signature)
            self.assertLess(body.index("xSemaphoreTake(mutex_"), body.index(call), msg=signature)
            self.assertLess(body.index(call), body.index("xSemaphoreGive(mutex_)"), msg=signature)

    def test_coordinator_adopts_work_through_one_helper(self):
        # "Make current, then distribute" is one helper. The resume and new-job paths set has_work_;
        # rotation keeps it as it is.
        source = self.mining_coordinator
        # WorkDispatchState holds the work; it is adopted in two places.
        self.assertEqual(source.count("work_.adoptLocked("), 2)  # onNewWork + the helper
        self.assertIn("work_.adoptLocked(work, true,", extract_function_body(
            source, re.compile(r"esp_err_t MiningCoordinator::onNewWork\(const PMAsic::MiningWork &work, bool clean_jobs\)")))
        helper = extract_function_body(source, "void MiningCoordinator::adoptAndDistributeWork(")
        self.assertLess(helper.index("xSemaphoreGive(mutex_)"), helper.index("distributeWork(work, asics)"))
        self.assertIn("work_.adoptLocked(work, adoption == WorkAdoption::MARK_HAS_WORK,", helper)
        state = (ROOT_DIR / "components" / "mining" / "work_dispatch_state.cpp").read_text(
            encoding="utf-8")
        adopt = extract_function_body(state, "void WorkDispatchState::adoptLocked(")
        self.assertIn("if (mark_has_work)", adopt)
        rotate = extract_function_body(source, "void MiningCoordinator::rotateWorkIfDue(")
        self.assertEqual(rotate.count("WorkAdoption::KEEP_HAS_WORK"), 2)
        self.assertNotIn("MARK_HAS_WORK", rotate)
        dispatch = extract_function_body(source, "void MiningCoordinator::dispatchNewPoolJob(")
        self.assertRegex(dispatch, r"pdMS_TO_TICKS\(100\),\s*WorkAdoption::MARK_HAS_WORK")
        self.assertRegex(source, r"pdMS_TO_TICKS\(200\),\s*WorkAdoption::MARK_HAS_WORK")

    def test_pool_safe_hit_cap_is_written_once(self):
        # Clamp + power-of-two floor + minimum fallback is poolSafeHitCap(); the pool update and the
        # auto-tune cap both use it.
        autotune = (ROOT_DIR / "components" / "mining" / "hit_difficulty_autotune.cpp").read_text(
            encoding="utf-8")
        self.assertNotIn("floorPowerOfTwo(", self.mining_coordinator)
        self.assertIn("target = poolSafeHitCap(difficulty);", extract_function_body(
            self.mining_coordinator, "void MiningCoordinator::onDifficultyChange("))
        self.assertIn("poolSafeHitCap(pool_diff)", extract_function_body(
            autotune, "AutoTuneDecision HitDifficultyAutoTune::decide("))
        self.assertEqual(autotune.count("floorPowerOfTwo(static_cast<uint32_t>(diff_int))"), 1)

    def test_result_polling_pauses_and_resets_when_connectivity_is_unavailable(self):
        body = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::runPollPass(PollLoopState *state)",
        )
        self.assertIn("connectivity_ready", body)
        self.assertIn("connectivity_reset_pending_", body)
        self.assertIn("if (!connectivity_ready)", body)
        self.assertIn("handleConnectivityReset(asics_snapshot, queue)", body)
        reset = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::handleConnectivityReset(",
        )
        self.assertIn("resetWorkStateLocked()", reset)
        self.assertIn("connectivity_reset_pending_ = false;", reset)

    def test_mining_coordinator_knows_no_chip_names(self):
        # Since the S3 refactor every A3197-specific behaviour comes from the
        # IAsicDriver work-dispatch capability queries; a chip-model string in
        # the coordinator means a quirk leaked back out of its driver.
        self.assertNotIn("isAvalonA3197Asic", self.mining_coordinator)
        self.assertNotIn('"A3197"', self.mining_coordinator)
        self.assertNotIn("getChipModel() ==", self.mining_coordinator)

    def test_clean_jobs_flush_all_asic_buffers(self):
        body = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::dispatchNewPoolJob(",
        )
        clean_start = body.index("if (clean_job)")
        clean_end = body.index('ESP_LOGI(TAG, "Clean job: cleared recent works and ASIC buffers")')
        clean_block = body[clean_start:clean_end]

        self.assertIn("asic->flushWork()", clean_block)
        # Old results cannot match: the recent works are forgotten too.
        self.assertIn("work_ring_.clearLocked();", clean_block)
        self.assertNotIn(
            "isAvalonA3197Asic(asic)",
            clean_block,
            msg="clean_jobs invalidates old pool work, so A3197 buffers must be flushed too.",
        )

    def test_asic_hit_difficulty_follows_the_pool_in_one_assignment(self):
        body = extract_function_body(
            self.mining_coordinator,
            "void MiningCoordinator::onDifficultyChange(double difficulty)",
        )
        # The hit difficulty follows the pool; the floor itself is poolSafeHitCap().
        self.assertIn("target = poolSafeHitCap(difficulty);", body)
        self.assertNotIn("safe_cap", body)
        self.assertNotIn("independent from pool vardiff", body)

    def test_rejected_hits_are_not_rehashed_for_forensics(self):
        # A3197 bring-up debug re-hashed every sampled missed hit ~150 ways on the
        # mining task for one ESP_LOGD that the shipping log level filters out.
        self.assertNotIn("Hit rejected by validator", self.mining_coordinator)
        self.assertNotIn("kScalarProbes", self.mining_coordinator)
        self.assertNotIn("buildValidationHeader80", self.mining_coordinator)

    def test_pool_difficulty_is_one_atomic_value(self):
        # The receive task wrote the double unlocked when the mutex take timed
        # out, which tears on 32-bit Xtensa; the getter invented 1.0 on timeout.
        self.assertIn("std::atomic<double> current_difficulty_", self.mining_coordinator_h)
        self.assertIn("current_difficulty_.store(difficulty);", self.mining_coordinator)
        getter = extract_function_body(
            self.mining_coordinator, "double MiningCoordinator::getCurrentDifficulty() const"
        )
        self.assertNotIn("xSemaphoreTake", getter)

    def test_hashrate_units_have_one_table(self):
        # The stats log and the display status line each copied the H/s .. QH/s table and loop
        # (behaviour: test_hashrate_units.cpp).
        tasks = (ROOT_DIR / "main" / "task_manager.cpp").read_text(encoding="utf-8")
        self.assertIn("PMHelpers::scaleHashrate(coordinator->getTotalHashrate())",
                      extract_function_body(tasks, "void logMiningStats()"))
        self.assertNotIn('"KH/s"', tasks)

    def test_duplicate_nonces_are_dropped_before_validation_and_submit(self):
        # A re-reported nonce means the chip exhausted its template and is
        # re-walking it. Submitting earns a pool reject, and running the
        # reject-path diagnostics on every duplicate would swamp the mining
        # task. recordNonceOutcome must be skipped too: it is a host
        # scheduling fault, not silicon error, and would corrupt chip quality.
        body = extract_function_body(self.mining_coordinator,
                                     "void MiningCoordinator::handleResult(")
        # validateHit() holds both the re-hash and the per-chip outcome.
        validate_hit = extract_function_body(self.mining_coordinator,
                                             "bool MiningCoordinator::validateHit(")
        self.assertIn("PMPool::validateNonce(", validate_hit)
        self.assertIn("recordNonceOutcome(", validate_hit)
        self.assertNotIn("PMPool::validateNonce(", body)
        self.assertNotIn("recordNonceOutcome(", body)
        self.assertRegex(body, r"logDuplicateHit\(result\);\s*return;")
        dup_drop = body.index("logDuplicateHit(result);")
        self.assertLess(dup_drop, body.index("validateHit(result,"))
        self.assertLess(dup_drop, body.index("submitShare(result,"))

    def test_asic_reset_pins_are_configured_once_by_every_driver(self):
        # Initialize() runs on every hash-rail re-arm, and ESP-IDF 6.1 logs a second gpio_config()
        # on a pin as a conflict. Only A3197 guarded it; all four drivers now configure their
        # control pins through AsicOutputPin. BM1370 and BM1373 share
        # BM13xxDriverBase::initResetPin().
        asic = ROOT_DIR / "components" / "asic"
        for path, cls in (("a3197/a3197_driver.cpp", "A3197Driver"),
                          ("bm13xx/bm13xx_driver_base.cpp", "BM13xxDriverBase")):
            source = (asic / path).read_text(encoding="utf-8")
            body = extract_function_body(source, f"esp_err_t {cls}::initResetPin()")
            with self.subTest(driver=path):
                self.assertIn("reset_pin_.configureAndSet(config_.reset_pin, 1U)", body)
                self.assertNotIn("gpio_config(", body)
        a3197 = (asic / "a3197" / "a3197_driver.cpp").read_text(encoding="utf-8")
        self.assertIn("mode_pin_.configureAndSet(config_.mode_pin, 1U)", a3197)

    def test_handle_result_keeps_no_function_local_mutable_state(self):
        # Function-local statics in handleResult were hidden globals shared by every instance; the
        # duplicate-log timestamp is a member. The hit path is handleResult() and its steps.
        for signature in ("void MiningCoordinator::handleResult(",
                          "bool MiningCoordinator::checkDuplicateHitLocked(",
                          "void MiningCoordinator::logDuplicateHit(",
                          "bool MiningCoordinator::validateHit(",
                          "void MiningCoordinator::latchBlockFoundIfAny(",
                          "void MiningCoordinator::recordValidShare(",
                          "void MiningCoordinator::submitShare(",
                          "static void applyResultContextToWork("):
            body = extract_function_body(self.mining_coordinator, signature)
            with self.subTest(function=signature):
                self.assertIsNone(re.search(r"^\s*static (?!const|constexpr)", body, re.MULTILINE))
        # The share-statistics half of the hit path lives in ShareStats.
        for signature in ("ValidShareOutcome ShareStats::recordValidShareLocked(",
                          "void ShareStats::persistLifetimeBest(",
                          "void ShareStats::persistTopShares("):
            body = extract_function_body(self.share_stats, signature)
            with self.subTest(function=signature):
                self.assertIsNone(re.search(r"^\s*static (?!const|constexpr)", body, re.MULTILINE))
        # ... the work match in RecentWorkRing ...
        body = extract_function_body(self.recent_work_ring,
                                     "bool RecentWorkRing::findRecentWorkLocked(")
        self.assertIsNone(re.search(r"^\s*static (?!const|constexpr)", body, re.MULTILINE))
        # ... the version bits in VersionBitsWindow ...
        body = extract_function_body(
            (ROOT_DIR / "components" / "mining" / "version_bits_window.cpp").read_text(
                encoding="utf-8"),
            "void VersionBitsWindow::record(")
        self.assertIsNone(re.search(r"^\s*static (?!const|constexpr)", body, re.MULTILINE))
        # ... and the submit timestamp in PoolLatencyTracker.
        body = extract_function_body(self.pool_latency,
                                     "void PoolLatencyTracker::recordSubmitLocked(")
        self.assertIsNone(re.search(r"^\s*static (?!const|constexpr)", body, re.MULTILINE))
        duplicate_log = extract_function_body(self.mining_coordinator,
                                              "void MiningCoordinator::logDuplicateHit(")
        self.assertIn("last_dup_log_ms_ = dup_now_ms;", duplicate_log)
        self.assertIn("uint64_t last_dup_log_ms_ = 0;", self.mining_coordinator_h)

    def test_duplicate_identity_uses_dispatch_seq_not_ring_index(self):
        # The ring wraps every kRecentWorksSize dispatches, so the slot index would alias and report
        # false duplicates. The same nonce under a different extranonce2 is a legitimately different
        # share. Every dispatch goes in RecentWorkRing.
        self.assertIn("recent_work_seq_[recent_works_idx_] = ++work_dispatch_seq_;",
                      extract_function_body(self.recent_work_ring,
                                            "void RecentWorkRing::recordDispatchLocked("))
        self.assertIn("work_ring_.recordDispatchLocked(work);",
                      extract_function_body(self.mining_coordinator,
                                            "void MiningCoordinator::distributeWork("))
        # The history is AdaptiveWorkRotation's: the coordinator hands it the matched dispatch
        # sequence, and the key is built from it.
        self.assertIn("work_rotation_.recordHitLocked(matched_dispatch_seq, result.nonce,",
                      self.mining_coordinator)
        record = extract_function_body(self.adaptive_work_rotation,
                                       "bool AdaptiveWorkRotation::recordHitLocked(")
        self.assertIn("isDuplicateNonceLocked(dispatch_seq, nonce, version_bits)", record)
        key = extract_function_body(self.adaptive_work_rotation,
                                    "bool AdaptiveWorkRotation::isDuplicateNonceLocked(")
        self.assertIn("static_cast<uint64_t>(dispatch_seq) * kNonceHashMultiplier", key)
        self.assertIn("static_cast<uint64_t>(version_bits)", key)

    def test_adaptive_rotation_counts_hits_not_elapsed_time(self):
        # Hit rate is set by the pool's difficulty, not by us: at diff 16384 a single-chip board
        # produces ~2 hits a minute, so any "N hits per 30 s" gate is unreachable and the loop would
        # sit inert. test_adaptive_work_rotation pins the counts.
        for name in ("noteHitForRotationLocked", "relaxWorkRotationLocked"):
            self.assertIn(name, self.adaptive_work_rotation)
        self.assertIn("kCleanHitsBeforeRelax", self.adaptive_work_rotation)
        self.assertIn("kDuplicatesBeforeTighten", self.adaptive_work_rotation)
        # The relax runs from the 30 s window, never from a timer of its own.
        window = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::closeTelemetryWindowIfDue(")
        self.assertIn("work_rotation_.relaxWorkRotationLocked();", window)

    def test_adaptive_rotation_only_ever_tightens(self):
        # 500 ms is the safe default; adaptation must never exceed it. Worst case the device spends
        # more UART and CPU, which is the cheap direction to be wrong in.
        relax = extract_function_body(self.adaptive_work_rotation,
                                      "void AdaptiveWorkRotation::relaxWorkRotationLocked(")
        self.assertIn("ceiling = default_work_rotation_ms_;", relax)
        self.assertIn("if (work_rotation_interval_ms_ >= ceiling)", relax)
        # Never relax back into a rate already known to cause duplicates, or
        # the loop oscillates instead of converging.
        self.assertIn("last_bad_rotation_ms_", relax)
        tighten = extract_function_body(self.adaptive_work_rotation,
                                        "void AdaptiveWorkRotation::noteHitForRotationLocked(")
        self.assertIn("next = kMinAdaptiveRotationMs;", tighten)
        # Tightening is immediate, relaxing needs a long clean run.
        self.assertIn("clean_hits_since_change_ = 0U;", tighten)

    def test_zero_version_mask_is_written_not_skipped(self):
        # With version_mask 0 the host validates on the unrolled version and
        # omits the 6th submit param, so the chip must be told to stop rolling.
        # 0xA4 = 0x90000000 does that. Skipping the write leaves it rolling
        # into a host that ignores the bits and fails every nonce.
        start = self.mining_coordinator.find("void MiningCoordinator::distributeWork(")
        self.assertNotEqual(start, -1)
        body = self.mining_coordinator[start:start + 6000]
        self.assertIn("asic->setVersionMask(work.version_mask);", body)
        self.assertNotIn("if (work.version_mask == 0U)", body)

    def test_every_rail_re_enable_uses_the_configured_rail_voltage(self):
        # The maintenance recovery re-enable read NVS alone and passed 0 mV to the VR enable
        # callback while asic_voltage was missing; the other two paths fell back to the board
        # default. One source now.
        coordinator = self.mining_coordinator
        self.assertNotIn("resolveCurrentAsicVoltageMv", coordinator)
        self.assertNotIn("boardDefaultAsicVoltageMv", coordinator)
        # The third, the VR-cycled clock change, moved into DvfsController.
        self.assertEqual(coordinator.count("DvfsController::configuredRailMv()"), 2)
        chain = extract_function_body(self.dvfs_controller,
                                      "esp_err_t DvfsController::applyChainFrequency(")
        self.assertLess(chain.index("configuredRailMv()"),
                        chain.index("rail_on(configured_voltage, rail_ctx)"))
        recovery = coordinator[coordinator.index("if (ctx.vr_disabled && enable_cb != nullptr)"):]
        recovery = recovery[:recovery.index("recover_err = enable_cb(voltage_mv, cb_ctx);")]
        self.assertIn("DvfsController::configuredRailMv()", recovery)
        arm = extract_function_body(coordinator, "void MiningCoordinator::armHashEngines(")
        self.assertLess(arm.index("DvfsController::configuredRailMv()"),
                        arm.index("enable_cb(voltage_mv, cb_ctx)"))
        self.assertIn("DvfsController::configuredRailMv()", self.device_gateway)

    def test_mining_coordinator_tracks_and_persists_best_difficulty_metrics(self):
        self.assertIn("uint64_t MiningCoordinator::getBestDifficultySession() const", self.mining_coordinator)
        self.assertIn("uint64_t MiningCoordinator::getBestDifficultyLifetime() const", self.mining_coordinator)
        # The records and their NVS keys are ShareStats', owned by value.
        self.assertIn("ShareStats share_stats_", self.mining_coordinator_h)
        self.assertNotIn("NVS_KEY_", self.mining_coordinator)
        self.assertNotIn("ConfigManager", self.mining_coordinator)
        # Exact uint64 lifetime best; the legacy u32 key is read once for migration only.
        self.assertIn('NVS_KEY_BEST_DIFFICULTY_LIFETIME = "m_best_diff64"', self.share_stats)
        self.assertIn('NVS_KEY_BEST_DIFFICULTY_LIFETIME_LEGACY = "m_best_diff"', self.share_stats)
        self.assertIn("cfg.getUint32(NVS_KEY_BEST_DIFFICULTY_LIFETIME_LEGACY", self.share_stats)
        # Never written: its definition and that one read are its only uses.
        self.assertEqual(self.share_stats.count("NVS_KEY_BEST_DIFFICULTY_LIFETIME_LEGACY"), 2)
        self.assertIn("cfg.getUint64(NVS_KEY_BEST_DIFFICULTY_LIFETIME,", self.share_stats)
        self.assertIn("cfg.setUint64(NVS_KEY_BEST_DIFFICULTY_LIFETIME,", self.share_stats)
        self.assertIn("uint64_t best_difficulty_session_", self.share_stats_h)
        self.assertIn("uint64_t best_difficulty_lifetime_", self.share_stats_h)
        # validateNonce() difficulty saturates at UINT32_MAX; best-share tracking uses the exact hash.
        record = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::recordValidShare(")
        self.assertIn("PMPool::hashToDifficulty64(validation_trace.hash)", record)
        # The NVS writes run after the mutex is released, never under it.
        self.assertLess(record.index("xSemaphoreGive(mutex_);"),
                        record.index("ShareStats::persistLifetimeBest("))
        self.assertLess(record.index("xSemaphoreGive(mutex_);"),
                        record.index("ShareStats::persistTopShares("))

    def test_mining_coordinator_tracks_and_persists_top_shares(self):
        self.assertIn('NVS_KEY_TOP_SHARES = "m_top_shares"', self.share_stats)
        self.assertIn("cfg.getBlob(NVS_KEY_TOP_SHARES,", self.share_stats)
        self.assertIn("cfg.setBlob(NVS_KEY_TOP_SHARES,", self.share_stats)
        # The validated work's ntime, from recordValidShare() into ShareStats.
        record = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::recordValidShare(")
        self.assertIn("share_stats_.recordValidShareLocked(share_difficulty_exact, work.ntime)",
                      record)
        insert = extract_function_body(self.share_stats,
                                       "ValidShareOutcome ShareStats::recordValidShareLocked(")
        self.assertIn("shareScoreboardInsert(&top_shares_, share_difficulty_exact, ntime)", insert)
        self.assertIn("recordValidShare(work_snapshot, validation_trace)",
                      extract_function_body(self.mining_coordinator,
                                            "void MiningCoordinator::handleResult("))
        self.assertIn("size_t getTopShares(ShareScoreboardEntry *out, size_t max_count) const;",
                      self.mining_coordinator_h)
        self.assertIn("ShareScoreboard top_shares_", self.share_stats_h)

    def test_hit_difficulty_autotune_samples_under_the_lock_and_applies_outside(self):
        # HitDifficultyAutoTune owns the streaks and the timers, by value; its numbers are pinned by
        # test_hit_difficulty_autotune. The coordinator reads the chips and applies the change with
        # the mutex released.
        self.assertIn("HitDifficultyAutoTune autotune_", self.mining_coordinator_h)
        tune = extract_function_body(self.mining_coordinator,
                                     "void MiningCoordinator::autoTuneAsicHitDifficulty(")
        sample = tune.index("autotune_.takeSampleDueLocked(now_ms)")
        self.assertLess(tune.rindex("xSemaphoreTake(mutex_", 0, sample), sample)
        occupancy = tune.index("getResultQueueOccupancyPercent()")
        observe = tune.index("autotune_.observeLocked(max_occupancy_percent, now_ms)")
        self.assertLess(sample, occupancy)
        self.assertLess(occupancy, observe)
        # Chip I/O and the apply never run under the mutex: each locked step gives
        # the mutex straight back, on every path.
        self.assertRegex(tune, r"autotune_\.takeSampleDueLocked\(now_ms\);\s*"
                               r"xSemaphoreGive\(mutex_\);")
        self.assertRegex(tune, r"autotune_\.observeLocked\(max_occupancy_percent, now_ms\);\s*"
                               r"xSemaphoreGive\(mutex_\);")
        self.assertLess(observe, tune.index("HitDifficultyAutoTune::decide("))
        self.assertLess(tune.index("autotune_.noteAdjustedLocked(now_ms)"),
                        tune.index('applyAsicHitDifficulty(decision.target, "auto-tune")'))
        # Every reset path settles the tuner again.
        for signature in ("esp_err_t MiningCoordinator::start(",
                          "esp_err_t MiningCoordinator::stop(",
                          "void MiningCoordinator::resetWorkStateLocked("):
            with self.subTest(function=signature):
                self.assertIn("autotune_.reset();",
                              extract_function_body(self.mining_coordinator, signature))

    def test_version_bits_are_counted_for_every_hit_and_reported_per_window(self):
        # VersionBitsWindow owns the window, by value, poll task only. Every matched, non-duplicate
        # hit counts, valid share or not; the 30 s window logs it and starts a new one.
        self.assertIn("VersionBitsWindow version_bits_", self.mining_coordinator_h)
        body = extract_function_body(self.mining_coordinator,
                                     "void MiningCoordinator::handleResult(")
        self.assertGreater(body.index("version_bits_.record(result.version_bits);"),
                           body.index("if (is_valid_share)"))
        self.assertNotRegex(body, r"if \(is_valid_share\)\s*\{[^}]*version_bits_\.record")
        window = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::logAndResetVersionBitsWindow(")
        self.assertIn("version_bits_.rollingStuck()", window)
        self.assertLess(window.index("Version bits: no results in window"),
                        window.index("version_bits_.reset();"))
        self.assertIn("logAndResetVersionBitsWindow();",
                      extract_function_body(self.mining_coordinator,
                                            "void MiningCoordinator::closeTelemetryWindowIfDue("))

    def test_pool_latency_is_timed_from_the_submit_to_the_response(self):
        # PoolLatencyTracker owns the submit timestamps, by value, under the coordinator's mutex.
        # The stamp is queued before the callback sends.
        self.assertIn("PoolLatencyTracker pool_latency_", self.mining_coordinator_h)
        submit = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::submitShare(")
        self.assertLess(submit.index("pool_latency_.recordSubmitLocked("),
                        submit.index("cb(enriched, cb_ctx);"))
        # Both answers from the pool close the oldest submit.
        for signature in ("void MiningCoordinator::onShareAccepted(",
                          "void MiningCoordinator::onShareRejected("):
            body = extract_function_body(self.mining_coordinator, signature)
            with self.subTest(function=signature):
                self.assertIn("notePoolResponseLocked();", body)
        # A connectivity or maintenance work reset forgets the queued submits.
        reset = extract_function_body(self.mining_coordinator,
                                      "void MiningCoordinator::resetWorkStateLocked(")
        self.assertIn("pool_latency_.resetLocked();", reset)

    def test_celebration_latches_are_set_where_the_share_proves_them(self):
        # The block-found and personal-best moments are CelebrationLatches', owned by value and set
        # under the coordinator's mutex.
        self.assertIn("CelebrationLatches latches_", self.mining_coordinator_h)
        latch = extract_function_body(self.mining_coordinator,
                                      "void MiningCoordinator::latchBlockFoundIfAny(")
        self.assertLess(latch.index("hashMeetsTarget(validation_trace.hash, block_target)"),
                        latch.index("latches_.latchBlockFoundLocked(found_ms)"))
        record = extract_function_body(self.mining_coordinator,
                                       "void MiningCoordinator::recordValidShare(")
        # A new lifetime best, but not the very first share, which beats nothing.
        self.assertIn("outcome.new_lifetime_best && (outcome.previous_lifetime_best > 0U)", record)
        self.assertLess(record.index("latches_.latchPersonalBestLocked(outcome.previous_lifetime_best"),
                        record.index("xSemaphoreGive(mutex_);"))


class LoggingTests(SystemSources, unittest.TestCase):
    """The TCP log mirror's snapshot API."""

    def test_tcp_log_mirror_exposes_recent_log_snapshot_api(self):
        self.assertIn("struct LogEntry", self.tcp_log_mirror_h)
        self.assertIn("getRecentLogs(LogEntry *out_entries", self.tcp_log_mirror_h)
        self.assertIn("esp_err_t TcpLogMirror::getRecentLogs", self.tcp_log_mirror_cpp)
        self.assertIn("appendHistory(packet)", self.tcp_log_mirror_cpp)


class BootOrderTests(SystemSources, unittest.TestCase):
    """systemInit(): boot phases, composition root and recovery paths."""

    def test_create_web_ui_selects_platform_from_board_config(self):
        body = extract_function_body(self.system_init, "static esp_err_t createWebUI()")
        self.assertIn("BoardConfig::getWebUiConfig()", body)
        self.assertIn('std::strcmp(web_ui_platform, "http_server") == 0', body)
        # Pool saves reach the supervisor through the gateway's hook; the web
        # server's own callback was never called and is gone.
        self.assertNotIn("setPoolReconnectCallback", body)
        self.assertIn("Unsupported web_ui platform", body)

    def test_system_init_creates_display_before_web_ui(self):
        body = boot_sequence(self.system_init)

        display_pos = body.find("DriverBringup::createDisplay(")
        web_pos = body.find("createWebUI()")
        self.assertNotEqual(display_pos, -1, msg="systemInit() missing createDisplay()")
        self.assertNotEqual(web_pos, -1, msg="systemInit() missing createWebUI()")
        self.assertLess(
            display_pos,
            web_pos,
            msg="createDisplay() should run before createWebUI()",
        )

    def test_optional_display_and_led_failures_raise_their_own_codes(self):
        # A dead display or LED string raised the generic peripheral_init_failed, so
        # display_init_failed and led_init_failed were never raised.
        helper = extract_function_body(self.optional_bringup, "void raiseOptionalComponentFault(")
        for comp_type, code in (("display", "DISPLAY_INIT_FAILED"), ("pixel_led", "LED_INIT_FAILED")):
            test_pos = helper.find('std::strcmp(type, "%s") == 0' % comp_type)
            self.assertGreaterEqual(test_pos, 0, comp_type)
            code_pos = helper.find("FaultCode::%s" % code, test_pos)
            self.assertGreater(code_pos, test_pos, code)
            self.assertNotIn("std::strcmp(type,", helper[test_pos + 1:code_pos], code)
        self.assertIn("FaultCode::PERIPHERAL_INIT_FAILED", helper)

    def test_hash_bring_up_failure_degrades_the_boot(self):
        body = boot_sequence(self.system_init)
        # Every hash bring-up failure after the rail's start goes through degradeHashBoot(),
        # which returns false on boards that cannot gate (then it is fatal).
        for stage in ('"vr_start"', '"asic_init"', '"asic_start"'):
            self.assertIn("degradeHashBoot(registry, err, %s" % stage, body)
        self.assertIn("if (!hash_degraded)", body)
        helper = extract_function_body(self.system_init, "static bool degradeHashBoot(")
        self.assertIn("hashPowerGateAvailable(registry)", helper)
        self.assertIn("notifyHashPowerGatedAtBoot()", helper)
        self.assertIn("setIntendedFrequency(", helper)
        # A clean arm clears the boot's no-chips fault.
        arm = extract_function_body(self.mining_coordinator, "void MiningCoordinator::noteGateArmResultLocked(")
        self.assertIn("FaultCode::ASIC_NO_CHIPS", arm)

    def test_system_init_honors_mixed_asic_power_sequence_order(self):
        body = boot_sequence(self.system_init)

        aux_init = body.find('registry.initializeByType("vr_aux")')
        aux_start = body.find('registry.startByType("vr_aux")')
        vr_init = body.find('registry.initializeByType("vr")')
        asic_after_init = body.find("asic_comps, PMAsic::PowerSequence::VR_AFTER_INIT);")
        vr_start = body.find('registry.startByType("vr")')
        asic_before_init = body.find("asic_comps, PMAsic::PowerSequence::VR_BEFORE_INIT);")
        asic_start = body.find('registry.startByType("asic")')

        self.assertTrue(
            min(aux_init, aux_start, vr_init, asic_after_init, vr_start, asic_before_init, asic_start) >= 0
        )
        self.assertLess(aux_init, aux_start)
        self.assertLess(aux_start, vr_init)
        self.assertLess(vr_init, asic_after_init)
        self.assertLess(asic_after_init, vr_start)
        self.assertLess(vr_start, asic_before_init)
        self.assertLess(asic_before_init, asic_start)

    def test_create_voltage_regulators_registers_auxiliary_rails_separately(self):
        body = extract_function_body(driver_bringup_source(), "esp_err_t createVoltageRegulators(")
        self.assertIn("getVoltageRegulatorComponentType(vr_cfg)", body)
        self.assertIn("registry.registerComponent(component_type, driver", body)
        self.assertIn('"vr_aux"', self.system_init)

    def test_persisted_settings_apply_after_asic_start(self):
        body = boot_sequence(self.system_init)

        asic_start = body.find('registry.startByType("asic")')
        apply_settings = body.find("applyPersistedVrRuntime(persisted_settings)")

        self.assertNotEqual(asic_start, -1)
        self.assertNotEqual(apply_settings, -1)
        self.assertLess(
            asic_start,
            apply_settings,
            msg="Persisted settings should be applied only after ASICs are started",
        )

    def test_system_init_loads_persisted_settings_after_config_init(self):
        body = boot_sequence(self.system_init)

        cfg_init = body.find("cfg_mgr.initialize()")
        load_persisted = body.find("DvfsController::loadPersistedAtBoot()")

        self.assertNotEqual(cfg_init, -1, msg="systemInit() should initialize ConfigManager")
        self.assertNotEqual(
            load_persisted,
            -1,
            msg="systemInit() should load persisted settings after reset handling",
        )
        self.assertLess(
            cfg_init,
            load_persisted,
            msg="Persisted settings load should happen after ConfigManager initialization",
        )

    def test_factory_reset_restores_shipped_defaults_and_restarts(self):
        # The worker lives in PMCore::FactoryReset; its sequence is host-tested
        # (test_factory_reset.cpp). These pin the firmware wiring.
        factory_reset = (ROOT_DIR / "components" / "core"
                         / "factory_reset.cpp").read_text(encoding="utf-8")
        worker_body = extract_function_body(
            factory_reset, "void FactoryReset::workerTask(void *arg)")
        request_body = extract_function_body(factory_reset, "bool FactoryReset::request()")
        start_body = extract_function_body(factory_reset, "void FactoryReset::startWorker()")
        execute_body = extract_function_body(factory_reset, "void FactoryReset::execute()")
        # The wipe itself is eraseSettings(), shared with the OTA factory_reset path.
        erase_body = extract_function_body(
            factory_reset,
            "esp_err_t FactoryReset::eraseSettings(ConfigManager &cfg_mgr, bool reseed_defaults)")

        self.assertIn("DRAM_ATTR StackType_t s_task_stack", factory_reset)
        self.assertIn("self->execute()", worker_body)
        self.assertIn("ulTaskNotifyTake", worker_body)
        self.assertIn("xTaskNotifyGive(task_handle_)", request_body)
        self.assertIn("eraseSettings(cfg_mgr, true)", execute_body)
        self.assertIn("cfg_mgr.eraseAll()", erase_body)
        self.assertIn("applyShippedNvsDefaults(cfg_mgr)", erase_body)
        self.assertIn("deps_.forget_network(deps_.forget_network_ctx)", execute_body)
        self.assertIn("NVS restored to shipped defaults, restarting", execute_body)
        self.assertIn("esp_restart()", execute_body)
        # Hash power is quiesced first, the erase is retried, and a failure still
        # restarts (reported on the next boot) instead of leaving the miner offline.
        self.assertLess(execute_body.index('runCoordinatedQuiesce("factory reset"'),
                        execute_body.index("deps_.forget_network("))
        self.assertLess(execute_body.index("deps_.forget_network("),
                        execute_body.index("eraseSettings(cfg_mgr, true)"))
        self.assertIn("kEraseAttempts", erase_body)
        self.assertIn("bootRecordMarkFactoryResetFailed()", erase_body)
        self.assertNotIn("return;", execute_body)
        # The worker exists from boot, and the web remedy is registered with it.
        self.assertIn("xTaskCreateStatic(", start_body)
        self.assertIn("registerFaultActionHandler(FaultAction::FACTORY_RESET", start_body)
        self.assertIn("PMCore::FactoryReset::instance().startWorker();", self.system_init)
        # The network step: system_init binds the Wi-Fi manager once it exists.
        forget_body = extract_function_body(
            self.system_init, "static void forgetWifiNetwork(void *ctx)")
        self.assertIn("wifi_mgr->stop()", forget_body)
        self.assertIn("clearPersistedCredentials()", forget_body)
        wifi_body = extract_function_body(self.system_init, "static esp_err_t createWiFi()")
        self.assertIn("factory_reset_deps.forget_network_ctx = s_wifi_manager;", wifi_body)
        self.assertIn("PMCore::FactoryReset::instance().bind(factory_reset_deps);", wifi_body)
        self.assertNotIn("FactoryResetTask", self.system_init)

    def test_apply_persisted_settings_targets_all_vrs_and_asics(self):
        # Split so the hash-power arm path can re-apply the VR half alone: startByType("vr")
        # programs config_.default_voltage, so NVS has to win again after every rail bring-up. The
        # ASIC half needs a live chain and is applied separately. DvfsController applies them over
        # every component bindDvfsController() handed it: all "vr" and all "asic" components,
        # collected once and shared with the gateway's bind.
        binder = extract_function_body(
            self.system_init,
            "static void bindDvfsController(PMCore::ComponentRegistry &registry)",
        )
        self.assertIn("deps.asics = s_hash_engines.asics;", binder)
        self.assertIn("deps.vrs = s_hash_engines.vrs;", binder)
        collector = extract_function_body(
            self.system_init,
            "static void collectHashEngines(PMCore::ComponentRegistry &registry)",
        )
        self.assertIn('collectComponentsOfType(registry, "vr", s_hash_engines.vrs,', collector)
        self.assertIn('collectComponentsOfType(registry, "asic", s_hash_engines.asics,', collector)
        boot = boot_sequence(self.system_init)
        self.assertLess(boot.index("err = DriverBringup::createASICs(&s_drivers);"),
                        boot.index("collectHashEngines(registry);"))
        self.assertLess(boot.index("collectHashEngines(registry);"), boot.index("err = createMining();"))
        gateway_binder = extract_function_body(self.system_init,
                                               "static esp_err_t bindGatewayDeps()")
        self.assertIn("deps.asics = s_hash_engines.asics;", gateway_binder)
        self.assertIn("deps.vrs = s_hash_engines.vrs;", gateway_binder)
        vr_runtime = extract_function_body(
            self.dvfs_controller,
            "void DvfsController::applyPersistedVrRuntime(",
        )
        self.assertIn("applyVoltageToRail(", vr_runtime)
        self.assertIn("setVoltageTrimSteps", vr_runtime)
        asic = extract_function_body(
            self.dvfs_controller,
            "void DvfsController::applyPersistedAsicFrequency(",
        )
        self.assertIn("for (size_t i = 0U; i < asic_count_; i++)", asic)
        loop = extract_function_body(
            self.dvfs_controller,
            "DvfsController::VrOutcome DvfsController::forEachControlVr(",
        )
        self.assertIn("for (size_t i = 0U; i < vr_count_; i++)", loop)
        self.assertIn("supportsVoltageControl()", loop)

    def test_vr_frequency_applied_before_vr_init(self):
        body = boot_sequence(self.system_init)
        bind = body.find("bindDvfsController(registry)")
        apply_freq = body.find("applyPersistedBeforeVrInit(persisted_settings)")
        self.assertNotEqual(bind, -1)
        self.assertLess(bind, apply_freq)
        vr_init = body.find('registry.initializeByType("vr")')
        vr_start = body.find('registry.startByType("vr")')
        self.assertNotEqual(apply_freq, -1)
        self.assertNotEqual(vr_init, -1)
        self.assertNotEqual(vr_start, -1)
        self.assertLess(
            apply_freq,
            vr_init,
            msg="Persisted VR frequency should be applied before VR register programming",
        )
        self.assertLess(vr_init, vr_start)

        helper_body = extract_function_body(
            self.dvfs_controller,
            "void DvfsController::applyPersistedBeforeVrInit(",
        )
        self.assertIn("setSwitchingFrequencyKHz", helper_body)
        self.assertIn("setSlewRateMvPerUs", helper_body)

    def test_boot_hash_power_gate_runs_after_persisted_settings(self):
        body = boot_sequence(self.system_init)
        applied = body.find("applyPersistedAsicFrequency(persisted_settings);")
        gated = body.find("applyBootHashPowerGate(registry)")
        self.assertNotEqual(applied, -1)
        self.assertNotEqual(gated, -1)
        # Order is load-bearing: the arm path restores asic->getFrequency(),
        # which must already hold the persisted value.
        self.assertLess(applied, gated)
        # Only the no-credentials case pays a boot rail cycle.
        self.assertIn("nvsHasWifiCredentials()", body)
        # self_test needs a live rail, so its NVS read must precede Phase 4c.
        self_test_read = body.find("cfg.getBool(PMGateway::NVS_KEY_SELF_TEST")
        self.assertNotEqual(self_test_read, -1)
        self.assertLess(self_test_read, body.find("Phase 4c: Power sequencing"))

    def test_registry_lists_become_typed_arrays_in_one_place(self):
        # The registry-list-to-typed-array loop was written per consumer (hash rails, DVFS lists,
        # primary VR, supervisor binds). One template does it; the hash lists are taken once and
        # shared.
        code = scrub_comments_and_literals(self.system_init)
        self.assertEqual(len(re.findall(r"static_cast<T \*>\(comp\)", self.system_init)), 1)
        for gone in ("HashRails", "s_hash_rails", "resolveHashRails", "findPrimaryVoltageControlVR"):
            self.assertIsNone(re.search(r"\b%s\b" % gone, code), msg=gone)
        self.assertEqual(code.count("collectHashEngines(registry);"), 1)
        supervisor = extract_function_body(self.system_init,
                                           "static void bindPowerSupervisor(PMCore::ComponentRegistry &registry)")
        self.assertIn("deps.hash_vrs = s_hash_engines.vrs;", supervisor)
        self.assertIn("deps.asics = s_hash_engines.asics;", supervisor)
        self.assertNotIn("for (", supervisor)
        # The supervisor itself has no copy of the adapter (it is bound).
        power_supervisor = (ROOT_DIR / "components" / "supervision"
                            / "power_supervisor.cpp").read_text(encoding="utf-8")
        self.assertNotIn("getAllVoltageRegulatorComponents", power_supervisor)

    def test_setup_ble_wifi_is_bound_by_the_composition_root(self):
        # The BLE service must not look the Wi-Fi manager up by name in initialize().
        ble = (ROOT_DIR / "components" / "bluetooth" / "setup_ble_service.cpp").read_text(
            encoding="utf-8")
        self.assertNotIn("ComponentRegistry::instance()", ble)
        init = extract_function_body(ble, "esp_err_t SetupBleService::initialize()")
        self.assertIn("if (wifi_ == nullptr)", init)
        self.assertIn("return ESP_ERR_INVALID_STATE;", init)
        create = extract_function_body(driver_bringup_source(), "esp_err_t createBleService(")
        self.assertIn("setup_ble.bind(lists->wifi);", create)
        # Bound after it is registered, so a failed registration leaves nothing half-wired.
        self.assertLess(create.index('registerComponent("bluetooth", &setup_ble)'),
                        create.index("setup_ble.bind(lists->wifi);"))
        # createWiFi() (which fills lists->wifi) runs before the BLE service is created.
        boot = boot_sequence(self.system_init)
        self.assertLess(boot.index("err = createWiFi();"),
                        boot.index("err = DriverBringup::createBleService(&s_drivers);"))

    def test_http_server_collaborators_are_bound_by_the_composition_root(self):
        # The handlers must not look the gateway, Wi-Fi manager and log mirror up by name on every
        # request.
        server = HTTP_SERVER.read_text(encoding="utf-8")
        self.assertNotIn("ComponentRegistry::instance()", server)
        self.assertIn("return s_deps.gateway;",
                      extract_function_body(server, "static PMGateway::DeviceGateway *getDeviceGateway()"))
        self.assertIn("return s_deps.wifi;",
                      extract_function_body(server, "static PMWifi::WiFiManager *getWiFiManager()"))
        bind = extract_function_body(server, "void HttpServer::bind(const HttpServerDeps &deps)")
        self.assertIn("s_deps.gateway = deps.gateway;", bind)
        self.assertIn("s_deps.wifi = deps.wifi;", bind)
        self.assertIn("s_deps.ota = deps.ota;", bind)
        create = extract_function_body(self.system_init, "static esp_err_t createWebUI()")
        self.assertIn("web_deps.gateway = s_device_gateway;", create)
        self.assertIn("web_deps.wifi = s_wifi_manager;", create)
        # The OTA domain is one object the composition root owns and binds.
        self.assertIn("web_deps.ota = &otaManager();", create)
        self.assertIn("PMWebUI::HttpServer::bind(web_deps);", create)
        self.assertIn("return s_deps.ota;",
                      extract_function_body(server, "static PMOta::OtaManager *getOtaManager()"))
        self.assertIn("ota->isEnabled()", extract_function_body(server, "static bool isOtaEnabled()"))
        self.assertIn("EXT_RAM_BSS_ATTR static std::optional<PMOta::OtaManager> s_ota_manager;", self.system_init)
        # Bound in Phase 3, so safe mode (which starts web_ui after a later failure) has them.
        boot = boot_sequence(self.system_init)
        self.assertLess(boot.index("err = createGateway();"), boot.index("err = createWebUI();"))
        self.assertLess(boot.index("err = createWiFi();"), boot.index("err = createWebUI();"))

    def test_self_test_checks_the_parts_the_composition_root_hands_it(self):
        # The self-test looked VRs, ASICs, thermal and the display up by type.
        source = (ROOT_DIR / "main" / "self_test.cpp").read_text(encoding="utf-8")
        self.assertNotIn("ComponentRegistry", source)
        self.assertIn("deps.vrs[i]", source)
        self.assertIn("deps.asics[i]", source)
        self.assertIn("PMThermal::ThermalController *controller = deps.thermal;", source)
        self.assertIn("PMDisplay::IDisplayDriver *display = deps.display;", source)
        boot = boot_sequence(self.system_init)
        for line in ("self_test_deps.vrs = s_hash_engines.vrs;",
                     "self_test_deps.vr_count = s_hash_engines.vr_count;",
                     "self_test_deps.asics = s_hash_engines.asics;",
                     "self_test_deps.asic_count = s_hash_engines.asic_count;",
                     "self_test_deps.thermal =",
                     "self_test_deps.display = (s_drivers.display_count > 0U) ? s_drivers.displays[0] : nullptr;"):
            self.assertIn(line, boot)
        self.assertIn("displaySelfTestReport(ctx->deps->display, *ctx->report);", source)
        # s_hash_engines is filled by collectHashEngines() in Phase 3, before Phase 5.
        self.assertLess(boot.index("collectHashEngines(registry);"),
                        boot.index("runSelfTestOnOwnTask(self_test_deps, &s_self_test_report);"))

    def test_known_work_probe_maps_by_job_and_an_empty_window_does_not_fail(self):
        # The A3197 rolls extranonce2 itself and reports no hit before the coordinator runs, so a
        # missing hit must not fail the self-test.
        source = (ROOT_DIR / "main" / "self_test.cpp").read_text(encoding="utf-8")
        asics = extract_function_body(source, "static void testASICs(")
        # The probe itself is shared with the production-test image (asic/known_work_probe).
        probe_source = (ROOT_DIR / "components" / "asic" / "known_work_probe.cpp").read_text(
            encoding="utf-8")
        probe = extract_function_body(probe_source, "esp_err_t runKnownWorkProbe(")
        self.assertIn("PMAsic::runKnownWorkProbe(asic, PMAsic::kKnownWorkProbeWindowMs, false, &probe)",
                      asics)
        self.assertIn("pdMS_TO_TICKS(window_ms)", probe)
        mapped = probe.index("if (result.job_id == known_work.job_id)")
        self.assertLess(mapped, probe.index("std::memcmp(result.extranonce2, known_work.extranonce2"))
        self.assertIn('TestResult::SKIP, TestSeverity::WARNING,\n                     "no hit in probe window"',
                      asics.replace("\r\n", "\n"))
        self.assertNotIn('TestResult::FAIL, TestSeverity::CRITICAL,\n                     "no hit in probe window"',
                         asics.replace("\r\n", "\n"))
        # The work has no rebuild context, so the A3197 dispatches it once and drops it if that
        # comes before work mode and the PLL relatch. It is resubmitted inside the window.
        window = probe[probe.index("while ((xTaskGetTickCount() - probe_start)"):mapped]
        self.assertIn("pdMS_TO_TICKS(kKnownWorkResubmitMs)", window)
        self.assertIn("(void)asic->submitWork(&known_work);", window)

    def test_self_test_runs_off_the_main_task(self):
        # The checks do not fit the main task's 3,584 B stack: they would overflow it and reset-loop
        # a self_test=1 boot into safe mode.
        source = (ROOT_DIR / "main" / "self_test.cpp").read_text(encoding="utf-8")
        body = extract_function_body(source, "esp_err_t runSelfTestOnOwnTask(")
        self.assertIn("PMHelpers::createTaskWithDomain(", body)
        self.assertIn("PMHelpers::TaskMemoryDomain::Ui", body)  # a PSRAM stack
        self.assertIn("ulTaskNotifyTake(pdTRUE, portMAX_DELAY);", body)
        task = extract_function_body(source, "void selfTestTask(void *arg)")
        for call in ("ctx->result = runSelfTest(*ctx->deps, ctx->report);",
                     "logSelfTestReport(*ctx->report);",
                     "displaySelfTestReport(ctx->deps->display, *ctx->report);",
                     "xTaskNotifyGive(ctx->waiter);",
                     "PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());"):
            self.assertIn(call, task)
        self.assertLess(task.index("xTaskNotifyGive(ctx->waiter);"),
                        task.index("PMHelpers::deleteTaskWithDomain("))
        phase5 = extract_function_body(self.system_init,
                                       "static void runBootSelfTest(PMCore::ComponentRegistry &registry)")
        self.assertIn("runSelfTestOnOwnTask(self_test_deps, &s_self_test_report);", phase5)
        code = scrub_comments_and_literals(self.system_init)
        for gone in ("runSelfTest(self_test_deps", "logSelfTestReport(", "displaySelfTestReport("):
            self.assertNotIn(gone, code)
        # The report is too big for the main task's stack too.
        self.assertIn("EXT_RAM_BSS_ATTR static SelfTestReport s_self_test_report;", self.system_init)

    def test_stats_and_serial_tasks_read_what_the_composition_root_bound(self):
        # The stats task looked the coordinator, thermal controller, VRs and Wi-Fi manager up by
        # name every 30 s; the serial commands looked up the coordinator.
        tasks = (ROOT_DIR / "main" / "task_manager.cpp").read_text(encoding="utf-8")
        serial = (ROOT_DIR / "main" / "serial_commands.cpp").read_text(encoding="utf-8")
        for source in (tasks, serial):
            self.assertNotIn("ComponentRegistry", source)
        stats = stats_task(tasks)
        self.assertIn("PMMining::MiningCoordinator *coordinator = s_deps.coordinator;", stats)
        self.assertIn("PMThermal::ThermalController *thermal = s_deps.thermal;", stats)
        self.assertIn("PMVoltageRegulator::IVoltageRegulator *vr = s_deps.vrs[vr_index];", stats)
        self.assertIn("PMWifi::WiFiManager *wifi = s_deps.wifi;", stats)
        self.assertIn("startSerialCommands(s_deps.coordinator);", tasks)
        start = extract_function_body(
            serial, "esp_err_t startSerialCommands(PMMining::MiningCoordinator *coordinator)")
        self.assertLess(start.index("s_coordinator = coordinator;"), start.index("xTaskCreateStatic("))
        boot = boot_sequence(self.system_init)
        for line in ("task_deps.coordinator = s_mining_coordinator;",
                     "task_deps.thermal =",
                     "task_deps.wifi = s_wifi_manager;",
                     "task_deps.vrs = s_hash_engines.vrs;",
                     "task_deps.vr_count = s_hash_engines.vr_count;",
                     "task_deps.ota = &otaManager();"):
            self.assertIn(line, boot)
        # Bound on the success path only, after the lists exist; main.cpp then creates the tasks.
        self.assertLess(boot.index("collectHashEngines(registry);"),
                        boot.index("TaskManager::bind(task_deps);"))
        self.assertLess(boot.index("TaskManager::bind(task_deps);"),
                        boot.index('"=== System initialization complete ==="'))
        main_cpp = (ROOT_DIR / "main" / "main.cpp").read_text(encoding="utf-8")
        self.assertLess(main_cpp.index("PMMain::systemInit()"),
                        main_cpp.index("PMMain::TaskManager::createTasks()"))

    def test_stats_task_cycle_runs_its_checks_before_the_log_only_part(self):
        # One helper per duty. The checks run every cycle; only the log lines wait for log_stats. A
        # liveness reboot comes before any stats line.
        tasks = (ROOT_DIR / "main" / "task_manager.cpp").read_text(encoding="utf-8")
        body = extract_function_body(tasks, "void TaskManager::statsTask(void *arg)")
        order = ["serviceBootHealth(stats_cycles, &ota_image_confirmed);",
                 "checkInternalHeap(log_stats);", "checkLiveness();", "if (!log_stats)",
                 "logMiningStats();", "logThermalStats();", "logVrTelemetry();", "logWifiStats();"]
        positions = [body.find(text) for text in order]
        self.assertTrue(min(positions) >= 0, msg=positions)
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(body.count("continue;"), 1)
        self.assertNotIn("log_stats", extract_function_body(tasks, "void checkLiveness()"))
        # The thermal controller is read once per cycle (the review saw two lookups).
        self.assertEqual(stats_task(tasks).count("s_deps.thermal"), 1)

    def test_system_init_logs_running_partition_and_rollback_state(self):
        """A field rollback is only diagnosable if the boot slot is logged."""
        # The OTA domain is OtaManager's; systemInit() asks it.
        manager = (ROOT_DIR / "components" / "ota" / "ota_manager.cpp").read_text(encoding="utf-8")
        log = extract_function_body(manager, "void OtaManager::logBootPartitionState()")
        self.assertIn("esp_ota_get_running_partition()", log)
        self.assertIn("ESP_OTA_IMG_PENDING_VERIFY", log)
        self.assertIn("findRolledBackPartition()", log)
        boot = boot_sequence(self.system_init)
        self.assertLess(boot.index("otaManager().logBootPartitionState();"),
                        boot.index("routeCjsonToExternalRam();"))
        # It verifies the whole image (1.37 s per call on pm_bitcube); boot
        # reads the otadata state instead.
        for source in (self.system_init, manager):
            self.assertNotIn("= esp_ota_get_last_invalid_partition()", source)
        # One system_ota_rolled_back per rolled-back image, remembered in NVS.
        report = extract_function_body(manager, "void OtaManager::reportRollbackOnce(")
        self.assertIn("rolledBackVersion(", report)
        self.assertIn("findRolledBackPartition()",
                      extract_function_body(manager, "bool OtaManager::rolledBackVersion("))
        self.assertIn("kNvsKeyOtaRollbackSeen", report)
        self.assertIn('kNvsKeyOtaRollbackSeen = "ota_rb_seen"', manager)
        self.assertLess(report.index("std::strcmp(seen, rolled_back_version) == 0"),
                        report.index("FaultCode::SYSTEM_OTA_ROLLED_BACK"))
        self.assertLess(boot.index("err = cfg_mgr.initialize();"),
                        boot.index("otaManager().reportRollbackOnce(cfg_mgr);"))

    def test_safe_mode_rolls_back_an_image_that_failed_its_first_boot(self):
        # The rollback is OtaManager's; safe mode asks for it after switching hash power off and
        # before it brings the network up.
        manager = (ROOT_DIR / "components" / "ota" / "ota_manager.cpp").read_text(encoding="utf-8")
        body = extract_function_body(manager, "void OtaManager::rollBackUnconfirmedImage()")
        self.assertIn("ota_state == ESP_OTA_IMG_PENDING_VERIFY", body)
        self.assertIn("esp_ota_check_rollback_is_possible()", body)
        self.assertLess(body.index("ESP_OTA_IMG_PENDING_VERIFY"),
                        body.index("esp_ota_mark_app_invalid_rollback_and_reboot()"))
        safe = extract_function_body(self.system_init, "esp_err_t enterSafeMode(esp_err_t boot_err)")
        rollback = safe.index("otaManager().rollBackUnconfirmedImage();")
        self.assertLess(safe.index("vr->disable()"), rollback)
        self.assertLess(rollback, safe.index("kSafeModeTypes[]"))
        # The composition root does not touch the OTA API itself.
        self.assertNotIn("esp_ota_", scrub_comments_and_literals(self.system_init))

    def test_main_component_requires_app_update(self):
        self.assertIn("app_update", self.main_cmake)


class PsramStackInvariantTests(unittest.TestCase):
    """Guards the invariant that PSRAM task stacks depend on.

    On Xtensa an interrupt runs on the stack of whatever task it preempted. A
    task stack in PSRAM is therefore only safe while no interrupt can fire with
    the flash cache disabled -- otherwise the ISR prologue writes to unreachable
    memory and the board faults somewhere unrelated and unreproducible.

    Nothing in this firmware registers an IRAM-safe interrupt, so ESP-IDF disables every handler for
    the duration of a flash operation and the invariant holds. If that changes, every PSRAM stack
    silently becomes unsafe, which is exactly the kind of breakage a source-level check is cheap
    enough to catch.
    """

    WHY = (
        "PSRAM task stacks require that no ISR can run while the flash cache is "
        "disabled (an ISR runs on the preempted task's stack)."
    )

    @classmethod
    def setUpClass(cls):
        # Scrubbed, so a comment explaining the invariant does not trip the
        # check that enforces it (the MISRA suite's scrubber, source_text.py).
        cls.sources = []
        for base in [root / name for root in SOURCE_ROOTS for name in ("components", "main")]:
            for path in base.rglob("*"):
                if path.suffix not in (".c", ".cc", ".cpp", ".h", ".hpp"):
                    continue
                rel = relative_path(path)
                if "components/core/generated/" in rel or "node_modules" in rel:
                    continue
                raw = path.read_text(encoding="utf-8", errors="replace")
                cls.sources.append((rel, scrub_comments_and_literals(raw)))

    def test_no_iram_flagged_interrupts(self):
        offenders = [rel for rel, text in self.sources if "ESP_INTR_FLAG_IRAM" in text]
        self.assertEqual([], offenders, f"{self.WHY} Found ESP_INTR_FLAG_IRAM in: {offenders}")

    def test_gpio_isr_service_installed_without_iram_flag(self):
        calls = []
        for rel, text in self.sources:
            calls += [(rel, m) for m in re.findall(r"gpio_install_isr_service\(([^)]*)\)", text)]
        self.assertTrue(calls, "expected at least one gpio_install_isr_service() call to check")
        for rel, arg in calls:
            self.assertEqual(
                "0",
                arg.strip(),
                f"{self.WHY} gpio_install_isr_service({arg}) in {rel} must pass 0.",
            )

    def test_relocated_objects_stay_in_psram(self):
        """These two carry the DRAM saving; a refactor must not quietly undo it."""
        # recent_works_ belongs to RecentWorkRing.
        ring = RECENT_WORK_RING.read_text(encoding="utf-8")
        self.assertIn(
            "EXT_RAM_BSS_ATTR PMAsic::MiningWork RecentWorkRing::recent_works_",
            ring,
            "recent_works_ (~45.8 KB) must stay in PSRAM.",
        )
        # The 2 KB duplicate-nonce history belongs to AdaptiveWorkRotation.
        rotation = ADAPTIVE_WORK_ROTATION.read_text(encoding="utf-8")
        self.assertIn(
            "EXT_RAM_BSS_ATTR uint64_t AdaptiveWorkRotation::nonce_history_[kNonceHistorySize]",
            rotation,
            "nonce_history_ (2 KB) must stay in PSRAM.",
        )
        self.assertIn("static uint64_t nonce_history_[kNonceHistorySize];",
                      (ROOT_DIR / "components" / "mining"
                       / "adaptive_work_rotation.h").read_text(encoding="utf-8"))


class FaultRegistryWiringTests(unittest.TestCase):
    """Structural rules of the fault registry that a host test cannot see.

    The behaviour lives in test/test_fault_registry.cpp; these pin where it is
    called from and where its memory lives. See docs/ERROR_HANDLING.md.
    """

    @classmethod
    def setUpClass(cls):
        core = ROOT_DIR / "components" / "core"
        cls.registry = (core / "fault_registry.cpp").read_text(encoding="utf-8")
        cls.gateway = "\n".join(p.read_text(encoding="utf-8") for p in DEVICE_GATEWAY_PARTS)
        cls.main = (ROOT_DIR / "main" / "main.cpp").read_text(encoding="utf-8")
        cls.system_init = SYSTEM_INIT.read_text(encoding="utf-8")

    def test_records_live_in_psram_and_the_lock_does_not(self):
        self.assertIn("EXT_RAM_BSS_ATTR FaultSlot s_slots[kFaultCodeCount];", self.registry)
        mux_line = next(line for line in self.registry.splitlines() if "portMUX_TYPE s_fault_mux" in line)
        self.assertNotIn("EXT_RAM", mux_line, "spinlock atomics need internal RAM")

    def test_registry_never_touches_nvs(self):
        # Callers may run on PSRAM stacks, which cannot be used with the flash cache off.
        for forbidden in ("ConfigManager", "nvs_", "esp_partition", "spi_flash"):
            self.assertNotIn(forbidden, self.registry)

    def test_no_fault_calls_inside_iram_functions(self):
        sources = [path for root in SOURCE_ROOTS for name in ("components", "main")
                   for path in (root / name).rglob("*.cpp")]
        offenders = []
        for path in sources:
            text = path.read_text(encoding="utf-8", errors="ignore")
            if "IRAM_ATTR" not in text or "FaultRegistry" not in text:
                continue
            for match in re.finditer(r"IRAM_ATTR[^;{]*\(", text):
                body_start = text.find("{", match.end())
                if body_start < 0:
                    continue
                depth = 0
                index = body_start
                while index < len(text):
                    if text[index] == "{":
                        depth += 1
                    elif text[index] == "}":
                        depth -= 1
                        if depth == 0:
                            break
                    index += 1
                if "FaultRegistry" in text[body_start:index]:
                    offenders.append(f"{path.name}:{text.count(chr(10), 0, match.start()) + 1}")
        self.assertEqual(offenders, [], "the fault registry is task-context only; defer from the ISR")

    def test_alert_object_is_replaced_by_health_and_faults(self):
        self.assertNotIn('"alert"', self.gateway)
        self.assertIn('cJSON_AddObjectToObject(root, "health")', self.gateway)
        self.assertIn('cJSON_AddArrayToObject(root, "faults")', self.gateway)

    def test_halted_phase_is_checked_before_starting_mining(self):
        body = extract_function_body(self.gateway,
                                     "StartupPhase resolveStartupPhase(")
        self.assertIn("StartupPhase::MINING_HALTED", body)
        self.assertLess(body.index("getSummary()"),
                        body.index("return StartupPhase::STARTING_MINING"))

    def test_boot_record_is_the_first_thing_app_main_does(self):
        body = extract_function_body(self.main, 'extern "C" void app_main(void)')
        first_call = re.search(r"\b([A-Za-z_:]+)\(", body)
        self.assertIsNotNone(first_call)
        self.assertEqual(first_call.group(1), "PMCore::bootRecordBegin")

    def test_thermal_shutdown_is_reported_while_mining_stays_stopped(self):
        supervisor = (ROOT_DIR / "components" / "supervision"
                      / "power_supervisor.cpp").read_text(encoding="utf-8")
        self.assertIn("FaultCode::THERMAL_SHUTDOWN,", supervisor)
        self.assertIn("FaultCode::THERMAL_SENSORS_ALL_INVALID", supervisor)

    def test_all_invalid_fail_safe_is_debounced(self):
        # At boot the A3197 has no reading until mining polls it, so one failed SiC450 read must not
        # trip "No temperature" + "Overheat shutdown".
        thermal = ROOT_DIR / "components" / "thermal"
        header = (thermal / "thermal_controller.h").read_text(encoding="utf-8")
        source = (thermal / "thermal_controller.cpp").read_text(encoding="utf-8")
        self.assertRegex(header, r"kAllInvalidTripCycles\s*=\s*5U")
        # The no-reading step is handleNoReadingLocked().
        body = extract_function_body(source, "bool ThermalController::handleNoReadingLocked()")
        self.assertLess(body.index("all_invalid_streak_ < (kAllInvalidTripCycles - 1U)"),
                        body.index("FAIL-SAFE"))
        cycle = extract_function_body(source, "void ThermalController::monitorCycle()")
        self.assertRegex(cycle, re.compile(
            r"if \(readings\.valid_count == 0U\)\s*\{\s*const bool fail_safe = handleNoReadingLocked\(\);"
            r"\s*xSemaphoreGive\(mutex_\);\s*if \(fail_safe\)\s*\{\s*notifyFailSafe\(\);"))
        # Logs and callbacks run after the mutex is released, the fan before.
        self.assertLess(cycle.index("applyFanSpeedLocked(controlling)"), cycle.rindex("xSemaphoreGive(mutex_)"))
        self.assertLess(cycle.rindex("xSemaphoreGive(mutex_)"), cycle.index("reportCycle("))

    def test_missing_pd_contract_is_not_fatal(self):
        # A missing PD contract must not end systemInit(): that would leave no network, web or OTA
        # to see or fix it. The board boots with hashing held and the PowerSupervisor retries.
        self.assertNotIn("return power_domain_latched_err;", self.system_init)
        self.assertIn("holdForBootPdFailure(pd_detail)", self.system_init)
        supervisor = (ROOT_DIR / "components" / "supervision"
                      / "power_supervisor.cpp").read_text(encoding="utf-8")
        body = extract_function_body(
            supervisor,
            "void PowerSupervisor::updatePdContract(uint32_t now_s)")
        self.assertIn("renegotiate()", body)
        self.assertIn("PMCore::HoldCause::INPUT_POWER", body)
        self.assertIn("!pd_failed_",
                      supervisor[supervisor.index("hold_inputs.input_ok"):][:200])

    def test_system_init_runtime_paths_do_not_look_components_up(self):
        # The callbacks and run-time helpers defined in the composition root used the registry on
        # every call (with a nullptr ctx). They now get what they act on through ctx or a pointer
        # set at boot.
        runtime = (
            "static void forgetWifiNetwork(void *ctx)",
            "static void toggleWifiSetupHotspot()",
            "static esp_err_t vrDisableCallback(void *ctx)",
            "static esp_err_t vrEnableCallback(uint32_t voltage_mv, void *ctx)",
            "static esp_err_t hashPowerGateDisableCallback(void *ctx)",
            "static esp_err_t hashPowerGateEnableCallback(uint32_t /*voltage_mv*/, void * /*ctx*/)",
            "static esp_err_t startHashRails(void *ctx)",
            "static esp_err_t powerGoodRecoveryCallback(void *ctx)",
        )
        for signature in runtime:
            body = extract_function_body(self.system_init, signature)
            with self.subTest(function=signature):
                self.assertNotIn("ComponentRegistry::instance()", body)
                self.assertNotIn("getComponent", body)
        self.assertNotIn("poolCoordinator()", self.system_init)
        # The pool runtime reaches the coordinator only through its bound IPoolMiningPort.
        pool_controller = POOL_CONTROLLER.read_text(encoding="utf-8")
        self.assertNotIn("ComponentRegistry", pool_controller)
        self.assertNotIn("getComponent", pool_controller)
        self.assertNotIn("PMMining::", pool_controller)
        self.assertNotIn('#include "mining/', pool_controller)
        mining = extract_function_body(self.system_init, "static esp_err_t createMining()")
        self.assertIn("setHashPowerGateCallbacks(hashPowerGateDisableCallback,", mining)
        self.assertIn("&s_hash_engines);", mining)
        self.assertIn("setPowerGoodRecoveryCallback(powerGoodRecoveryCallback, coordinator_ptr)",
                      mining)
        self.assertNotIn("hashPowerGateDisableCallback(nullptr)", self.system_init)

    def test_power_supervisor_is_bound_once_not_a_service_locator(self):
        # The composition root binds the coordinator, the regulators, the power domains and the
        # chips once, after createMining() and before thermal_mon's first tick (Phase 4e), so the 1
        # Hz tick makes no registry lookup.
        supervision = ROOT_DIR / "components" / "supervision"
        for name in ("power_supervisor.h", "power_supervisor.cpp"):
            text = (supervision / name).read_text(encoding="utf-8")
            with self.subTest(file=name):
                self.assertNotIn("ComponentRegistry", text)
                self.assertNotIn("getComponent", text)
        self.assertEqual(self.system_init.count("PowerSupervisor::instance().bind("), 1)
        for gone in ("setThermalController(", "setFaultHoldSupported(", "registerSelfMonitoredVr("):
            self.assertNotIn(gone, self.system_init)
        body = boot_sequence(self.system_init)
        self.assertLess(body.index("err = createMining();"), body.index("bindPowerSupervisor(registry);"))
        self.assertLess(body.index("bindPowerSupervisor(registry);"), body.index("err = createWiFi();"))

    def test_fault_injection_endpoint_is_test_image_only(self):
        # The endpoint has no auth and can fake an over-voltage; it must never
        # reach a customer image.
        kconfig = (ROOT_DIR / "main" / "Kconfig.projbuild").read_text(encoding="utf-8")
        block = kconfig[kconfig.index("config PM_DEBUG_FAULT_INJECTION"):]
        block = block[: block.index("\nconfig ") if "\nconfig " in block else len(block)]
        self.assertIn("default n", block)
        server = (ROOT_DIR / "components" / "http_api" / "http_server.cpp").read_text(encoding="utf-8")
        # The route table row is registered only when routeEnabled() says so.
        self.assertRegex(server, r'\{"/api/debug/inject", HTTP_POST, HttpServer::handlePostDebugInject,'
                                 r'\s*RouteWhen::DEBUG_INJECT\}')
        self.assertEqual(server.count('"/api/debug/inject"'), 1)
        enabled = extract_function_body(server, "static bool routeEnabled(")
        self.assertIn("case RouteWhen::DEBUG_INJECT:\n        return kDebugFaultInjection;", enabled)
        self.assertIn("if (!routeEnabled(route.when))",
                      extract_function_body(server, "static esp_err_t registerRequiredRoutes("))
        self.assertIn("#if defined(CONFIG_PM_DEBUG_FAULT_INJECTION) && CONFIG_PM_DEBUG_FAULT_INJECTION\n"
                      "static constexpr bool kDebugFaultInjection = true;\n#else\n"
                      "static constexpr bool kDebugFaultInjection = false;", server)
        pipeline = (ROOT_DIR / "tools" / "build_pipeline.py").read_text(encoding="utf-8")
        body = pipeline[pipeline.index("def run_idf_build("):]
        body = body[: body.index("\ndef ")]
        # Enforced on every build, off included, so a reused build dir cannot leak it.
        self.assertIn("sync_debug_fault_injection_sdkconfig(sdkconfig_path, debug_inject)", body)
        self.assertIn("debug_inject=False", body.splitlines()[0])

    def test_no_reading_is_not_reported_as_an_overheat(self):
        # The hold owns "No temperature": cleared when the hold ends or on "Restart mining";
        # THERMAL_SHUTDOWN is raised only with a temperature. It has its own cause: it never latches
        # and does not spend the overheat budget (test_power_hold_policy.cpp).
        supervisor = (ROOT_DIR / "components" / "supervision"
                      / "power_supervisor.cpp").read_text(encoding="utf-8")
        self.assertRegex(
            supervisor,
            r"\{PMCore::HoldCause::THERMAL_SENSORS, PMCore::FaultCode::THERMAL_SENSORS_ALL_INVALID\}")
        self.assertIn("power_hold_.onTrip(PMCore::HoldCause::THERMAL_SENSORS, uptimeS())",
                      supervisor)
        self.assertNotIn('"no temperature reading"', supervisor)


class PythonSourceHygieneTests(unittest.TestCase):
    """A regex written through a shell heredoc can lose its backslashes: r"\\b...\\b" becomes two
    backspace characters, so the search never matches and the check passes for any source."""

    def test_python_sources_hold_no_control_characters(self):
        sources = sorted(path for root in SOURCE_ROOTS
                         for path in [*(root / "test").glob("*.py"), *(root / "tools").rglob("*.py")])
        self.assertTrue(sources)
        for path in sources:
            data = path.read_bytes()
            bad = sorted({byte for byte in data if byte < 32 and byte not in (9, 10, 13)})
            with self.subTest(file=relative_path(path)):
                self.assertEqual(bad, [], msg="control bytes (a lost backslash escape?)")


class HostTestHarnessTests(unittest.TestCase):
    """Every host suite runs on test/host_test.h. Inline copies of the harness drift: unbounded test
    tables, catch(int) only, EXPECT_* that exit or only count, plain assert() that NDEBUG
    removes."""

    SHARED_MACROS = ("TEST", "ASSERT_TRUE", "ASSERT_FALSE", "ASSERT_EQ", "ASSERT_NEAR",
                     "ASSERT_STREQ")

    def test_every_host_suite_uses_the_shared_harness(self):
        suites = sorted(path for root in SOURCE_ROOTS for path in (root / "test").glob("test_*.cpp"))
        self.assertGreater(len(suites), 50)
        for path in suites:
            source = path.read_text(encoding="utf-8")
            with self.subTest(suite=path.name):
                self.assertIn('#include "host_test.h"', source)
                for macro in self.SHARED_MACROS:
                    self.assertNotRegex(source, rf"#define\s+{macro}\(")
                self.assertNotRegex(source, r"#define\s+EXPECT_\w+\(")
                self.assertNotRegex(source, r"#include\s+<cassert>")
                self.assertNotRegex(source, r"std::exit\(")
                if re.search(r"\bint\s+main\s*\(", source):
                    self.assertIn("pm_host_test::runAll()", source)

    def test_host_tests_build_the_real_heap_caps_helper(self):
        # Host suites include the real heap_caps_helper.h and link heap_caps_helper.cpp: a hand-kept
        # fork in test/stubs would drift.
        self.assertFalse((ROOT_DIR / "test" / "stubs" / "helpers").exists())
        cmake = (ROOT_DIR / "test" / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("${COMP_DIR}/helpers/memory/heap_caps_helper.cpp", cmake)


class StaticPoolSizingTests(unittest.TestCase):
    """A static pool sized by a guessed maximum hides in every build but one.

    A fixed maximum of driver slots, each with its own 3,072-byte PGOOD monitor stack, would take
    internal DRAM on boards that declare a single regulator, and only on boards that name the
    driver, so nobody would notice. The array is sized from the generated board capacity.
    """

    @classmethod
    def setUpClass(cls):
        cls.source = TPS53679_DRIVER.read_text(encoding="utf-8")

    def test_instance_limit_derives_from_board_capacity(self):
        self.assertRegex(
            self.source,
            r"K_VR_INSTANCE_LIMIT\s*=\s*\(BoardConfig::kVRConfigCount",
            "the TPS53679 instance limit must come from BoardConfig::kVRConfigCount, "
            "not a fixed maximum.",
        )

    def test_pool_and_monitor_slots_use_the_limit(self):
        self.assertIn(
            "std::array<std::optional<TPS53679Driver>, K_VR_INSTANCE_LIMIT>",
            self.source,
            "the driver instance pool must be sized by K_VR_INSTANCE_LIMIT.",
        )
        self.assertRegex(
            self.source,
            r"K_PGOOD_MONITOR_TASK_SLOT_COUNT\s*=\s*"
            r"static_cast<uint8_t>\(K_VR_INSTANCE_LIMIT\)",
            "the PGOOD monitor slot count must track K_VR_INSTANCE_LIMIT -- one "
            "3 KB internal stack per slot.",
        )


class SetupBleContractTests(unittest.TestCase):
    """The BLE setup service is an external contract shared with ESP-Miner.

    A provisioning app discovers PM-Miner devices by these exact UUIDs, so a
    typo in the little-endian byte arrays would silently make the device
    invisible to every existing client. These checks decode the arrays straight
    out of the source and compare them with the canonical UUIDs published by
    ESP-Miner PR #1827.
    """

    SERVICE_UUID = "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
    CHARACTERISTIC_BASE = "beb5483e-36e1-4688-b7f5-ea07361b26a"
    # PM-specific Wi-Fi scan pair (docs/PROVISIONING.md, Wi-Fi scan characteristics), outside upstream's base.
    SCAN_CHARACTERISTIC_UUIDS = [
        "6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d00",
        "6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d01",
    ]
    CHARACTERISTIC_LABELS = [
        "WiFi SSID",
        "WiFi Password",
        "Pool URL",
        "Pool Port",
        "Pool User",
        "Pool Password",
        "Setup Status",
        "Command",
    ]

    def test_ble_restart_runs_the_coordinated_quiesce(self):
        # RESTART rebooted with a bare esp_restart(), cutting the rails under chips still driven. It
        # quiesces first, like every other deliberate restart; the status strings and the 500 ms
        # grace are unchanged.
        body = extract_function_body(self.service_source,
                                     "void SetupBleService::serviceSupervisorTick()")
        restart = body[body.index("if (restart_requested_)"):]
        quiesce = restart.index(
            'PMCore::runCoordinatedQuiesce("ble restart", SETUP_BLE_RESTART_DELAY_MS);')
        self.assertLess(quiesce, restart.index("esp_restart();"))
        self.assertNotIn("vTaskDelay(pdMS_TO_TICKS(SETUP_BLE_RESTART_DELAY_MS))", body)
        self.assertIn("uxTaskGetStackHighWaterMark(nullptr)", restart)

    @classmethod
    def setUpClass(cls):
        cls.service_source = SETUP_BLE_SERVICE.read_text(encoding="utf-8")
        cls.service_header = SETUP_BLE_SERVICE.with_suffix(".h").read_text(encoding="utf-8")
        cls.protocol_header = SETUP_BLE_PROTOCOL_H.read_text(encoding="utf-8")

    @staticmethod
    def _decode(byte_text):
        """Turn a BLE_UUID128_INIT argument list into a canonical UUID string."""
        octets = [int(token, 16) for token in re.findall(r"0x([0-9a-fA-F]{2})", byte_text)]
        assert len(octets) == 16, octets
        # NimBLE stores 128-bit UUIDs least-significant byte first.
        hexed = "".join(f"{value:02x}" for value in reversed(octets))
        return "-".join(
            [hexed[0:8], hexed[8:12], hexed[12:16], hexed[16:20], hexed[20:32]]
        )

    def _uuid_initializers(self):
        return re.findall(r"BLE_UUID128_INIT\(([^)]*)\)", self.service_source, re.S)

    def test_service_and_characteristic_uuids_match_esp_miner(self):
        initializers = self._uuid_initializers()
        self.assertEqual(
            len(initializers), 11, "expected 1 service + 8 upstream + 2 scan characteristic UUIDs"
        )

        self.assertEqual(self._decode(initializers[0]), self.SERVICE_UUID)

        for ordinal, initializer in enumerate(initializers[1:9]):
            expected = f"{self.CHARACTERISTIC_BASE}{ordinal + 8:x}"
            self.assertEqual(
                self._decode(initializer),
                expected,
                f"characteristic {ordinal} UUID drifted from the ESP-Miner contract",
            )

        self.assertEqual(
            [self._decode(initializer) for initializer in initializers[9:]],
            self.SCAN_CHARACTERISTIC_UUIDS,
        )

    def test_characteristic_user_descriptions_match_esp_miner(self):
        """Generic BLE apps show these strings instead of "Unknown Characteristic"."""
        for label in self.CHARACTERISTIC_LABELS:
            self.assertIn(f'"{label}"', self.service_source)
        self.assertIn("0x2901", self.service_source)

    def test_field_length_limits_match_esp_miner(self):
        expected = {
            "SETUP_BLE_MAX_SSID_LEN": "32U",
            "SETUP_BLE_MAX_WIFI_PASSWORD_LEN": "64U",
            "SETUP_BLE_MAX_POOL_URL_LEN": "80U",
            "SETUP_BLE_MAX_POOL_USER_LEN": "80U",
            "SETUP_BLE_MAX_POOL_PASSWORD_LEN": "64U",
            "SETUP_BLE_MAX_POOL_PORT_LEN": "5U",
            "SETUP_BLE_MAX_COMMAND_LEN": "16U",
            "SETUP_BLE_STATUS_LEN": "64U",
        }
        for name, value in expected.items():
            self.assertIn(f"{name} = {value};", self.protocol_header)

    def test_status_strings_and_commands_match_esp_miner(self):
        for status in (
            "READY",
            "PENDING_APPLY",
            "APPLIED_RESTART_REQUIRED",
            "RESTARTING",
            "ERROR_INVALID_POOL_PORT",
            "ERROR_UNKNOWN_COMMAND",
        ):
            self.assertIn(f'"{status}"', self.protocol_header)
        self.assertIn('"READY_AP_%d"', self.service_source)

    def test_scan_response_carries_the_service_uuid(self):
        """Apps filter on the service UUID; a 128-bit UUID does not fit the
        31-byte primary advertising PDU, so it must ride in the scan response."""
        self.assertIn("rsp_fields.uuids128 = &SERVICE_UUID;", self.service_source)
        self.assertIn("rsp_fields.uuids128_is_complete = 1;", self.service_source)

    def test_ble_only_runs_during_provisioning(self):
        self.assertIn("isProvisioningAPActive()", self.service_source)
        self.assertIn("SETUP_BLE_START_GRACE_MS", self.service_source)
        self.assertIn("hasIP()", self.service_source)

    def test_scan_goes_through_the_wifi_manager_throttle(self):
        """A second scan trigger that skipped the 10 s throttle would starve the
        SoftAP the way fast advertising once did."""
        self.assertIn("wifi_->requestNetworkScan()", self.service_source)
        self.assertNotIn("esp_wifi_scan_start", self.service_source)
        self.assertIn("ESP_ERR_NOT_FINISHED", self.service_source)

    def test_scan_buffers_live_in_psram(self):
        """Provisioning is the tightest internal-DRAM case."""
        for name in ("s_poll_networks", "s_poll_entries", "s_page_networks", "s_page_entries",
                     "s_page_snapshot"):
            self.assertRegex(self.service_source, rf"EXT_RAM_BSS_ATTR [^;]*\b{name}\[")

    @staticmethod
    def _body(source, signature):
        body = source.split(signature, 1)[1]
        return body.split("\n}\n", 1)[0]

    def test_ble_is_quiet_while_someone_is_on_the_hotspot(self):
        """The 30-60 ms NimBLE default starved a phone's SoftAP link, and a scan
        knocked a laptop off the hotspot. One person provisions at a time, so with
        anyone on the hotspot BLE does not advertise, drops its client and scans
        nothing."""
        self.assertIn("SETUP_BLE_ADV_INTERVAL_MIN_MS = 150U;", self.service_header)
        self.assertIn("SETUP_BLE_ADV_INTERVAL_MAX_MS = 200U;", self.service_header)
        allowed = self._body(self.service_source, "bool SetupBleService::advertisingAllowed() const")
        self.assertIn("getProvisioningClientCount() == 0U", allowed)
        advertise = self._body(self.service_source, "void SetupBleService::advertise()\n{")
        self.assertIn("if (!advertisingAllowed())", advertise.split("adv_params", 1)[0])
        policy = self._body(self.service_source, "void SetupBleService::applyHotspotPolicy()\n{")
        self.assertIn("ble_gap_adv_stop()", policy)
        self.assertIn("ble_gap_terminate(conn_handle_, BLE_ERR_REM_USER_CONN_TERM)", policy)
        scan = self._body(self.service_source, "void SetupBleService::handleScanRequest()")
        self.assertIn("advertisingAllowed() ? wifi_->requestNetworkScan()", scan)

    def test_ble_comes_back_for_every_setup_hotspot(self):
        """A miner that was online and falls back to the hotspot (or opens it on
        request) gets BLE setup too: no boot-long retirement, no on-request
        exclusion, and a wait for the DRAM the online-only services hand back."""
        tick = self._body(self.service_source, "void SetupBleService::serviceSupervisorTick()")
        self.assertNotIn("ble_retired_", self.service_source)
        self.assertNotIn("isSetupHotspotOnRequest", tick)
        self.assertIn("session_done_ = false;", tick)
        self.assertIn("SETUP_BLE_MIN_INTERNAL_FREE", tick)
        self.assertIn("SETUP_BLE_MEMORY_WAIT_MS", tick)
        self.assertIn("SETUP_BLE_MIN_INTERNAL_FREE = 40U * 1024U;", self.service_header)

    def test_setup_ble_uses_static_freertos_task(self):
        """MISRA policy: no dynamically created tasks in runtime firmware."""
        self.assertIn("xTaskCreateStatic(", self.service_source)
        self.assertNotIn("xTaskCreate(", self.service_source)


class HostPortabilityTests(unittest.TestCase):
    """Facts a Linux host depends on that a Windows checkout does not notice."""

    def test_yaml_and_shell_sources_have_lf_line_endings(self):
        # A manifest saved with CR CR LF parsed, but git treated it as binary; a shell script
        # with CRLF does not run at all.
        paths = [path for root in SOURCE_ROOTS
                 for path in [*(root / "components").rglob("manifest.yaml"), *(root / "boards").glob("*.yaml"),
                              *(root / "tools").rglob("*.sh")]]
        self.assertGreater(len(paths), 40)
        for path in paths:
            if "node_modules" in path.parts:
                continue
            with self.subTest(path=relative_path(path)):
                self.assertNotIn(b"\r", path.read_bytes())

    def test_line_endings_are_pinned_for_every_checkout(self):
        for root in SOURCE_ROOTS:
            attributes = (root / ".gitattributes").read_text(encoding="utf-8")
            self.assertRegex(attributes, r"(?m)^\* text=auto eol=lf$")


class GatewayInputHardeningTests(unittest.TestCase):
    """What any host on the LAN can send (nested brackets, an empty hostname) or read (passwords)."""

    def test_cjson_nesting_limit_is_set_for_firmware_and_host_tests(self):
        # cJSON's default of 1000 levels overflowed the httpd task's stack (about 64 bytes a
        # level). The firmware value is in sdkconfig.defaults; the host suites read it there.
        sdkconfig = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        match = re.search(r"^CONFIG_CJSON_NESTING_LIMIT=(\d+)$", sdkconfig, re.MULTILINE)
        self.assertIsNotNone(match, "sdkconfig.defaults sets no CONFIG_CJSON_NESTING_LIMIT")
        self.assertGreaterEqual(int(match.group(1)), 8)
        self.assertLessEqual(int(match.group(1)), 32)
        cmake = (ROOT_DIR / "test" / "pm_host_test.cmake").read_text(encoding="utf-8")
        self.assertIn('REGEX "^CONFIG_CJSON_NESTING_LIMIT=[0-9]+$"', cmake)
        self.assertIn("add_compile_definitions(CJSON_NESTING_LIMIT=${PM_CJSON_NESTING_LIMIT})", cmake)
        for root in SOURCE_ROOTS:
            suites = (root / "test" / "CMakeLists.txt").read_text(encoding="utf-8")
            self.assertLess(suites.index("pm_host_test.cmake"), suites.index("pm_add_host_test("))

    def test_an_empty_hostname_is_never_stored(self):
        # The setup wizard sends a blank hostname field; the stored empty name left the device
        # without a DHCP hostname and with mDNS off.
        wifi = WIFI_MANAGER.read_text(encoding="utf-8")
        set_host = extract_function_body(wifi, "esp_err_t WiFiManager::setHostname(const char *hostname)")
        self.assertIn("PMCore::effectiveDhcpHostname(hostname, board_hostname)", set_host)
        self.assertNotIn("copyBounded(hostname_, sizeof(hostname_), hostname)", set_host)
        self.assertLess(set_host.index("effectiveDhcpHostname"), set_host.index("setString(NVS_KEY_WIFI_HOST"))
        self.assertIn("PMCore::effectiveDhcpHostname(stored_hostname, default_hostname)", wifi)
        applier = (ROOT_DIR / "components" / "gateway" / "gateway_config_applier.cpp").read_text(encoding="utf-8")
        self.assertNotIn("cfg.setString(PMWifi::NVS_KEY_WIFI_HOST, hostname->valuestring)", applier)
        self.assertIn("PMCore::effectiveDhcpHostname(hostname->valuestring,", applier)
        config_json = (ROOT_DIR / "components" / "gateway" / "gateway_config_json.cpp").read_text(encoding="utf-8")
        self.assertIn("PMCore::effectiveDhcpHostname(hostname, default_hostname)", config_json)

    def test_config_json_never_returns_a_password(self):
        config_json = (ROOT_DIR / "components" / "gateway" / "gateway_config_json.cpp").read_text(encoding="utf-8")
        self.assertNotIn('"password"', config_json)
        self.assertNotIn("NVS_KEY_WIFI_PASS", config_json)
        # The stored pool password is read only to say whether there is one.
        endpoint = extract_function_body(config_json, "static void appendPoolEndpointJson(")
        self.assertEqual(endpoint.count("pass["), 2, "the buffer's declaration and the password_set test")

    def test_an_ssid_posted_without_a_password_keeps_the_networks_own(self):
        # GET leaves the password out, so a client that posts back what it read sends an SSID
        # alone. Read as an open network, that took the miner off its Wi-Fi.
        applier = (ROOT_DIR / "components" / "gateway" / "gateway_config_applier.cpp").read_text(encoding="utf-8")
        section = extract_function_body(applier, "static esp_err_t applyWifiSection(")
        self.assertIn("const char *pw = cJSON_IsString(pass) ? pass->valuestring : nullptr;", section)
        set_credentials = extract_function_body(
            WIFI_MANAGER.read_text(encoding="utf-8"),
            "esp_err_t WiFiManager::setCredentials(const char *ssid, const char *password,")
        self.assertIn("(password == nullptr) && (std::strcmp(ssid, ssid_) == 0)", set_credentials)
        self.assertIn("keep_password ? password_", set_credentials)
        # Compared with the configured SSID before that is overwritten.
        self.assertLess(set_credentials.index("std::strcmp(ssid, ssid_)"),
                        set_credentials.index("copyBounded(ssid_"))


class SntpServerCountTests(unittest.TestCase):
    """lwIP keeps CONFIG_LWIP_SNTP_MAX_SERVERS entries (default 1) and silently ignores an
    esp_sntp_setservername() index at or above it: the fallback servers never existed."""

    def test_every_registered_ntp_server_fits_the_lwip_table(self):
        source = (ROOT_DIR / "components" / "gateway" / "wall_clock_sync.cpp").read_text(encoding="utf-8")
        indices = [int(index) for index in re.findall(r"esp_sntp_setservername\((\d+)\s*,", source)]
        self.assertTrue(indices, "wall_clock_sync.cpp registers no NTP server by literal index")
        sdkconfig = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        configured = re.search(r"^CONFIG_LWIP_SNTP_MAX_SERVERS=(\d+)$", sdkconfig, re.MULTILINE)
        table_size = int(configured.group(1)) if configured else 1
        self.assertGreater(table_size, max(indices))


class Idf61MigrationGuardTests(unittest.TestCase):
    """ESP-IDF 6.1 opt-outs, Wi-Fi power save around setup BLE, and the vendored mDNS fix."""

    @classmethod
    def setUpClass(cls):
        cls.sdkconfig = (ROOT_DIR / "sdkconfig.defaults").read_text(encoding="utf-8")
        cls.wifi = WIFI_MANAGER.read_text(encoding="utf-8")
        cls.wifi_h = WIFI_MANAGER_H.read_text(encoding="utf-8")
        cls.mdns = MDNS_ANNOUNCER.read_text(encoding="utf-8")
        cls.mdns_h = MDNS_ANNOUNCER_H.read_text(encoding="utf-8")
        cls.ble = SETUP_BLE_SERVICE.read_text(encoding="utf-8")
        cls.mdns_dir = ROOT_DIR / "components" / "vendor" / "mdns"

    def _nimble_body(self, name):
        # The real definitions come first; stubs follow under #else.
        pattern = re.compile(r"SetupBleService::" + name + r"\(\)\s*\{\s*if \(!?ble_started_\)")
        return extract_function_body(self.ble, pattern)

    def test_setup_ble_keeps_the_wifi_coexistence_preference(self):
        """Deprecated in 6.1 without an equivalent; the hotspot link is worse without it."""
        body = self._nimble_body("startBle")
        self.assertIn("esp_coex_preference_set(ESP_COEX_PREFER_WIFI)", body)

    def test_idf61_default_on_options_are_turned_off(self):
        self.assertIn("CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_SOFTAP=n", self.sdkconfig)
        self.assertIn("CONFIG_HTTPD_ENABLE_EVENTS=n", self.sdkconfig)

    def test_modem_sleep_is_requested_before_the_bt_controller_starts(self):
        body = self._nimble_body("startBle")
        self.assertIn("setWifiForBleRadio(true)", body)
        self.assertLess(body.index("setWifiForBleRadio(true)"), body.index("nimble_port_init()"))

    def test_power_save_released_only_after_the_controller_is_deinitialised(self):
        body = self._nimble_body("stopBle")
        self.assertIn("setWifiForBleRadio(false)", body)
        self.assertLess(body.index("nimble_port_deinit()"), body.index("setWifiForBleRadio(false)"))

    def test_mdns_power_save_follows_ble_radio_not_hotspot_history(self):
        for text in (self.wifi, self.wifi_h, self.mdns, self.mdns_h):
            self.assertNotIn("provisioning_ap_used_this_boot_", text)
        # mDNS and the power-save arbiter are mdns_announcer.{h,cpp}.
        mdns_body = extract_function_body(self.mdns, "void MdnsAnnouncer::start(")
        self.assertNotIn("esp_wifi_set_ps", mdns_body)
        self.assertIn("applyPowerSave()", mdns_body)
        apply_body = extract_function_body(self.mdns, "void MdnsAnnouncer::applyPowerSave(")
        self.assertIn("setup_ble_radio_active_", apply_body)
        self.assertIn("WIFI_PS_MIN_MODEM", apply_body)
        set_ps = r"=\s*esp_wifi_set_ps\(|\besp_wifi_set_ps\(WIFI_PS"
        self.assertEqual(len(re.findall(set_ps, self.mdns)), 1)
        self.assertEqual(len(re.findall(r"\besp_wifi_set_ps\(", self.wifi)), 0)
        self.assertIn("mdns_.setSetupBleRadioActive(active);", self.wifi_h)
        got_ip = extract_function_body(self.wifi, "void WiFiManager::onIPEvent(")
        self.assertIn("mdns_.start(hostname_, &WiFiManager::mdnsHostnameChangedCallback, this);",
                      got_ip)

    def test_mdns_is_the_vendored_copy_with_the_probe_tiebreak_fix(self):
        self.assertFalse((ROOT_DIR / "components" / "wifi" / "idf_component.yml").exists())
        receive = (self.mdns_dir / "mdns_receive.c").read_text(encoding="utf-8")
        tiebreak = (self.mdns_dir / "private_include" / "mdns_probe_tiebreak.h").read_text(
            encoding="utf-8")
        self.assertIn("static inline int resolve_probe_tiebreak(", tiebreak)
        self.assertIn('#include "mdns_probe_tiebreak.h"', receive)
        for check in ("check_a_collision", "check_aaaa_collision"):
            self.assertRegex(
                receive,
                r"col = " + check + r"\([^;]*\);\s*col = resolve_probe_tiebreak\(col, "
                r"mdns_priv_pcb_is_probing\(packet\), parsed_packet->probe\);",
            )
        self.assertTrue((self.mdns_dir / "LICENSE").exists())


class PoolTransportTeardownTests(unittest.TestCase):
    """Only the receive task may free the TLS context or socket it could be reading.

    close() freed the esp-tls context under a blocked esp_tls_conn_read(); the
    reader then ran on freed memory and corrupted the heap (switching away from
    a stratum+ssl pool panicked).
    """

    @classmethod
    def setUpClass(cls):
        cls.src = POOL_TRANSPORT.read_text(encoding="utf-8")

    def test_close_frees_the_link_only_after_the_reader_parks(self):
        close_body = extract_function_body(self.src, "esp_err_t PoolTransport::close(")
        self.assertIn("stopReceiverAndCloseLink()", close_body)
        helper = extract_function_body(self.src, "void PoolTransport::stopReceiverAndCloseLink(")
        interrupt = helper.index("interruptLink()")
        wait = helper.index("waitForReceiverParked(")
        free = helper.index("closeLink()")
        self.assertLess(interrupt, wait)
        self.assertLess(wait, free)
        self.assertNotIn("esp_tls_conn_destroy", helper)

    def test_interrupt_shuts_the_socket_down_without_freeing_it(self):
        body = extract_function_body(self.src, "void PoolTransport::interruptLink(")
        self.assertIn("shutdown(socket_fd_, SHUT_RDWR)", body)
        for forbidden in ("esp_tls_conn_destroy", "::close(", "closeLink("):
            self.assertNotIn(forbidden, body)

    def test_open_failure_path_does_not_free_the_link_under_the_reader(self):
        body = extract_function_body(self.src, "esp_err_t PoolTransport::open(")
        self.assertIn("stopReceiverAndCloseLink()", body)
        # The only bare closeLink() is before the receive task is woken.
        self.assertLess(body.index("closeLink()"), body.index("xTaskNotify("))
        self.assertEqual(body.count("closeLink()"), 1)

    def test_tls_context_is_destroyed_only_in_closelink_and_failed_connect(self):
        close_link = extract_function_body(self.src, "void PoolTransport::closeLink(")
        open_link = extract_function_body(self.src, "esp_err_t PoolTransport::openLink(")
        total = self.src.count("esp_tls_conn_destroy(")
        self.assertEqual(close_link.count("esp_tls_conn_destroy("), 1)
        # openLink frees its own half-built session on connect or socket-setup failure.
        self.assertEqual(total, 1 + open_link.count("esp_tls_conn_destroy("))

    def test_tls_reads_and_writes_are_serialised_and_never_block(self):
        open_link = extract_function_body(self.src, "esp_err_t PoolTransport::openLink(")
        self.assertIn("O_NONBLOCK", open_link)
        loop = extract_function_body(self.src, "void PoolTransport::receiveLoop(")
        self.assertNotIn("esp_tls_conn_read(", loop)
        self.assertIn("readTls(", loop)
        read = extract_function_body(self.src, "int PoolTransport::readTls(")
        wait = read.index("select(")
        take = read.index("xSemaphoreTake(io_mutex_", wait)
        call = read.index("esp_tls_conn_read(")
        give = read.index("xSemaphoreGive(io_mutex_)", call)
        self.assertLess(take, call)
        self.assertLess(call, give)
        self.assertLess(read.index("stop_requested_"), call)
        send = extract_function_body(self.src, "esp_err_t PoolTransport::sendAllLocked(")
        self.assertIn("ESP_TLS_ERR_SSL_WANT_WRITE", send)
        self.assertIn("waitTlsSocket(", send)
        self.assertEqual(self.src.count("esp_tls_conn_write("), 1)
        self.assertEqual(self.src.count("esp_tls_conn_read("), 1)

    def test_droplink_off_the_receive_task_only_interrupts(self):
        body = extract_function_body(self.src, "void PoolTransport::dropLink(")
        self.assertIn("onReceiveTask()", body)
        self.assertIn("interruptLink()", body)


class OtaUploadYieldTests(unittest.TestCase):
    """The OTA receive/write loop must yield, or IDLE0 starves for the whole upload."""

    def test_upload_loop_yields_every_chunk(self):
        src = (ROOT_DIR / "components" / "http_api" / "http_server.cpp").read_text(encoding="utf-8")
        body = extract_function_body(src, "esp_err_t HttpServer::handlePostOta(")
        loop_start = body.index("while (total_received < content_len)")
        loop_end = body.index("ota->finishUpload()")
        loop = body[loop_start:loop_end]
        # Erase as data arrives: a whole-image erase up front froze both CPUs for ~5 s. The flash
        # work is OtaManager's; the yield stays in the loop.
        manager = (ROOT_DIR / "components" / "ota" / "ota_manager.cpp").read_text(encoding="utf-8")
        begin = extract_function_body(manager, "OtaBeginResult OtaManager::openUpdateSlot(")
        self.assertIn("esp_ota_begin(update_partition_, OTA_WITH_SEQUENTIAL_WRITES", begin)
        write = extract_function_body(manager, "OtaWriteResult OtaManager::writeChunk(")
        self.assertIn("esp_ota_write(", write)
        self.assertNotIn("vTaskDelay", write)
        # Two ticks: one tick only sleeps to the next boundary, which may be immediate.
        self.assertIn("vTaskDelay(2);", loop)
        self.assertLess(loop.index("ota->writeChunk("), loop.index("vTaskDelay(2);"))


class DriverRegistryOwnsNamesTests(unittest.TestCase):
    """Registries keep their own copy of the platform name; a caller's pointer may dangle.

    All driver families instantiate the one PMCore::DriverRegistry template, so the
    copy semantics are asserted once on the template and each family header is only
    checked to actually be an instantiation of it (not a hand-rolled copy that could
    regress to pointer storage).
    """

    TEMPLATE = "components/core/driver_registry.h"

    REGISTRIES = [
        "components/voltage_regulator/vr_registry",
        "components/asic/asic_registry",
        "components/ui_devices/display/display_registry",
        "components/ui_devices/pixel_led/pixel_led_registry",
        "components/power_domain/power_domain_registry",
    ]

    def test_template_factory_entries_store_a_copy(self):
        header = (ROOT_DIR / self.TEMPLATE).read_text(encoding="utf-8")
        self.assertIn("char platform[kMaxPlatformNameLength]", header)
        self.assertNotIn("const char *platform = nullptr;", header)
        self.assertNotIn("FactoryEntry{platform, factory}", header)
        self.assertIn("boundedPlatformNameLength(platform)", header)

    def test_family_registries_instantiate_the_template(self):
        for base in self.REGISTRIES:
            with self.subTest(registry=base):
                header = (ROOT_DIR / f"{base}.h").read_text(encoding="utf-8")
                self.assertIn("PMCore::DriverRegistry<", header)
                self.assertNotIn("char platform[", header)


class DriverParamsOwnershipTests(unittest.TestCase):
    """generated/driver_params.h blocks are read only by their owner.

    The whole point of the split is that a driver's board-tunable fields are
    invisible to everyone else; a second reader would be a new leak.
    """

    OWNERS = {
        "findA3197Params": "components/asic/a3197/a3197_driver.cpp",
        "findDs4412Params": "components/voltage_regulator/ds4412/ds4412_driver.cpp",
    }

    def test_find_functions_called_only_by_the_owning_driver(self):
        for find_fn, owner in self.OWNERS.items():
            with self.subTest(find=find_fn):
                self.assertEqual(sources_naming(find_fn), [owner])


class MisraLedgerTests(unittest.TestCase):
    def test_runtime_heap_deviations_are_documented(self):
        doc = (ROOT_DIR / "docs" / "MISRA_DEVIATIONS.md").read_text(encoding="utf-8")
        # A caps-allocated task stack stays documented with its rationale and its obligations.
        for words in ("## Current Heap-Backed Runtime Deviations", "Mode-scoped task stack",
                      "compile-time constant", "deleteTaskWithDomain", "std::vector", "xTaskCreate",
                      "esp_timer_create"):
            self.assertIn(words, doc)


class ThirdPartyNoticesTests(unittest.TestCase):
    """Every source root's THIRD_PARTY_NOTICES.md names the third-party code in that root."""

    SKIP_DIRS = {"node_modules", "generated", "vendor"}

    @classmethod
    def setUpClass(cls):
        cls.notices = {root: (root / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8")
                       for root in SOURCE_ROOTS}

    def test_every_vendored_directory_is_named_with_its_licence_file(self):
        vendored = sorted(path for path in (ROOT_DIR / "components" / "vendor").iterdir() if path.is_dir())
        self.assertEqual([path.name for path in vendored], ["mdns", "secp256k1"])
        for path in vendored:
            with self.subTest(vendored=path.name):
                self.assertIn(f"`components/vendor/{path.name}`", self.notices[ROOT_DIR])
                self.assertTrue((path / "LICENSE").is_file() or (path / "COPYING").is_file())

    def test_every_managed_component_is_named(self):
        dependency = re.compile(r"^\s+([a-z0-9_.-]+/[a-z0-9_.-]+)\s*:", re.MULTILINE)
        declared = set()
        # dependencies.lock is build output (gitignored): absent until the first firmware build.
        lock = ROOT_DIR / "dependencies.lock"
        if lock.is_file():
            declared.update(dependency.findall(lock.read_text(encoding="utf-8")))
        for root in SOURCE_ROOTS:
            for manifest in (root / "components").rglob("idf_component.yml"):
                if "node_modules" not in manifest.parts:
                    declared.update(dependency.findall(manifest.read_text(encoding="utf-8")))
        managed = ROOT_DIR / "managed_components"
        if managed.is_dir():
            declared.update(path.name.replace("__", "/", 1) for path in managed.iterdir() if path.is_dir())
        self.assertIn("espressif/cjson", declared)
        for name in sorted(declared):
            with self.subTest(component=name):
                self.assertIn(f"`{name}`", "".join(self.notices.values()))

    def test_every_imported_source_file_is_named(self):
        # A source file outside components/vendor/ with someone else's copyright line.
        for root in SOURCE_ROOTS:
            for base in (root / "components", root / "main"):
                for dirpath, dirnames, filenames in os.walk(base):
                    dirnames[:] = [name for name in dirnames if name not in self.SKIP_DIRS]
                    for filename in filenames:
                        if not filename.endswith((".c", ".cpp", ".h", ".hpp", ".S")):
                            continue
                        path = pathlib.Path(dirpath) / filename
                        head = path.read_text(encoding="utf-8", errors="replace")[:4000]
                        lines = [line for line in head.splitlines() if "Copyright" in line]
                        if any("PowerMining" not in line for line in lines):
                            with self.subTest(source=relative_path(path)):
                                self.assertIn(f"`{relative_path(path)}`", self.notices[root])

    def test_linked_esp_idf_libraries_and_reference_projects_are_named(self):
        for name in ("ESP-IDF", "FreeRTOS", "lwIP", "Mbed TLS", "TF-PSA-Crypto", "NimBLE", "TinyCrypt",
                     "wpa_supplicant", "HTTP Parser", "TLSF", "Xtensa HAL", "picolibc", "libgcc",
                     "libstdc++", "cJSON", "libsecp256k1", "Apache License, Version 2.0",
                     "binaries without source code", "## 6. Projects used as references", "ESP-Miner",
                     "WantClue", "NerdQAxePlus", "NMAxe", "canaan_sdk_for_linux", "cgminer"):
            with self.subTest(name=name):
                self.assertIn(name, self.notices[ROOT_DIR])

    def test_every_source_file_carries_the_licence_tag(self):
        tag = "SPDX-License-Identifier: GPL-3.0-only"
        suffixes = {".cpp", ".c", ".h", ".S", ".in", ".py", ".yaml", ".yml", ".cmake", ".csv", ".txt"}
        missing = []
        for top in ("boards", "components", "main", "test", "tools"):
            for dirpath, dirnames, filenames in os.walk(ROOT_DIR / top):
                dirnames[:] = [name for name in dirnames
                               if name not in self.SKIP_DIRS and not name.startswith(("build", "__"))]
                for path in (pathlib.Path(dirpath) / name for name in filenames):
                    if path.suffix in suffixes and tag not in path.read_text(encoding="utf-8")[:200]:
                        missing.append(relative_path(path))
        self.assertEqual(missing, [])


class TestTierRegistrationTests(unittest.TestCase):
    """run_tests.py says the host tier (ctest) already runs every static suite."""

    def test_every_static_suite_is_registered_with_ctest(self):
        for root in SOURCE_ROOTS:
            runner = (root / "tools" / "run_tests.py").read_text(encoding="utf-8")
            block = runner[runner.index("STATIC_SUITES = [") : runner.index("]", runner.index("STATIC_SUITES = ["))]
            suites = re.findall(r'"(test_[a-z0-9_]+\.py)"', block)
            self.assertGreater(len(suites), 0)
            cmake = (root / "test" / "CMakeLists.txt").read_text(encoding="utf-8")
            missing = [s for s in suites if f"${{CMAKE_CURRENT_SOURCE_DIR}}/{s}" not in cmake]
            self.assertEqual(missing, [])


class AsicCommandQueueForwardingTests(unittest.TestCase):
    def test_queue_overrides_every_driver_virtual_it_does_not_consume_itself(self):
        # GetDeclaredChipCount() was not forwarded, so through the queue the boot's chip-count
        # shortfall check compared against 0 and never fired. Every capability query a caller can
        # make on the wrapper must reach the driver (AGENTS.md).
        interface = (ROOT_DIR / "components" / "asic" / "asic_interface.h").read_text(encoding="utf-8")
        interface = interface[interface.index("class IAsicDriver"):]
        virtuals = set(re.findall(r"virtual\s+[^;{(]+?\b(\w+)\s*\(", interface)) - {"IAsicDriver"}
        queue = (ROOT_DIR / "components" / "asic" / "asic_command_queue.h").read_text(encoding="utf-8")
        # The queue binds its own stop flag to the driver and reads the idle refresh interval on
        # its own task; nothing calls either on the wrapper.
        consumed = {"bindStopRequest", "idleTemperatureRefreshIntervalMs"}
        missing = sorted(name for name in virtuals - consumed
                         if not re.search(r"\b" + name + r"\s*\([^;]*\)\s*(const\s*)?override", queue))
        self.assertEqual(missing, [])
        self.assertIn("return driver_->getDeclaredChipCount();",
                      extract_function_body((ROOT_DIR / "components" / "asic" / "asic_command_queue.cpp")
                                            .read_text(encoding="utf-8"),
                                            "uint8_t AsicCommandQueue::getDeclaredChipCount("))


if __name__ == "__main__":
    unittest.main(verbosity=2)

