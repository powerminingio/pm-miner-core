// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_scan_list.h
 * @brief Scan result list: one entry per SSID, strongest first
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_wifi_types.h"
#include "wifi_limits.h"
#include "wifi_roam_policy.h"

namespace PMWifi
{

/**
 * @brief Visible Wi-Fi network scan result
 */
struct ScannedNetwork
{
    char ssid[kMaxSsidLength];
    int8_t rssi;
    wifi_auth_mode_t auth_mode;
    uint8_t channel;
    uint8_t bssid[6]; ///< The strongest access point seen for the SSID (roaming)
};

/// Reset @p count entries to empty.
void clearScannedNetworks(ScannedNetwork *networks, size_t count);

/// Index of @p ssid in @p networks; false when it is not there.
bool findScannedNetwork(const ScannedNetwork *networks, size_t count, const char *ssid,
                        size_t *out_index);

/**
 * @brief Add one scan record, or replace the entry for its SSID when this one is stronger
 *
 * Hidden networks (empty SSID) are skipped; once @p max_networks entries exist, new SSIDs
 * are dropped.
 */
void upsertScannedNetwork(ScannedNetwork *networks, size_t max_networks, size_t *count,
                          const wifi_ap_record_t &record);

/**
 * @brief The strongest access point of @p ssid that is not in @p avoided
 * @return false when the records hold none
 */
bool strongestAccessPoint(const wifi_ap_record_t *records, size_t count, const char *ssid,
                          const AvoidedAccessPoints &avoided, ScannedNetwork *out);

/// Strongest signal first.
void sortScannedNetworksBySignal(ScannedNetwork *networks, size_t count);

} // namespace PMWifi
