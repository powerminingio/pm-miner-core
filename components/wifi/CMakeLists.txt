# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(SRCS
                       "wifi_manager.cpp"
                       "wifi_recovery_policy.cpp"
                       "wifi_roam_policy.cpp"
                       "wifi_credential_store.cpp"
                       "wifi_disconnect_reason.cpp"
                       "wifi_scan_list.cpp"
                       "wifi_scan_cache.cpp"
                       "mdns_announcer.cpp"
                       "sta_dns_fallback.cpp"
                       "provisioning_identity.cpp" INCLUDE_DIRS
                       ".." REQUIRES core esp_wifi esp_event esp_netif esp_timer esp_app_format freertos nvs_flash
                       mdns)
