// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sta_dns_fallback.h
 * @brief Public DNS servers for the station interface when DHCP hands out none, or only one
 *
 * The STA netif always has 8.8.8.8 as its fallback DNS server. After every address the
 * DHCP servers are checked: none gives 1.1.1.1 (main) and 8.8.8.8 (backup); a main one
 * without a backup gets 1.1.1.1 as the backup.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "esp_netif.h"

namespace PMWifi
{

/**
 * @brief Set 8.8.8.8 as the STA netif's fallback DNS server (once, at initialisation)
 * @return The esp_netif_set_dns_info() result (logged when it fails)
 */
esp_err_t configureStaPersistentFallbackDns(esp_netif_t *netif);

/**
 * @brief Fill in the DNS servers DHCP left out (on every STA address)
 *
 * No main server: 1.1.1.1 and 8.8.8.8 as main and backup. A main server but no backup:
 * 1.1.1.1 as the backup. A null netif does nothing.
 */
void applyStaDnsFallbacks(esp_netif_t *netif);

} // namespace PMWifi
