// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_credential_store.h
 * @brief Saved Wi-Fi credentials: verified or not, and the previous set
 *
 * Credentials saved through the web settings or BLE are "unverified" until the
 * station gets an address with them. While they are, the set they replaced
 * (when that one had worked) is kept, so the recovery policy can go back to it
 * after a typo instead of retrying a network that never existed.
 *
 * NVS keys (namespace pm_miner):
 * - `wifi_unverif` (u8): 1 while the saved credentials have never worked.
 *   Absent means verified, so units updated from older firmware keep the
 *   "retry forever" rule for the network they already use.
 * - `wifi_prev_ssid`, `wifi_prev_pass`: the last verified set, present only
 *   while the saved set is unverified.
 *
 * This file is the only reader and writer of the saved credentials
 * (`wifi_ssid`, `wifi_pass`) as well. Every function here touches NVS: call
 * from a task with an internal stack.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>

#include "core/config_manager.h"
#include "esp_err.h"

namespace PMWifi
{

/**
 * @brief What is stored right now
 */
struct StoredCredentialState
{
    bool verified;     ///< The saved set has connected before (or predates this scheme)
    bool has_previous; ///< A verified set to fall back to is stored
};

/**
 * @brief How loadCurrentCredentials() resolved the set
 */
struct CurrentCredentials
{
    bool has_ssid;       ///< A valid SSID was found (saved or board default)
    bool password_valid; ///< The password validated; when false it is empty
    bool board_default;  ///< The SSID is the board default's
};

/**
 * @brief The set the station uses now
 *
 * The saved pair when its SSID validates, else the board default pair when
 * that SSID validates, else nothing (both empty). A password that does not
 * validate is returned empty.
 *
 * @param password May be nullptr when only the SSID is wanted
 */
CurrentCredentials loadCurrentCredentials(PMCore::ConfigManager &config, char *ssid,
                                          size_t ssid_len, char *password, size_t password_len);

/// Read the verified flag and whether a previous set exists.
StoredCredentialState loadStoredCredentialState(PMCore::ConfigManager &config);

/**
 * @brief Save new credentials as unverified, keeping the set they replace
 *
 * The current set becomes the previous one only when it is verified (an
 * unverified set never overwrites a working fallback). Saving the same SSID
 * and password again changes nothing.
 *
 * @param ssid New SSID, or nullptr to keep the saved one
 * @param password New password, or nullptr to keep the saved one
 * @param out_state The resulting state (optional)
 */
esp_err_t stageUnverifiedCredentials(PMCore::ConfigManager &config, const char *ssid,
                                     const char *password, StoredCredentialState *out_state);

/// Save credentials that have just worked (setup portal test): verified, no previous set.
esp_err_t saveVerifiedCredentials(PMCore::ConfigManager &config, const char *ssid,
                                  const char *password);

/// The saved set has just worked: mark it verified and drop the previous set.
esp_err_t markStoredCredentialsVerified(PMCore::ConfigManager &config);

/**
 * @brief Put the previous, verified set back as the saved one
 *
 * @param out_ssid / out_password receive the restored set
 * @return ESP_ERR_NOT_FOUND when there is no previous set
 */
esp_err_t restorePreviousCredentials(PMCore::ConfigManager &config, char *out_ssid,
                                     size_t ssid_len, char *out_password, size_t password_len);

/// Forget the saved set, the verified flag and the previous set (forget network).
esp_err_t clearStoredCredentials(PMCore::ConfigManager &config);

} // namespace PMWifi
