// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file mdns_announcer.cpp
 * @brief The mDNS responder (STA only) and the Wi-Fi power-save arbiter
 *
 * Moved out of wifi_manager.cpp as is; the log tag stays the Wi-Fi manager's.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mdns_announcer.h"
#include "wifi_manager.h"
#include "core/generated/board_config.h"
#include "helpers/format/bounded_copy.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "mdns.h"
#include <cstring>

static const char *const TAG = "WiFiManager";

namespace PMWifi
{

void MdnsAnnouncer::setSetupBleRadioActive(bool active)
{
    portENTER_CRITICAL(&power_save_lock_);
    setup_ble_radio_active_ = active;
    portEXIT_CRITICAL(&power_save_lock_);
    applyPowerSave();
}

void MdnsAnnouncer::applyPowerSave()
{
    // Modem sleep while the setup BLE controller runs (coexistence needs it);
    // otherwise off once mDNS runs. Re-read after each esp_wifi_set_ps() so a
    // flag that changed meanwhile on another task is applied, not overwritten.
    for (uint8_t attempt = 0U; attempt < 3U; attempt++)
    {
        portENTER_CRITICAL(&power_save_lock_);
        const bool ble_active = setup_ble_radio_active_;
        const wifi_ps_type_t wanted = (!ble_active && mdns_wants_power_save_off_)
                                          ? WIFI_PS_NONE
                                          : WIFI_PS_MIN_MODEM;
        const bool changed = (wanted != applied_power_save_);
        portEXIT_CRITICAL(&power_save_lock_);

        if (!changed)
        {
            return;
        }

        const esp_err_t err = esp_wifi_set_ps(wanted);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Wi-Fi power save not changed: %s", esp_err_to_name(err));
            return;
        }

        portENTER_CRITICAL(&power_save_lock_);
        applied_power_save_ = wanted;
        portEXIT_CRITICAL(&power_save_lock_);
        ESP_LOGI(TAG, "Wi-Fi power save: %s (setup BLE %s)",
                 (wanted == WIFI_PS_NONE) ? "NONE" : "MIN_MODEM", ble_active ? "on" : "off");
    }
}

void MdnsAnnouncer::updateHostname(const char *hostname)
{
    // Re-announce under the new name; an empty hostname keeps the previous one
    if (mdns_started_ && (hostname[0] != '\0'))
    {
        const esp_err_t err = mdns_hostname_set(hostname);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "mDNS hostname update failed: %s", esp_err_to_name(err));
        }
    }
}

esp_err_t MdnsAnnouncer::getAnnouncedHostname(char *buf, size_t buf_len) const
{
    if ((buf == nullptr) || (buf_len == 0U))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!mdns_started_)
    {
        buf[0] = '\0';
        return ESP_ERR_INVALID_STATE;
    }

    portENTER_CRITICAL(&mdns_lock_);
    PMHelpers::copyBounded(buf, buf_len, mdns_hostname_);
    portEXIT_CRITICAL(&mdns_lock_);
    return ESP_OK;
}

void MdnsAnnouncer::start(const char *hostname, RenameCallback on_rename, void *ctx)
{
    if (mdns_started_ || (hostname[0] == '\0'))
    {
        return;
    }

    const BoardConfig::WiFiConfig *wifi_cfg = BoardConfig::getWiFiConfig();
    if ((wifi_cfg == nullptr) || !wifi_cfg->mdns)
    {
        return;
    }

    // Runs on the first STA GOT_IP: mdns_init() enables the STA interface itself
    // when it already holds an address, and follows later link changes through
    // its own event handlers. The SoftAP interface is excluded in sdkconfig.
    esp_err_t err = mdns_init();
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "mDNS init failed: %s", esp_err_to_name(err));
        return;
    }

    err = mdns_hostname_set(hostname);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "mDNS hostname set failed: %s", esp_err_to_name(err));
        mdns_free();
        return;
    }

    portENTER_CRITICAL(&mdns_lock_);
    PMHelpers::copyBounded(mdns_hostname_, sizeof(mdns_hostname_), hostname);
    portEXIT_CRITICAL(&mdns_lock_);

    // Another host already answering for this name makes mDNS rename us
    // ("<name>-2"); track it so the gateway reports the name that resolves.
    err = mdns_register_hostname_changed_callback(on_rename, ctx);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "mDNS rename callback not registered: %s", esp_err_to_name(err));
    }

    const BoardConfig::WebConfig *web_cfg = BoardConfig::getWebConfig();
    if (web_cfg != nullptr)
    {
        const BoardConfig::BoardInfo *board = BoardConfig::getBoardInfo();
        const char *board_id = "";
        bool shown_as_another_board = false;
        if (board != nullptr)
        {
            // A board shown as another (public_name) announces that name; the others keep
            // their OTA token, else their name.
            shown_as_another_board =
                (board->public_name != nullptr) && (board->public_name[0] != '\0');
            if (shown_as_another_board)
            {
                board_id = board->public_name;
            }
            else
            {
                board_id = ((board->ota_id != nullptr) && (board->ota_id[0] != '\0'))
                               ? board->ota_id
                               : board->name;
            }
        }

        const esp_app_desc_t *app_desc = esp_app_get_description();
        const char *version = (app_desc != nullptr) ? app_desc->version : "";
        // "<ota_id>@<describe>": a board shown as another announces the describe part only,
        // as the pool's user agent does (stratum_client.cpp formatUserAgent).
        const char *const at = shown_as_another_board ? std::strchr(version, '@') : nullptr;
        if (at != nullptr)
        {
            version = at + 1;
        }

        // Same STA MAC bytes as the <prefix>-XXXXXX SoftAP/BLE name, so units
        // sharing a hostname can still be told apart in a service browser.
        char mac_suffix[kMacSuffixLength] = {};
        (void)formatStaMacSuffix(mac_suffix, sizeof(mac_suffix));

        mdns_txt_item_t txt[] = {
            {"board", board_id},
            {"version", version},
            {"mac", mac_suffix},
        };

        // NULL instance: the service is announced under the hostname and
        // follows it through a conflict rename.
        err = mdns_service_add(nullptr, "_http", "_tcp", web_cfg->port, txt,
                               sizeof(txt) / sizeof(txt[0]));
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "mDNS _http._tcp service add failed: %s", esp_err_to_name(err));
        }
    }

    // Under the default WIFI_PS_MIN_MODEM the station misses most multicast frames, so <name>.local
    // lookups fail most of the time, while unicast queries are answered. ESP-Miner and NerdQAxe+
    // also run with power save off. Coexistence needs modem sleep while the setup BLE controller
    // runs, so applyPowerSave() waits for setSetupBleRadioActive(false) when it is up.
    portENTER_CRITICAL(&power_save_lock_);
    mdns_wants_power_save_off_ = true;
    portEXIT_CRITICAL(&power_save_lock_);
    applyPowerSave();

    mdns_started_ = true;
    ESP_LOGI(TAG, "mDNS announcing %s.local", hostname);
}

void MdnsAnnouncer::stop()
{
    if (!mdns_started_)
    {
        return;
    }

    mdns_started_ = false;
    mdns_free();
    portENTER_CRITICAL(&mdns_lock_);
    mdns_hostname_[0] = '\0';
    portEXIT_CRITICAL(&mdns_lock_);
}

void MdnsAnnouncer::setAnnouncedHostname(const char *hostname)
{
    portENTER_CRITICAL(&mdns_lock_);
    PMHelpers::copyBounded(mdns_hostname_, sizeof(mdns_hostname_), hostname);
    portEXIT_CRITICAL(&mdns_lock_);
}

} // namespace PMWifi
