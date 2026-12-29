// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_nvs_keys.h
 * @brief NVS keys of the Wi-Fi station settings
 *
 * The one definition of each key. WiFiManager owns the settings; the gateway,
 * the BLE setup service and boot (system_init) read or write them through
 * these names.
 *
 * The key strings are stored on devices in use: they never change.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

namespace PMWifi
{

inline constexpr const char *NVS_KEY_WIFI_SSID = "wifi_ssid";
inline constexpr const char *NVS_KEY_WIFI_PASS = "wifi_pass";
inline constexpr const char *NVS_KEY_WIFI_HOST = "wifi_host";

} // namespace PMWifi
