# SPDX-License-Identifier: GPL-3.0-only
# The `bt` component is always present in ESP-IDF and compiles to nothing when
# CONFIG_BT_ENABLED is not set, so it can be required unconditionally; the
# NimBLE body of setup_ble_service.cpp is guarded on CONFIG_BT_NIMBLE_ENABLED.
idf_component_register(SRCS
                       "setup_ble_protocol.cpp"
                       "setup_ble_service.cpp" INCLUDE_DIRS
                       ".." REQUIRES core wifi helpers bt esp_coex esp_wifi freertos nvs_flash)
