// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file mdns_announcer.h
 * @brief The mDNS responder (STA only) and the Wi-Fi power-save arbiter
 *
 * Started on the first STA address (never in provisioning mode): <hostname>.local with an
 * _http._tcp service whose TXT records are board, version and mac (the STA MAC suffix of the
 * <prefix>-XXXXXX setup name). When another host owns the name mDNS renames this device
 * ("<name>-2"); the announced name follows. mDNS wants Wi-Fi power save off (modem sleep
 * drops most multicast), while Wi-Fi/BLE coexistence needs modem sleep as long as the setup
 * BLE controller runs: applyPowerSave() arbitrates, and is the only place that sets it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "wifi_limits.h"
#include <cstddef>

namespace PMWifi
{

/// mDNS hostname buffer: configured hostname plus room for a conflict suffix ("-2" .. "-99")
static constexpr size_t kMaxAnnouncedHostnameLength = kMaxHostnameLength + 3U;

/**
 * @brief The mDNS responder and the Wi-Fi power save it shares with setup BLE (one per WiFiManager)
 */
class MdnsAnnouncer
{
  public:
    /// Called on the mDNS task with the name mDNS now announces after a conflict rename.
    using RenameCallback = void (*)(const char *hostname, void *ctx);

    /**
     * @brief Start announcing @p hostname (first STA address; nothing when already running,
     *        the hostname is empty or the board has mDNS off)
     */
    void start(const char *hostname, RenameCallback on_rename, void *ctx);

    /// Stop the responder (before the STA netif is destroyed: mDNS holds a pointer to it).
    void stop();

    /// Re-announce under a new configured hostname; an empty one keeps the previous name.
    void updateHostname(const char *hostname);

    /**
     * @brief The hostname mDNS is announcing (differs after a conflict rename)
     * @return ESP_OK; ESP_ERR_INVALID_STATE when mDNS is not running; ESP_ERR_INVALID_ARG
     */
    esp_err_t getAnnouncedHostname(char *buf, size_t buf_len) const;

    /// Record the name mDNS renamed this device to (from the rename callback).
    void setAnnouncedHostname(const char *hostname);

    /// The setup BLE radio is up (true before the controller starts, false once it is gone).
    void setSetupBleRadioActive(bool active);

  private:
    void applyPowerSave();

    // mDNS responder (STA only; started on first GOT_IP)
    bool mdns_started_ = false;
    char mdns_hostname_[kMaxAnnouncedHostnameLength] = {};
    mutable portMUX_TYPE mdns_lock_ = portMUX_INITIALIZER_UNLOCKED;

    // Wi-Fi power save (modem sleep while setup BLE runs, off for mDNS otherwise)
    mutable portMUX_TYPE power_save_lock_ = portMUX_INITIALIZER_UNLOCKED;
    bool setup_ble_radio_active_ = false;          ///< Guarded by power_save_lock_
    bool mdns_wants_power_save_off_ = false;       ///< Guarded by power_save_lock_
    wifi_ps_type_t applied_power_save_ = WIFI_PS_MIN_MODEM; ///< ESP-IDF default
};

} // namespace PMWifi
