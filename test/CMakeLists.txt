# SPDX-License-Identifier: GPL-3.0-only
# Host-based unit tests.
# Usage: `python tools/run_tests.py --tier host` configures test/build (clang, and
# -DPython3_EXECUTABLE for a Python with PyYAML), builds and runs ctest.

cmake_minimum_required(VERSION 3.16)
project(pm-miner-tests LANGUAGES CXX C)

include(${CMAKE_CURRENT_LIST_DIR}/pm_host_test.cmake)

# The setup hotspot's name (Bitcube-XXXXXX / PMMiner-XXXXXX) and QR text.
pm_add_host_test(
    test_provisioning_identity
    SOURCES
        test_provisioning_identity.cpp
        ${COMP_DIR}/wifi/provisioning_identity.cpp
    INCLUDES
        ${COMP_DIR}/wifi
)

pm_add_host_test(
    test_setup_page_routes
    SOURCES
        test_setup_page_routes.cpp
        ${COMP_DIR}/http_api/setup_page_routes.cpp
    INCLUDES
        ${COMP_DIR}/http_api
)

pm_add_host_test(
    test_request_body_reader
    SOURCES
        test_request_body_reader.cpp
        ${COMP_DIR}/http_api/request_body_reader.cpp
    INCLUDES
        ${COMP_DIR}/http_api
)

pm_add_host_test(
    test_setup_ble_protocol
    SOURCES
        test_setup_ble_protocol.cpp
        ${COMP_DIR}/bluetooth/setup_ble_protocol.cpp
        ${COMP_DIR}/core/input_validation.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_ota_image_identity
    SOURCES
        test_ota_image_identity.cpp
        ${COMP_DIR}/ota/ota_image_identity.cpp
    INCLUDES
        ${COMP_DIR}/ota
)

pm_add_host_test(
    test_stratum_work
    SHA256
    SOURCES
        test_stratum_work.cpp
        ${COMP_DIR}/pool/stratum_work.cpp
    INCLUDES
        ${COMP_DIR}/pool
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

# The job summary the status screens draw: block height, pool tag, network difficulty.
pm_add_host_test(
    test_coinbase_info
    SOURCES
        test_coinbase_info.cpp
        ${COMP_DIR}/pool/coinbase_info.cpp
    INCLUDES
        ${COMP_DIR}/pool
)

pm_add_host_test(
    test_sha256d
    SHA256
    SOURCES
        test_sha256d.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_sv2_noise_primitives
    SHA256
    SOURCES
        test_sv2_noise_primitives.cpp
        ${COMP_DIR}/pool/sv2/sv2_authority.cpp
        ${COMP_DIR}/pool/sv2/sv2_hash.cpp
)

# ---------------------------------------------------------------------------
# Stratum V2 Noise_NX handshake.
#
# Needs the vendored libsecp256k1 (EllSwift + Schnorr) and a host stand-in for
# the PSA ChaCha20-Poly1305 that ESP-IDF provides. USE_FORCE_WIDEMUL_INT64 keeps
# the library on its 32-bit field/scalar code, the path the ESP32-S3 (no 128-bit
# integer type) runs, on every host.
# ---------------------------------------------------------------------------
set(SECP256K1_DIR ${COMP_DIR}/vendor/secp256k1)

add_library(pm_secp256k1 STATIC
    ${SECP256K1_DIR}/src/secp256k1.c
    ${SECP256K1_DIR}/src/precomputed_ecmult.c
    ${SECP256K1_DIR}/src/precomputed_ecmult_gen.c
)
target_include_directories(pm_secp256k1 PUBLIC ${SECP256K1_DIR}/include)
target_include_directories(pm_secp256k1 PRIVATE ${SECP256K1_DIR}/src ${SECP256K1_DIR})
target_compile_definitions(pm_secp256k1 PRIVATE
    ENABLE_MODULE_ELLSWIFT=1
    ENABLE_MODULE_EXTRAKEYS=1
    ENABLE_MODULE_SCHNORRSIG=1
    ECMULT_WINDOW_SIZE=8
    USE_FORCE_WIDEMUL_INT64=1
)
# Matches the firmware component: sv2_noise.cpp supplies the illegal/error
# callbacks itself, so the library must not also define them.
# SECP256K1_STATIC is PUBLIC because without it a Windows build (secp256k1.h
# tests _WIN32) decorates the API as dllimport and every call fails to link.
target_compile_definitions(pm_secp256k1
    PRIVATE USE_EXTERNAL_DEFAULT_CALLBACKS=1
    PUBLIC SECP256K1_STATIC
)
if(MSVC)
    target_compile_options(pm_secp256k1 PRIVATE /w)
else()
    target_compile_options(pm_secp256k1 PRIVATE -w)
endif()

pm_add_host_test(
    test_sv2_noise
    SHA256
    SOURCES
        test_sv2_noise.cpp
        ${COMP_DIR}/pool/sv2/sv2_noise.cpp
        ${COMP_DIR}/pool/sv2/sv2_authority.cpp
        ${COMP_DIR}/pool/sv2/sv2_hash.cpp
        ${STUB_DIR}/psa/chachapoly_stub.cpp
        ${STUB_DIR}/esp_random_stub.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
    LIBS
        pm_secp256k1
)

# Stratum V2 client: version-rolling negotiation and propagation. Links the real
# client against recording stubs for the transport and connectivity notifier.
pm_add_host_test(
    test_sv2_client_version_rolling
    SHA256
    SOURCES
        test_sv2_client_version_rolling.cpp
        ${COMP_DIR}/pool/pool_client_base.cpp
        ${COMP_DIR}/pool/sv2/sv2_client.cpp
        ${COMP_DIR}/pool/coinbase_info.cpp
        ${COMP_DIR}/pool/sv2/sv2_codec.cpp
        ${COMP_DIR}/pool/sv2/sv2_noise.cpp
        ${COMP_DIR}/pool/sv2/sv2_authority.cpp
        ${COMP_DIR}/pool/sv2/sv2_hash.cpp
        ${COMP_DIR}/pool/stratum_work.cpp
        ${COMP_DIR}/core/input_validation.cpp
        ${STUB_DIR}/core/board_info_stub.cpp
        ${STUB_DIR}/pool/pool_transport_stub.cpp
        ${STUB_DIR}/core/connectivity_notifier_stub.cpp
        ${STUB_DIR}/psa/chachapoly_stub.cpp
        ${STUB_DIR}/esp_random_stub.cpp
    INCLUDES
        ${COMP_DIR}/core
    LIBS
        pm_secp256k1
)

# Pool supervisor: reconnect, backoff, failover, switch-back and pool faults.
# A pure state machine, so it links on its own.
pm_add_host_test(
    test_pool_supervisor
    SOURCES
        test_pool_supervisor.cpp
        ${COMP_DIR}/pool/pool_supervisor.cpp
    INCLUDES
        ${COMP_DIR}/core
)

# Pool runtime: the active client and published supervisor state the gateway
# reads, and PoolController (stratum_ctl's connect, failover and fault glue) driven
# against the real clients, supervisor, settings and fault registry, with the
# transport recorder in place of the network.
pm_add_host_test(
    test_pool_runtime
    SHA256
    SOURCES
        test_pool_runtime.cpp
        ${COMP_DIR}/pool/stratum_runtime.cpp
        ${COMP_DIR}/pool/pool_controller.cpp
        ${COMP_DIR}/pool/pool_supervisor.cpp
        ${COMP_DIR}/pool/work_queue.cpp
        ${COMP_DIR}/pool/pool_client_base.cpp
        ${COMP_DIR}/pool/stratum_client.cpp
        ${COMP_DIR}/pool/coinbase_info.cpp
        ${COMP_DIR}/pool/stratum_work.cpp
        ${COMP_DIR}/pool/sv2/sv2_client.cpp
        ${COMP_DIR}/pool/sv2/sv2_codec.cpp
        ${COMP_DIR}/pool/sv2/sv2_noise.cpp
        ${COMP_DIR}/pool/sv2/sv2_authority.cpp
        ${COMP_DIR}/pool/sv2/sv2_hash.cpp
        ${COMP_DIR}/helpers/json/json_view.cpp
        ${COMP_DIR}/helpers/json/json_writer.cpp
        ${COMP_DIR}/core/config_manager.cpp
        ${COMP_DIR}/core/connectivity_notifier.cpp
        ${COMP_DIR}/core/input_validation.cpp
        ${COMP_DIR}/core/fault_catalog.cpp
        ${COMP_DIR}/core/fault_registry.cpp
        ${COMP_DIR}/core/fault_actions.cpp
        ${COMP_DIR}/core/boot_record.cpp
        ${STUB_DIR}/core/board_info_stub.cpp
        ${STUB_DIR}/pool/pool_transport_stub.cpp
        ${STUB_DIR}/psa/chachapoly_stub.cpp
        ${STUB_DIR}/esp_random_stub.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
    LIBS
        pm_secp256k1
)

# Wi-Fi recovery policy: retries, credential revert, setup hotspot, DHCP and
# stack-restart deadlines, and the Wi-Fi faults. Pure, so it links on its own.
pm_add_host_test(
    test_wifi_recovery_policy
    SOURCES
        test_wifi_recovery_policy.cpp
        ${COMP_DIR}/wifi/wifi_recovery_policy.cpp
)

# Wi-Fi roaming policy: when a weak link scans, which access point moves the
# station, and the rescan and hold-off waits. Pure, so it links on its own.
pm_add_host_test(
    test_wifi_roam_policy
    SOURCES
        test_wifi_roam_policy.cpp
        ${COMP_DIR}/wifi/wifi_roam_policy.cpp
)

# ASIC watchdog and recovery ladder: when a dead or slow chain is re-initialised,
# power-cycled, rebooted or latched.
pm_add_host_test(
    test_asic_health_policy
    SOURCES
        test_asic_health_policy.cpp
        ${COMP_DIR}/core/asic_health_policy.cpp
)

# Thermal, regulator and fan holds: when hashing pauses, resumes and latches.
pm_add_host_test(
    test_power_hold_policy
    SOURCES
        test_power_hold_policy.cpp
        ${COMP_DIR}/core/power_hold_policy.cpp
)

# Input-power median the PD-budget governor acts on: outliers ignored, real changes followed.
pm_add_host_test(
    test_power_sample_filter
    SOURCES
        test_power_sample_filter.cpp
        ${COMP_DIR}/core/power_sample_filter.cpp
)

# Per temperature sensor: warming up, reading, degraded, failed, expected offline.
pm_add_host_test(
    test_sensor_health_policy
    SOURCES
        test_sensor_health_policy.cpp
        ${COMP_DIR}/core/sensor_health_policy.cpp
)

# Stratum V1 client: how a refused or broken session ends, and why. Links the
# real client against the recording transport and connectivity notifier.
pm_add_host_test(
    test_stratum_client_errors
    SHA256
    SOURCES
        test_stratum_client_errors.cpp
        ${COMP_DIR}/pool/pool_client_base.cpp
        ${COMP_DIR}/pool/stratum_client.cpp
        ${COMP_DIR}/pool/coinbase_info.cpp
        ${COMP_DIR}/pool/stratum_work.cpp
        ${COMP_DIR}/core/input_validation.cpp
        ${COMP_DIR}/helpers/json/json_view.cpp
        ${COMP_DIR}/helpers/json/json_writer.cpp
        ${STUB_DIR}/pool/pool_transport_stub.cpp
        ${STUB_DIR}/core/connectivity_notifier_stub.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_pool_url
    SOURCES
        test_pool_url.cpp
        ${COMP_DIR}/core/input_validation.cpp
    INCLUDES
        ${COMP_DIR}/core
)

# The name a device uses when none is stored: the board's (a blank setup-wizard field).
pm_add_host_test(
    test_dhcp_hostname
    SOURCES
        test_dhcp_hostname.cpp
        ${COMP_DIR}/core/input_validation.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_sv2_codec
    SOURCES
        test_sv2_codec.cpp
        ${COMP_DIR}/pool/sv2/sv2_codec.cpp
)

pm_add_host_test(
    test_bm1370_algorithms
    SOURCES
        test_bm1370_algorithms.cpp
        ${COMP_DIR}/asic/bm1370/bm1370_algorithms.cpp
    INCLUDES
        ${COMP_DIR}/asic
)

pm_add_host_test(
    test_asic_registry
    SOURCES
        test_asic_registry.cpp
        ${COMP_DIR}/asic/asic_registry.cpp
    INCLUDES
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_interface_defaults
    SOURCES
        test_interface_defaults.cpp
    INCLUDES
        ${COMP_DIR}/asic
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_bm1370_driver
    PRIVATE_ACCESS
    SOURCES
        test_bm1370_driver.cpp
        ${COMP_DIR}/asic/bm1370/bm1370_driver.cpp
        ${COMP_DIR}/asic/bm13xx/bm13xx_driver_base.cpp
        ${COMP_DIR}/asic/bm1370/bm1370_algorithms.cpp
        ${COMP_DIR}/asic/asic_registry.cpp
        ${COMP_DIR}/pm_hal/uart_bus.cpp
    INCLUDES
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_bm1373_driver
    PRIVATE_ACCESS
    SOURCES
        test_bm1373_driver.cpp
        ${COMP_DIR}/asic/bm1373/bm1373_driver.cpp
        ${COMP_DIR}/asic/bm13xx/bm13xx_driver_base.cpp
        ${COMP_DIR}/asic/bm1370/bm1370_algorithms.cpp
        ${COMP_DIR}/asic/asic_registry.cpp
        ${COMP_DIR}/pm_hal/uart_bus.cpp
    INCLUDES
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_a3197_driver
    SHA256 PRIVATE_ACCESS
    SOURCES
        test_a3197_driver.cpp
        ${COMP_DIR}/asic/a3197/a3197_driver.cpp
        ${COMP_DIR}/core/fault_injection.cpp
        ${COMP_DIR}/asic/asic_registry.cpp
        ${COMP_DIR}/pm_hal/uart_bus.cpp
    INCLUDES
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

# The configure-once ASIC control pin all four ASIC drivers use.
pm_add_host_test(
    test_asic_output_pin
    SOURCES
        test_asic_output_pin.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/asic
)

pm_add_host_test(
    test_ds4412_driver
    SOURCES
        test_ds4412_driver.cpp
        ${COMP_DIR}/voltage_regulator/ds4412/ds4412_driver.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/voltage_regulator/ds4412
)

pm_add_host_test(
    test_sic450_driver
    PRIVATE_ACCESS
    SOURCES
        test_sic450_driver.cpp
        ${COMP_DIR}/core/fault_injection.cpp
        ${COMP_DIR}/voltage_regulator/pmbus/pmbus_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/sic450/sic450_driver.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/voltage_regulator/sic450
)

pm_add_host_test(
    test_gpio_pgood_vr_driver
    SOURCES
        test_gpio_pgood_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/gpio_pgood/gpio_pgood_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/voltage_regulator/gpio_pgood
)

pm_add_host_test(
    test_tps546_driver
    SOURCES
        test_tps546_driver.cpp
        ${COMP_DIR}/core/fault_injection.cpp
        ${COMP_DIR}/voltage_regulator/pmbus/pmbus_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/tps546/tps546_driver.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/voltage_regulator/tps546
)

pm_add_host_test(
    test_tps536_driver
    SOURCES
        test_tps536_driver.cpp
        ${COMP_DIR}/core/fault_injection.cpp
        ${COMP_DIR}/voltage_regulator/pmbus/pmbus_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/tps536/tps53679_driver.cpp
        ${COMP_DIR}/voltage_regulator/tps536/tps53647_driver.cpp
        ${COMP_DIR}/voltage_regulator/tps536/tps536_driver_base.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
        ${COMP_DIR}/voltage_regulator/tps536
)

pm_add_host_test(
    test_vr_registry
    SOURCES
        test_vr_registry.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
)

pm_add_host_test(
    test_hash_rail_resolver
    SOURCES
        test_hash_rail_resolver.cpp
        ${COMP_DIR}/voltage_regulator/dumb/dumb_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/gpio_pgood/gpio_pgood_vr_driver.cpp
        ${COMP_DIR}/voltage_regulator/vr_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/voltage_regulator
)

pm_add_host_test(
    test_husb238a_driver
    SOURCES
        test_husb238a_driver.cpp
        ${COMP_DIR}/power_domain/husb238a/husb238a_driver.cpp
        ${COMP_DIR}/power_domain/power_domain_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/pm_hal
        ${COMP_DIR}/power_domain
        ${COMP_DIR}/power_domain/husb238a
)

pm_add_host_test(
    test_display_registry
    SOURCES
        test_display_registry.cpp
        ${COMP_DIR}/ui_devices/display/display_registry.cpp
    INCLUDES
        ${COMP_DIR}/ui_devices/display
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_pixel_led_registry
    SOURCES
        test_pixel_led_registry.cpp
        ${COMP_DIR}/ui_devices/pixel_led/pixel_led_registry.cpp
    INCLUDES
        ${COMP_DIR}/ui_devices/pixel_led
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_stack_watch
    SOURCES
        test_stack_watch.cpp
        ${COMP_DIR}/helpers/memory/heap_caps_helper.cpp
)

pm_add_host_test(
    test_ws2812b_symbols
    SOURCES
        test_ws2812b_symbols.cpp
)

pm_add_host_test(
    test_fault_registry
    SOURCES
        test_fault_registry.cpp
        ${COMP_DIR}/core/fault_catalog.cpp
        ${COMP_DIR}/core/fault_registry.cpp
        ${COMP_DIR}/core/fault_actions.cpp
        ${COMP_DIR}/core/boot_record.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_config_manager
    SOURCES
        test_config_manager.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_button_input_router
    SOURCES
        test_button_input_router.cpp
        ${COMP_DIR}/ui_devices/input/button_input_router.cpp
        ${COMP_DIR}/ui_devices/input/gpio_button/gpio_button_input_device.cpp
        ${COMP_DIR}/helpers/memory/heap_caps_helper.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_json_helpers
    SOURCES
        test_json_helpers.cpp
        ${COMP_DIR}/helpers/json/json_view.cpp
        ${COMP_DIR}/helpers/json/json_writer.cpp
)

# One hashrate unit table for the stats log and the display status.
pm_add_host_test(
    test_hashrate_units
    SOURCES
        test_hashrate_units.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_bounded_copy
    SOURCES
        test_bounded_copy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_ipv4_text
    SOURCES
        test_ipv4_text.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_uart_bus
    SOURCES
        test_uart_bus.cpp
        ${COMP_DIR}/pm_hal/uart_bus.cpp
    INCLUDES
        ${COMP_DIR}/pm_hal
)

# The GPIO, UART and SPI stubs reject what ESP-IDF rejects (pin map, null, oversize).
pm_add_host_test(
    test_hal_stubs
    SOURCES
        test_hal_stubs.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

# Shared register-device helper for the thermal I2C drivers.
pm_add_host_test(
    test_i2c_register_device
    SOURCES
        test_i2c_register_device.cpp
        ${COMP_DIR}/pm_hal/i2c_register_device.cpp
)

pm_add_host_test(
    test_emc2302_driver
    SOURCES
        test_emc2302_driver.cpp
        ${COMP_DIR}/thermal/emc2302/emc2302_driver.cpp
        ${COMP_DIR}/pm_hal/i2c_register_device.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
        ${COMP_DIR}/thermal/emc2302
)

pm_add_host_test(
    test_emc2101_driver
    SOURCES
        test_emc2101_driver.cpp
        ${COMP_DIR}/thermal/emc2101/emc2101_driver.cpp
        ${COMP_DIR}/pm_hal/i2c_register_device.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
        ${COMP_DIR}/thermal/emc2101
)

pm_add_host_test(
    test_thermal_registry
    SOURCES
        test_thermal_registry.cpp
        ${COMP_DIR}/thermal/tmp1075/tmp1075_driver.cpp
        ${COMP_DIR}/thermal/emc2101/emc2101_driver.cpp
        ${COMP_DIR}/thermal/emc2302/emc2302_driver.cpp
        ${COMP_DIR}/thermal/pwm_fan/pwm_fan_driver.cpp
        ${COMP_DIR}/pm_hal/gpio_manager.cpp
        ${COMP_DIR}/pm_hal/i2c_register_device.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/pm_hal
        ${COMP_DIR}/thermal
        ${COMP_DIR}/thermal/tmp1075
        ${COMP_DIR}/thermal/emc2101
        ${COMP_DIR}/thermal/emc2302
        ${COMP_DIR}/thermal/pwm_fan
)

pm_add_host_test(
    test_fan_pid
    SOURCES
        test_fan_pid.cpp
        ${COMP_DIR}/thermal/fan_pid.cpp
        ${COMP_DIR}/thermal/fan_rpm_limiter.cpp
    INCLUDES
        ${COMP_DIR}/thermal
)

# Thermal zone escalation: one hot reading never escalates a zone, two in a row do.
pm_add_host_test(
    test_zone_state_filter
    SOURCES
        test_zone_state_filter.cpp
        ${COMP_DIR}/thermal/zone_state_filter.cpp
)

pm_add_host_test(
    test_pwm_fan_driver
    SOURCES
        test_pwm_fan_driver.cpp
        ${COMP_DIR}/thermal/pwm_fan/pwm_fan_driver.cpp
        ${COMP_DIR}/pm_hal/gpio_manager.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
        ${COMP_DIR}/thermal/pwm_fan
        ${COMP_DIR}/pm_hal
)

pm_add_host_test(
    test_tmp1075_driver
    SOURCES
        test_tmp1075_driver.cpp
        ${COMP_DIR}/thermal/tmp1075/tmp1075_driver.cpp
        ${COMP_DIR}/pm_hal/i2c_register_device.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
        ${COMP_DIR}/thermal/tmp1075
)

if(CJSON_SOURCES)
    pm_add_host_test(
        test_firmware_update_policy
        SOURCES
            test_firmware_update_policy.cpp
            ${COMP_DIR}/gateway/firmware_update_policy.cpp
            ${CJSON_SOURCES}
        INCLUDES
            ${COMP_DIR}/gateway
            ${CJSON_INCLUDES}
    )

    pm_add_host_test(
        test_timezone_service_parse
        SOURCES
            test_timezone_service_parse.cpp
            ${COMP_DIR}/gateway/timezone_service_parse.cpp
            ${CJSON_SOURCES}
        INCLUDES
            ${COMP_DIR}/gateway
            ${CJSON_INCLUDES}
    )

    pm_add_host_test(
        test_gateway_thermal_config
        SOURCES
            test_gateway_thermal_config.cpp
            ${COMP_DIR}/gateway/gateway_thermal_config.cpp
            ${CJSON_SOURCES}
        INCLUDES
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${COMP_DIR}/thermal
            ${CJSON_INCLUDES}
    )

    # The metrics sampler's rings and display means.
    pm_add_host_test(
        test_gateway_metrics_history
        SOURCES
            test_gateway_metrics_history.cpp
            ${COMP_DIR}/gateway/gateway_metrics_history.cpp
            ${COMP_DIR}/gateway/hashrate_history.cpp
            ${CJSON_SOURCES}
        INCLUDES
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CJSON_INCLUDES}
    )

    # A request body of nested brackets must be refused, not parsed until the stack is gone.
    pm_add_host_test(
        test_json_nesting_limit
        SOURCES
            test_json_nesting_limit.cpp
            ${CJSON_SOURCES}
        INCLUDES
            ${CJSON_INCLUDES}
    )
else()
    message(WARNING "Skipping json_nesting_limit host tests (cJSON not found).")
    message(WARNING "Skipping timezone_service_parse host tests (cJSON not found).")
    message(WARNING "Skipping firmware_update_policy host tests (cJSON not found).")
    message(WARNING "Skipping gateway_thermal_config host tests (cJSON not found).")
    message(WARNING "Skipping gateway_metrics_history host tests (cJSON not found).")
endif()

pm_add_host_test(
    test_share_scoreboard
    SOURCES
        test_share_scoreboard.cpp
        ${COMP_DIR}/mining/share_scoreboard.cpp
)

pm_add_host_test(
    test_share_stats
    SOURCES
        test_share_stats.cpp
        ${COMP_DIR}/mining/share_stats.cpp
        ${COMP_DIR}/mining/share_scoreboard.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_recent_work_ring
    SOURCES
        test_recent_work_ring.cpp
        ${COMP_DIR}/mining/recent_work_ring.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_poll_liveness
    SOURCES
        test_poll_liveness.cpp
        ${COMP_DIR}/mining/poll_liveness.cpp
)

pm_add_host_test(
    test_version_bits_window
    SOURCES
        test_version_bits_window.cpp
        ${COMP_DIR}/mining/version_bits_window.cpp
)

pm_add_host_test(
    test_adaptive_work_rotation
    SOURCES
        test_adaptive_work_rotation.cpp
        ${COMP_DIR}/mining/adaptive_work_rotation.cpp
)

pm_add_host_test(
    test_hit_difficulty_autotune
    SOURCES
        test_hit_difficulty_autotune.cpp
        ${COMP_DIR}/mining/hit_difficulty_autotune.cpp
)

pm_add_host_test(
    test_pool_latency
    SOURCES
        test_pool_latency.cpp
        ${COMP_DIR}/mining/pool_latency.cpp
)

pm_add_host_test(
    test_celebration_latches
    SOURCES
        test_celebration_latches.cpp
)

pm_add_host_test(
    test_hashrate_history
    SOURCES
        test_hashrate_history.cpp
        ${COMP_DIR}/gateway/hashrate_history.cpp
)

pm_add_host_test(
    test_asic_temperature_resolver
    SOURCES
        test_asic_temperature_resolver.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_asic_voltage_resolver
    SOURCES
        test_asic_voltage_resolver.cpp
    INCLUDES
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_temp_sensor_adapters
    SOURCES
        test_temp_sensor_adapters.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../main/temp_sensor_adapters.cpp
        ${COMP_DIR}/core/fault_injection.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
        ${COMP_DIR}/asic
        ${COMP_DIR}/voltage_regulator
        ${CMAKE_CURRENT_SOURCE_DIR}/../main
)

pm_add_host_test(
    test_thermal_controller
    SOURCES
        test_thermal_controller.cpp
        ${COMP_DIR}/thermal/thermal_controller.cpp
        ${COMP_DIR}/thermal/fan_pid.cpp
        ${COMP_DIR}/thermal/fan_rpm_limiter.cpp
        ${COMP_DIR}/thermal/zone_state_filter.cpp
        ${COMP_DIR}/core/sensor_health_policy.cpp
        ${COMP_DIR}/core/fault_injection.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/thermal
)

pm_add_host_test(
    test_known_work_probe
    SOURCES
        test_known_work_probe.cpp
        ${COMP_DIR}/asic/known_work_probe.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/asic
)

pm_add_host_test(
    test_asic_chip_count
    SOURCES
        test_asic_chip_count.cpp
        ${COMP_DIR}/asic/asic_chip_count.cpp
        ${COMP_DIR}/core/fault_catalog.cpp
        ${COMP_DIR}/core/fault_registry.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/asic
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_dvfs_controller
    SOURCES
        test_dvfs_controller.cpp
        ${COMP_DIR}/mining/dvfs_controller.cpp
        ${COMP_DIR}/core/mining_mode_settings.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_mining_mode_settings
    SOURCES
        test_mining_mode_settings.cpp
        ${COMP_DIR}/core/mining_mode_settings.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_wifi_credential_store
    SOURCES
        test_wifi_credential_store.cpp
        ${COMP_DIR}/wifi/wifi_credential_store.cpp
        ${COMP_DIR}/core/config_manager.cpp
        ${COMP_DIR}/core/input_validation.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/wifi
)

pm_add_host_test(
    test_asic_command_queue
    SOURCES
        test_asic_command_queue.cpp
        ${COMP_DIR}/asic/asic_command_queue.cpp
        ${COMP_DIR}/helpers/memory/heap_caps_helper.cpp
        ${COMP_DIR}/core/fault_injection.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/asic
)

pm_add_host_test(
    test_restart_sequence
    SOURCES
        test_restart_sequence.cpp
        ${COMP_DIR}/core/restart_sequence.cpp
        ${COMP_DIR}/core/component_registry.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_factory_reset
    SOURCES
        test_factory_reset.cpp
        ${COMP_DIR}/core/factory_reset.cpp
        ${COMP_DIR}/core/config_manager.cpp
        ${COMP_DIR}/core/restart_sequence.cpp
        ${COMP_DIR}/core/component_registry.cpp
        ${COMP_DIR}/core/fault_actions.cpp
    INCLUDES
        ${COMP_DIR}/core
        ${COMP_DIR}/core/generated
        ${CMAKE_CURRENT_SOURCE_DIR}
)

pm_add_host_test(
    test_mdns_probe_tiebreak
    SOURCES
        test_mdns_probe_tiebreak.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/vendor/mdns/private_include
)

# Real PoolTransport over the scripted socket / esp-tls fake (stubs/net_fake.h).
pm_add_host_test(
    test_pool_transport
    SOURCES
        test_pool_transport.cpp
        ${COMP_DIR}/pool/pool_transport.cpp
        ${COMP_DIR}/helpers/memory/heap_caps_helper.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/pool
)

pm_add_host_test(
    test_wifi_disconnect
    SOURCES
        test_wifi_disconnect.cpp
        ${COMP_DIR}/wifi/wifi_disconnect_reason.cpp
        ${COMP_DIR}/wifi/wifi_scan_list.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/wifi
)

pm_add_host_test(
    test_hash_gate_policy
    SOURCES
        test_hash_gate_policy.cpp
        ${COMP_DIR}/mining/hash_gate_policy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/mining
)

# The dispatch bookkeeping: current work, version mask, job flags.
pm_add_host_test(
    test_work_dispatch_state
    SOURCES
        test_work_dispatch_state.cpp
        ${COMP_DIR}/mining/work_dispatch_state.cpp
)

# The ASIC health ladder run against a fake chain.
pm_add_host_test(
    test_asic_health_monitor
    SOURCES
        test_asic_health_monitor.cpp
        ${COMP_DIR}/mining/asic_health_monitor.cpp
        ${COMP_DIR}/core/asic_health_policy.cpp
        ${COMP_DIR}/core/fault_catalog.cpp
        ${COMP_DIR}/core/fault_registry.cpp
        ${COMP_DIR}/core/fault_actions.cpp
        ${COMP_DIR}/core/boot_record.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

# The heavy-path claim, maintenance clock and hashrate hold.
pm_add_host_test(
    test_maintenance_state
    SOURCES
        test_maintenance_state.cpp
        ${COMP_DIR}/mining/maintenance_state.cpp
)

# The gate's state and arm ladder.
pm_add_host_test(
    test_hash_gate_state
    SOURCES
        test_hash_gate_state.cpp
        ${COMP_DIR}/mining/hash_gate_state.cpp
        ${COMP_DIR}/mining/hash_gate_policy.cpp
)

pm_add_host_test(
    test_vr_supervision_policy
    SOURCES
        test_vr_supervision_policy.cpp
        ${COMP_DIR}/voltage_regulator/vr_supervision_policy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/voltage_regulator
)

# The 1 Hz supervisor against fakes bound through PowerSupervisor::Deps.
pm_add_host_test(
    test_power_supervisor
    SOURCES
        test_power_supervisor.cpp
        ${COMP_DIR}/supervision/power_supervisor.cpp
        ${COMP_DIR}/core/restart_sequence.cpp
        ${COMP_DIR}/core/component_registry.cpp
        ${COMP_DIR}/thermal/thermal_controller.cpp
        ${COMP_DIR}/thermal/fan_pid.cpp
        ${COMP_DIR}/thermal/fan_rpm_limiter.cpp
        ${COMP_DIR}/thermal/zone_state_filter.cpp
        ${COMP_DIR}/core/sensor_health_policy.cpp
        ${COMP_DIR}/core/fault_injection.cpp
        ${COMP_DIR}/core/fault_catalog.cpp
        ${COMP_DIR}/core/fault_registry.cpp
        ${COMP_DIR}/core/fault_actions.cpp
        ${COMP_DIR}/core/boot_record.cpp
        ${COMP_DIR}/core/power_hold_policy.cpp
        ${COMP_DIR}/core/frequency_governor.cpp
        ${COMP_DIR}/core/power_sample_filter.cpp
        ${COMP_DIR}/core/asic_health_policy.cpp
        ${COMP_DIR}/core/fan_tune_policy.cpp
        ${COMP_DIR}/core/mining_mode_settings.cpp
        ${COMP_DIR}/core/config_manager.cpp
        ${COMP_DIR}/voltage_regulator/vr_supervision_policy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
)

# Thermal NVS keys, the per-zone key scheme and the boot load/repair.
pm_add_host_test(
    test_thermal_settings
    SOURCES
        test_thermal_settings.cpp
        ${COMP_DIR}/thermal/thermal_settings.cpp
        ${COMP_DIR}/core/config_manager.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
        ${COMP_DIR}/thermal
)

# The real ConnectivityNotifier: both channels, change-only publish, ids, capacity.
pm_add_host_test(
    test_connectivity_notifier
    SOURCES
        test_connectivity_notifier.cpp
        ${COMP_DIR}/core/connectivity_notifier.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_frequency_governor
    SOURCES
        test_frequency_governor.cpp
        ${COMP_DIR}/core/frequency_governor.cpp
        ${COMP_DIR}/core/power_sample_filter.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_fan_tune_policy
    SOURCES
        test_fan_tune_policy.cpp
        ${COMP_DIR}/core/fan_tune_policy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_host_test(
    test_voltage_autotune_policy
    SOURCES
        test_voltage_autotune_policy.cpp
        ${COMP_DIR}/core/voltage_autotune_policy.cpp
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${COMP_DIR}/core
)

pm_add_python_test(build_pipeline_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_build_pipeline.py TIMEOUT 120)
pm_add_python_test(component_manifest_compatibility_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_component_manifests.py TIMEOUT 180)
pm_add_python_test(llvm_coverage_tool_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_llvm_coverage_tool.py)
pm_add_python_test(misra_compliance_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_misra_compliance.py)
pm_add_python_test(system_integration_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_system_integration.py)
pm_add_python_test(runtime_stability_audit_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_runtime_stability_audit.py)
pm_add_python_test(generate_timezone_assets_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_generate_timezone_assets.py)
pm_add_python_test(http_api_integration_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_http_api_integration.py)
pm_add_python_test(check_ext_ram_bss_tests ${CMAKE_CURRENT_SOURCE_DIR}/test_check_ext_ram_bss.py)
