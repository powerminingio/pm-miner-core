// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_scan_cache.h
 * @brief Background Wi-Fi network scan and its cached result
 *
 * One non-blocking active scan at a time; the result (deduplicated, strongest first,
 * wifi_scan_list.h) is cached for GET /api/wifi/scan and the BLE setup service. A scan hops
 * the radio off the hotspot channel, so a new one is refused within 10 s of the last result;
 * one whose SCAN_DONE never came counts as over after 15 s. With Bluetooth enabled the scan
 * uses the driver's dwell times (applyScanTiming(), AGENTS.md). The result arrays live in
 * PSRAM. WiFiManager decides when a scan may run (Wi-Fi up, STA or APSTA mode, no portal
 * test join).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "wifi_scan_list.h"
#include <cstddef>
#include <cstdint>

namespace PMWifi
{

/// Maximum Wi-Fi networks returned by scan API
static constexpr size_t kMaxScannedNetworks = 16;

/**
 * @brief The network scan cache (one per WiFiManager)
 */
class WifiScanCache
{
  public:
    /**
     * @brief Start a non-blocking active scan; the result arrives with onScanDone()
     * @return ESP_OK when started; ESP_ERR_NOT_FINISHED while one runs or within 10 s of
     *         the last result; the esp_wifi_scan_start() error otherwise
     */
    esp_err_t startScan();

    /// WIFI_EVENT_SCAN_DONE (event loop): read the driver's list into the cache.
    void onScanDone(const wifi_event_sta_scan_done_t *done);

    /**
     * @brief Copy the cached networks, strongest first
     *
     * @param out_networks Output array
     * @param max_networks Output array capacity
     * @param out_count    Number of entries written
     * @param out_age_ms   Age of the result; UINT32_MAX when no scan has completed (optional)
     * @param out_scanning True while a scan is running (optional)
     */
    void getScannedNetworks(ScannedNetwork *out_networks, size_t max_networks, size_t *out_count,
                            uint32_t *out_age_ms, bool *out_scanning) const;

    /**
     * @brief The strongest access point of one network in the last scan
     *
     * @param ssid         Network to look up
     * @param avoided      Access points to leave out
     * @param out          The access point, when found
     * @param out_age_ms   Age of the result; UINT32_MAX when no scan has completed
     * @param out_scanning True while a scan is running
     * @return true when the result holds one
     */
    bool findAccessPoint(const char *ssid, const AvoidedAccessPoints &avoided,
                         ScannedNetwork *out, uint32_t *out_age_ms, bool *out_scanning) const;

    /// Stop a running scan; a SCAN_DONE that still arrives is discarded.
    void abortNetworkScan();

  private:
    bool isScanRunning(uint32_t now_ms) const;
    static uint32_t nowMs();

    // The result arrays themselves live in PSRAM (wifi_scan_cache.cpp).
    mutable portMUX_TYPE scan_lock_ = portMUX_INITIALIZER_UNLOCKED;
    bool scan_in_progress_ = false;
    bool scan_cache_valid_ = false;
    size_t scan_cache_count_ = 0U;
    size_t scan_record_count_ = 0U;
    uint32_t scan_cache_time_ms_ = 0U;
    uint32_t scan_started_ms_ = 0U;
};

} // namespace PMWifi
