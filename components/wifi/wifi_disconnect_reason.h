// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_disconnect_reason.h
 * @brief Wi-Fi disconnect reasons: log names and what each means for recovery
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_wifi_types.h"
#include "wifi_recovery_policy.h"

namespace PMWifi
{

/// Short name for logs and the API ("NO_AP_FOUND", ... "OTHER").
const char *wifiReasonToString(wifi_err_reason_t reason);

/// Not found, beacon lost or timed out: the network may come back on its own.
bool isTransientDisconnectReason(wifi_err_reason_t reason);

/// No AP with a security mode this station accepts.
bool isSecurityPolicyMismatchReason(wifi_err_reason_t reason);

/// The network is there but will not let this station in (wrong password included).
bool isAuthCredentialFailureReason(wifi_err_reason_t reason);

/// What a disconnect reason means for recovery (wifi_recovery_policy.h).
DisconnectKind classifyDisconnect(wifi_err_reason_t reason);

} // namespace PMWifi
