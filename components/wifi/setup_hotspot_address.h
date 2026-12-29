// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_hotspot_address.h
 * @brief The setup hotspot's address and settings URL (one source for every component)
 *
 * The SoftAP serves on 192.168.4.1 and the settings page is http://192.168.4.1/config (an external
 * contract: apps and printed instructions use it). The web server's redirects, the setup screen and
 * the Wi-Fi manager's QR use the strings; test_setup_page_routes checks that they agree.
 *
 * There is no captive portal: the hotspot runs no DNS server, and a phone opens the page from the
 * screen's QR code or the typed address.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMWifi
{

/// The hotspot's IPv4 address, in network order.
static constexpr uint8_t kSetupApIp[4] = {192U, 168U, 4U, 1U};

/// kSetupApIp as text; every setup link uses the address, never a name.
static constexpr const char *kSetupApHost = "192.168.4.1";

/// Where a phone on the hotspot opens the settings: absolute, so it needs no DNS.
static constexpr const char *kSetupSettingsUrl = "http://192.168.4.1/config";

} // namespace PMWifi
