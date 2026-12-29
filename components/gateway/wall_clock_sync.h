// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wall_clock_sync.h
 * @brief SNTP wall-clock sync for Wi-Fi boards
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"

namespace PMGateway
{

esp_err_t wallClockSyncInit();
esp_err_t wallClockSyncShutdown();

} // namespace PMGateway
