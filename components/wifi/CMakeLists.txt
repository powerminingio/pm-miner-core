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
                       "sta_address_hold.cpp"
                       "provisioning_identity.cpp" INCLUDE_DIRS
                       ".." REQUIRES core esp_wifi esp_event esp_netif esp_timer esp_app_format freertos nvs_flash
                       lwip mdns)

# A roam keeps the station's address (sta_address_hold.h). ESP-IDF's default handlers are
# static and always registered; the actions they call are not.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_netif_action_connected"
                      "-Wl,--wrap=esp_netif_action_disconnected")
