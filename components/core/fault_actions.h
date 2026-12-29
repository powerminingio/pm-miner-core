// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_actions.h
 * @brief Remedies the user can trigger for a fault (restart mining, retry pool, ...)
 *
 * The subsystem that owns a remedy registers its handler at startup; the web
 * API and the display run it by FaultAction. An action is only offered to the
 * user while a handler is registered, so no button is shown that does nothing.
 *
 * Handlers must not block for long: the caller is the httpd task or the UI
 * task. Anything slow (a reboot sequence, a reconnect) should defer itself.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "fault_codes.h"

namespace PMCore
{

using FaultActionHandler = esp_err_t (*)(void *ctx);

/// Register or replace the handler for @p action. NONE and the web-only actions
/// (OPEN_WIFI_SETTINGS, OPEN_POOL_SETTINGS) are refused.
bool registerFaultActionHandler(FaultAction action, FaultActionHandler handler, void *ctx);

bool isFaultActionAvailable(FaultAction action);

/// Web-only navigation actions have no device-side handler.
bool isFaultActionWebOnly(FaultAction action);

/**
 * @brief Run the handler for @p action
 *
 * @return the handler's result, or ESP_ERR_NOT_SUPPORTED when none is registered
 */
esp_err_t runFaultAction(FaultAction action);

} // namespace PMCore
