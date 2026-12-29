# SPDX-License-Identifier: GPL-3.0-only
#Core Component
#Central framework components for PM - Miner

idf_component_register(SRCS "asic_health_policy.cpp"
                            "boot_record.cpp"
                            "component_registry.cpp"
                            "config_manager.cpp"
                            "connectivity_notifier.cpp"
                            "factory_reset.cpp"
                            "fault_actions.cpp"
                            "fault_catalog.cpp"
                            "fault_injection.cpp"
                            "fault_registry.cpp"
                            "input_validation.cpp"
                            "mining_mode_settings.cpp"
                            "frequency_governor.cpp"
                            "power_hold_policy.cpp"
                            "power_sample_filter.cpp"
                            "voltage_autotune_policy.cpp"
                            "fan_tune_policy.cpp"
                            "restart_sequence.cpp"
                            "sensor_health_policy.cpp"
                            "generated/board_config.cpp"
                            "generated/nvs_defaults_apply.cpp" INCLUDE_DIRS ".."
                            "generated" REQUIRES
                            esp_driver_gpio
                            esp_driver_i2c
                            esp_driver_spi
                            esp_driver_uart
                            esp_timer
                            nvs_flash
                            freertos)
