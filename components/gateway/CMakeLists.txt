# SPDX-License-Identifier: GPL-3.0-only
#Unified device gateway for cross-component status/config access

idf_component_register(
    SRCS
        "config_request.cpp"
        "device_gateway.cpp"
        "device_state.cpp"
        "gateway_config_applier.cpp"
        "gateway_config_json.cpp"
        "gateway_config_validator.cpp"
        "gateway_context.cpp"
        "gateway_metrics_history.cpp"
        "gateway_metrics_sampler.cpp"
        "gateway_status_json.cpp"
        "network_services_starter.cpp"
        "gateway_thermal_config.cpp"
        "hashrate_history.cpp"
        "wall_clock_sync.cpp"
        "timezone_service.cpp"
        "timezone_service_parse.cpp"
        "gateway_http_get.cpp"
        "firmware_update_policy.cpp"
        "firmware_update_service.cpp"
    INCLUDE_DIRS ".."
    REQUIRES core asic mining voltage_regulator thermal wifi pool helpers ota freertos
             esp_timer esp_system esp_app_format app_update spi_flash espressif__cjson
             esp_http_client esp-tls mbedtls lwip esp_netif)
