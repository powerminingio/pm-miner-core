// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_scan_cache.cpp
 * @brief Background Wi-Fi network scan and its cached result
 *
 * Moved out of wifi_manager.cpp as is; the log tag stays the Wi-Fi manager's.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_scan_cache.h"
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/task.h"
#include <cstring>

static const char *const TAG = "WiFiManager";

static constexpr uint32_t kScanActiveMinMs = 120U;
static constexpr uint32_t kScanActiveMaxMs = 320U;

/**
 * @brief Apply the active-scan dwell times, unless Bluetooth owns the radio.
 *
 * ESP-IDF refuses a scan that specifies its own active dwell times while
 * Bluetooth is enabled -- coexistence arbitrates the radio and needs the driver
 * defaults. It logs `Should use default active scan time parameter for WiFi scan
 * when Bluetooth is enabled` and the scan yields nothing, which shows up as an
 * empty network list in the provisioning UI. Leaving scan_time zeroed asks for
 * the defaults.
 */
static void applyScanTiming(wifi_scan_config_t &scan_cfg)
{
#if defined(CONFIG_BT_ENABLED)
    (void)scan_cfg;
#else
    scan_cfg.scan_time.active.min = kScanActiveMinMs;
    scan_cfg.scan_time.active.max = kScanActiveMaxMs;
#endif
}
static constexpr size_t kScanRecordReadLimit = 32U;

EXT_RAM_BSS_ATTR static wifi_ap_record_t s_scan_records[kScanRecordReadLimit] = {};

namespace PMWifi
{

/// Networks from the last completed scan, served by GET /api/wifi/scan.
EXT_RAM_BSS_ATTR static ScannedNetwork s_scan_cache[kMaxScannedNetworks] = {};
/// Built on the event loop, then copied into s_scan_cache under scan_lock_.
EXT_RAM_BSS_ATTR static ScannedNetwork s_scan_staging[kMaxScannedNetworks] = {};
/// A scan hops the radio off the hotspot channel; a phone on it loses frames meanwhile.
static constexpr uint32_t kScanMinIntervalMs = 10000U;
/// A scan without SCAN_DONE after this long is treated as over.
static constexpr uint32_t kScanStaleMs = 15000U;

/// The same tick clock as WiFiManager::nowMs().
uint32_t WifiScanCache::nowMs()
{
    return static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
}

bool WifiScanCache::isScanRunning(uint32_t now_ms) const
{
    // A scan whose SCAN_DONE never arrived must not block every later one.
    return scan_in_progress_ && ((now_ms - scan_started_ms_) < kScanStaleMs);
}

esp_err_t WifiScanCache::startScan()
{
    const uint32_t now_ms = nowMs();
    bool refuse = false;
    portENTER_CRITICAL(&scan_lock_);
    if (isScanRunning(now_ms) ||
        (scan_cache_valid_ && ((now_ms - scan_cache_time_ms_) < kScanMinIntervalMs)))
    {
        refuse = true;
    }
    else
    {
        scan_in_progress_ = true;
        scan_started_ms_ = now_ms;
    }
    portEXIT_CRITICAL(&scan_lock_);
    if (refuse)
    {
        return ESP_ERR_NOT_FINISHED;
    }

    wifi_scan_config_t scan_cfg = {};
    scan_cfg.show_hidden = false;
    scan_cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    applyScanTiming(scan_cfg);

    // Non-blocking: results arrive with WIFI_EVENT_SCAN_DONE (onScanDone). The
    // caller is usually the single httpd task, which must keep answering the
    // setup page's requests while the radio scans.
    const esp_err_t err = esp_wifi_scan_start(&scan_cfg, false);
    if (err != ESP_OK)
    {
        portENTER_CRITICAL(&scan_lock_);
        scan_in_progress_ = false;
        portEXIT_CRITICAL(&scan_lock_);
        ESP_LOGW(TAG, "WiFi scan failed to start: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

void WifiScanCache::onScanDone(const wifi_event_sta_scan_done_t *done)
{
    bool expected = false;
    portENTER_CRITICAL(&scan_lock_);
    expected = scan_in_progress_;
    portEXIT_CRITICAL(&scan_lock_);

    if (!expected || (done == nullptr) || (done->status != 0U))
    {
        // Failed, stopped by abortNetworkScan(), or not ours: free the driver's
        // list and keep the previous cache.
        if (expected)
        {
            ESP_LOGI(TAG, "WiFi scan ended without results (status %u)",
                     (done != nullptr) ? static_cast<unsigned int>(done->status) : 0U);
        }
        (void)esp_wifi_clear_ap_list();
        portENTER_CRITICAL(&scan_lock_);
        scan_in_progress_ = false;
        portEXIT_CRITICAL(&scan_lock_);
        return;
    }

    (void)std::memset(s_scan_records, 0, sizeof(s_scan_records));
    uint16_t record_count = static_cast<uint16_t>(kScanRecordReadLimit);
    // Reads up to record_count and frees the driver's whole list.
    const esp_err_t err = esp_wifi_scan_get_ap_records(&record_count, s_scan_records);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to read WiFi scan records: %s", esp_err_to_name(err));
        record_count = 0U;
    }

    size_t staged_count = 0U;
    clearScannedNetworks(s_scan_staging, kMaxScannedNetworks);
    for (uint16_t i = 0U; i < record_count; i++)
    {
        upsertScannedNetwork(s_scan_staging, kMaxScannedNetworks, &staged_count,
                             s_scan_records[i]);
    }
    sortScannedNetworksBySignal(s_scan_staging, staged_count);

    const uint32_t now_ms = nowMs();
    portENTER_CRITICAL(&scan_lock_);
    (void)std::memcpy(s_scan_cache, s_scan_staging, sizeof(s_scan_cache));
    scan_cache_count_ = staged_count;
    scan_record_count_ = record_count;
    scan_cache_time_ms_ = now_ms;
    scan_cache_valid_ = (err == ESP_OK);
    scan_in_progress_ = false;
    portEXIT_CRITICAL(&scan_lock_);

    ESP_LOGI(TAG, "WiFi scan done: %u networks", static_cast<unsigned int>(staged_count));
}

void WifiScanCache::getScannedNetworks(ScannedNetwork *out_networks, size_t max_networks,
                                       size_t *out_count, uint32_t *out_age_ms,
                                       bool *out_scanning) const
{
    if ((out_networks == nullptr) || (out_count == nullptr) || (max_networks == 0U))
    {
        return;
    }

    const uint32_t now_ms = nowMs();
    const size_t copy_max = (max_networks < kMaxScannedNetworks) ? max_networks : kMaxScannedNetworks;
    portENTER_CRITICAL(&scan_lock_);
    const size_t count = (scan_cache_count_ < copy_max) ? scan_cache_count_ : copy_max;
    (void)std::memcpy(out_networks, s_scan_cache, count * sizeof(ScannedNetwork));
    *out_count = count;
    if (out_age_ms != nullptr)
    {
        *out_age_ms = scan_cache_valid_ ? (now_ms - scan_cache_time_ms_) : UINT32_MAX;
    }
    if (out_scanning != nullptr)
    {
        *out_scanning = isScanRunning(now_ms);
    }
    portEXIT_CRITICAL(&scan_lock_);
}

bool WifiScanCache::findAccessPoint(const char *ssid, const AvoidedAccessPoints &avoided,
                                    ScannedNetwork *out, uint32_t *out_age_ms,
                                    bool *out_scanning) const
{
    if ((ssid == nullptr) || (out == nullptr) || (out_age_ms == nullptr) ||
        (out_scanning == nullptr))
    {
        return false;
    }

    const uint32_t now_ms = nowMs();
    portENTER_CRITICAL(&scan_lock_);
    // onScanDone() fills the records without the lock while scan_in_progress_ is set.
    const bool found = scan_cache_valid_ && !scan_in_progress_ &&
                       strongestAccessPoint(s_scan_records, scan_record_count_, ssid, avoided, out);
    *out_age_ms = scan_cache_valid_ ? (now_ms - scan_cache_time_ms_) : UINT32_MAX;
    *out_scanning = isScanRunning(now_ms);
    portEXIT_CRITICAL(&scan_lock_);
    return found;
}

void WifiScanCache::abortNetworkScan()
{
    bool running = false;
    portENTER_CRITICAL(&scan_lock_);
    running = scan_in_progress_;
    portEXIT_CRITICAL(&scan_lock_);
    if (running)
    {
        // Mark it over first, so a SCAN_DONE that still arrives is discarded
        // rather than replacing the cache with a partial list.
        portENTER_CRITICAL(&scan_lock_);
        scan_in_progress_ = false;
        portEXIT_CRITICAL(&scan_lock_);
        (void)esp_wifi_scan_stop();
        (void)esp_wifi_clear_ap_list();
    }
}

} // namespace PMWifi
