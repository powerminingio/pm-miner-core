# SPDX-License-Identifier: GPL-3.0-only
#Main application component

idf_component_register(SRCS "main.cpp"
                            "system_init.cpp"
                            "task_manager.cpp"
                            "serial_commands.cpp"
                            "self_test.cpp"
                            "temp_sensor_adapters.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES boot core pm_hal asic pool mining voltage_regulator thermal wifi bluetooth
                                power_domain supervision http_api ota gateway ui_devices logging helpers
                                freertos nvs_flash esp_wifi esp_event esp_netif
                                esp_driver_gpio app_update)
