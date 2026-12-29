# SPDX-License-Identifier: GPL-3.0-only
#Helpers Component
#Shared reusable helpers for cross-component logic

idf_component_register(SRCS "json/json_view.cpp"
                            "json/json_writer.cpp"
                            "memory/heap_caps_helper.cpp"
                            "crypto/sha256d.cpp"
                       INCLUDE_DIRS ".."
                       REQUIRES log freertos mbedtls
                       PRIV_REQUIRES esp_security esp_timer)  # sha256d SHA engine; stack watch clock
