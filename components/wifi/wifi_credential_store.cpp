// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_credential_store.cpp
 * @brief Saved Wi-Fi credentials with a verified flag and a fallback set
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_credential_store.h"

#include <cstring>

#include "core/generated/board_config.h"
#include "core/input_validation.h"
#include "helpers/format/bounded_copy.h"
#include "esp_log.h"
#include "wifi_limits.h"
#include "wifi/wifi_nvs_keys.h"

static const char *const TAG = "WiFiCreds";

static const char *const kKeyUnverified = "wifi_unverif";
static const char *const kKeyPrevSsid = "wifi_prev_ssid";
static const char *const kKeyPrevPass = "wifi_prev_pass";

namespace PMWifi
{

namespace
{

/// Read a string key without writing a default; empty when missing or invalid.
void readKey(PMCore::ConfigManager &config, const char *key, char *out, size_t out_len)
{
    size_t length = out_len;
    if (config.getString(key, out, &length, nullptr, false) != ESP_OK)
    {
        out[0] = '\0';
    }
    out[out_len - 1U] = '\0';
}

esp_err_t eraseIfPresent(PMCore::ConfigManager &config, const char *key)
{
    const esp_err_t err = config.erase(key);
    return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_OK : err;
}

bool isUnverified(PMCore::ConfigManager &config)
{
    uint8_t flag = 0U;
    if (config.getUint8(kKeyUnverified, &flag, 0U, false) != ESP_OK)
    {
        flag = 0U;
    }
    return flag != 0U;
}

} // namespace

CurrentCredentials loadCurrentCredentials(PMCore::ConfigManager &config, char *ssid,
                                          size_t ssid_len, char *password, size_t password_len)
{
    CurrentCredentials result = {};
    if ((ssid == nullptr) || (ssid_len == 0U))
    {
        return result;
    }

    const BoardConfig::WiFiConfig *board_wifi = BoardConfig::getWiFiConfig();
    const char *default_ssid = "";
    const char *default_password = "";
    if (board_wifi != nullptr)
    {
        default_ssid = (board_wifi->ssid != nullptr) ? board_wifi->ssid : "";
        default_password = (board_wifi->password != nullptr) ? board_wifi->password : "";
    }

    const bool want_password = (password != nullptr) && (password_len != 0U);
    readKey(config, NVS_KEY_WIFI_SSID, ssid, ssid_len);
    if (PMCore::isValidWiFiSsid(ssid, false))
    {
        // The saved set, as a pair.
        if (want_password)
        {
            readKey(config, NVS_KEY_WIFI_PASS, password, password_len);
        }
    }
    else if (PMCore::isValidWiFiSsid(default_ssid, false))
    {
        // Nothing usable saved: the board default, as a pair.
        PMHelpers::copyBounded(ssid, ssid_len, default_ssid);
        if (want_password)
        {
            PMHelpers::copyBounded(password, password_len, default_password);
        }
    }
    else
    {
        ssid[0] = '\0';
        if (want_password)
        {
            password[0] = '\0';
        }
        return result;
    }

    result.has_ssid = true;
    result.password_valid = true;
    if (want_password && !PMCore::isValidWiFiPassword(password, true))
    {
        password[0] = '\0';
        result.password_valid = false;
    }
    result.board_default = (std::strcmp(ssid, default_ssid) == 0);
    return result;
}

StoredCredentialState loadStoredCredentialState(PMCore::ConfigManager &config)
{
    StoredCredentialState state = {};
    state.verified = !isUnverified(config);
    char prev_ssid[kMaxSsidLength] = {};
    readKey(config, kKeyPrevSsid, prev_ssid, sizeof(prev_ssid));
    state.has_previous = !state.verified && PMCore::isValidWiFiSsid(prev_ssid, false);
    return state;
}

esp_err_t stageUnverifiedCredentials(PMCore::ConfigManager &config, const char *ssid,
                                     const char *password, StoredCredentialState *out_state)
{
    char current_ssid[kMaxSsidLength] = {};
    char current_pass[kMaxPasswordLength] = {};
    (void)loadCurrentCredentials(config, current_ssid, sizeof(current_ssid), current_pass,
                                 sizeof(current_pass));

    const char *new_ssid = (ssid != nullptr) ? ssid : current_ssid;
    const char *new_pass = (password != nullptr) ? password : current_pass;
    const bool unchanged =
        (std::strcmp(new_ssid, current_ssid) == 0) && (std::strcmp(new_pass, current_pass) == 0);

    esp_err_t err = ESP_OK;
    if (!unchanged)
    {
        if (!isUnverified(config) && (current_ssid[0] != '\0'))
        {
            // The set being replaced works: keep it to come back to.
            err = config.setString(kKeyPrevSsid, current_ssid);
            if (err == ESP_OK)
            {
                err = config.setString(kKeyPrevPass, current_pass);
            }
        }
        if (err == ESP_OK)
        {
            err = config.setString(NVS_KEY_WIFI_SSID, new_ssid);
        }
        if (err == ESP_OK)
        {
            err = config.setString(NVS_KEY_WIFI_PASS, new_pass);
        }
        if (err == ESP_OK)
        {
            err = config.setUint8(kKeyUnverified, 1U);
        }
        if (err == ESP_OK)
        {
            err = config.commit();
        }
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Saving new Wi-Fi credentials failed: %s", esp_err_to_name(err));
        }
        else
        {
            ESP_LOGI(TAG, "Saved Wi-Fi credentials for %s (not yet verified)", new_ssid);
        }
    }

    if (out_state != nullptr)
    {
        *out_state = loadStoredCredentialState(config);
    }
    return err;
}

esp_err_t saveVerifiedCredentials(PMCore::ConfigManager &config, const char *ssid,
                                  const char *password)
{
    if (ssid == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = config.setString(NVS_KEY_WIFI_SSID, ssid);
    if (err == ESP_OK)
    {
        err = config.setString(NVS_KEY_WIFI_PASS, (password != nullptr) ? password : "");
    }
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, kKeyUnverified);
    }
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, kKeyPrevSsid);
    }
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, kKeyPrevPass);
    }
    if (err == ESP_OK)
    {
        err = config.commit();
    }
    return err;
}

esp_err_t markStoredCredentialsVerified(PMCore::ConfigManager &config)
{
    esp_err_t err = eraseIfPresent(config, kKeyUnverified);
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, kKeyPrevSsid);
    }
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, kKeyPrevPass);
    }
    if (err == ESP_OK)
    {
        err = config.commit();
    }
    return err;
}

esp_err_t restorePreviousCredentials(PMCore::ConfigManager &config, char *out_ssid,
                                     size_t ssid_len, char *out_password, size_t password_len)
{
    if ((out_ssid == nullptr) || (out_password == nullptr) || (ssid_len == 0U) ||
        (password_len == 0U))
    {
        return ESP_ERR_INVALID_ARG;
    }

    char prev_ssid[kMaxSsidLength] = {};
    char prev_pass[kMaxPasswordLength] = {};
    readKey(config, kKeyPrevSsid, prev_ssid, sizeof(prev_ssid));
    readKey(config, kKeyPrevPass, prev_pass, sizeof(prev_pass));
    if (!PMCore::isValidWiFiSsid(prev_ssid, false))
    {
        return ESP_ERR_NOT_FOUND;
    }

    const esp_err_t err = saveVerifiedCredentials(config, prev_ssid, prev_pass);
    if (err == ESP_OK)
    {
        PMHelpers::copyBounded(out_ssid, ssid_len, prev_ssid);
        PMHelpers::copyBounded(out_password, password_len, prev_pass);
    }
    return err;
}

esp_err_t clearStoredCredentials(PMCore::ConfigManager &config)
{
    esp_err_t err = eraseIfPresent(config, NVS_KEY_WIFI_SSID);
    if (err == ESP_OK)
    {
        err = eraseIfPresent(config, NVS_KEY_WIFI_PASS);
    }
    if (err == ESP_OK)
    {
        err = markStoredCredentialsVerified(config); // commits
    }
    return err;
}

} // namespace PMWifi
