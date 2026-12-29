// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_disconnect_reason.cpp
 * @brief Wi-Fi disconnect reasons: log names and what each means for recovery
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_disconnect_reason.h"

namespace PMWifi
{

const char *wifiReasonToString(wifi_err_reason_t reason)
{
    switch (reason)
    {
    case WIFI_REASON_UNSPECIFIED:
        return "NONE";
    case WIFI_REASON_AUTH_EXPIRE:
        return "AUTH_EXPIRE";
    case WIFI_REASON_CONNECTION_FAIL:
        return "CONNECTION_FAIL";
    case WIFI_REASON_TIMEOUT:
        return "TIMEOUT";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "BEACON_TIMEOUT";
    case WIFI_REASON_NO_AP_FOUND:
        return "NO_AP_FOUND";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "NO_AP_FOUND_W_COMPATIBLE_SECURITY";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "NO_AP_FOUND_IN_RSSI_THRESHOLD";
    case WIFI_REASON_ROAMING:
        return "ROAMING";
    case WIFI_REASON_BSS_TRANSITION_DISASSOC:
        return "BSS_TRANSITION_DISASSOC";
    case WIFI_REASON_ASSOC_LEAVE:
        return "ASSOC_LEAVE";
    case WIFI_REASON_AUTH_LEAVE:
        return "AUTH_LEAVE";
    case WIFI_REASON_AUTH_FAIL:
        return "AUTH_FAIL";
    case WIFI_REASON_ASSOC_FAIL:
        return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        return "4WAY_HANDSHAKE_TIMEOUT";
    default:
        return "OTHER";
    }
}

bool isTransientDisconnectReason(wifi_err_reason_t reason)
{
    return (reason == WIFI_REASON_BEACON_TIMEOUT) || (reason == WIFI_REASON_NO_AP_FOUND) ||
           (reason == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD) || (reason == WIFI_REASON_TIMEOUT);
}

bool isSecurityPolicyMismatchReason(wifi_err_reason_t reason)
{
    return (reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY) ||
           (reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD);
}

/**
 * @brief The network is there but will not let this station in
 *
 * ASSOC_FAIL belongs here: with failure_retry_cnt the driver reports only the last attempt's
 * reason, and after a failed 4-way handshake (wrong password) some access points (RouterOS) refuse
 * the association that follows, so a wrong password reaches us as ASSOC_FAIL.
 */
bool isAuthCredentialFailureReason(wifi_err_reason_t reason)
{
    return (reason == WIFI_REASON_AUTH_FAIL) || (reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT) ||
           (reason == WIFI_REASON_HANDSHAKE_TIMEOUT) || (reason == WIFI_REASON_ASSOC_FAIL);
}

/// What a disconnect reason means for recovery (wifi_recovery_policy.h).
DisconnectKind classifyDisconnect(wifi_err_reason_t reason)
{
    // 12: the supplicant leaves for the access point a BSS transition request named (802.11v).
    if ((reason == WIFI_REASON_ROAMING) || (reason == WIFI_REASON_BSS_TRANSITION_DISASSOC))
    {
        return DisconnectKind::ROAMING;
    }
    if (isSecurityPolicyMismatchReason(reason))
    {
        return DisconnectKind::SECURITY_MISMATCH;
    }
    if (isAuthCredentialFailureReason(reason))
    {
        return DisconnectKind::AUTH_REFUSED;
    }
    if (isTransientDisconnectReason(reason))
    {
        return DisconnectKind::NETWORK_MISSING;
    }
    if (reason == WIFI_REASON_ASSOC_LEAVE)
    {
        return DisconnectKind::LOCAL_LEAVE;
    }
    return DisconnectKind::OTHER;
}

} // namespace PMWifi
