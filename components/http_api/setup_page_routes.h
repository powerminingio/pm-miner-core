// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_page_routes.h
 * @brief Which web paths the dashboard app answers, and which send a setup-hotspot visitor
 *        to the setup page
 *
 * The setup hotspot has no captive portal (no DNS server, no OS probe answers). A phone reaches the
 * setup page through the screen's QR code or by typing the address; these rules only tidy the entry
 * points.
 *
 * Pure logic, no ESP-IDF: host-tested in test/test_setup_page_routes.cpp.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "wifi/setup_hotspot_address.h"
#include <cstddef>

namespace PMWebUI
{

/// The setup page, absolute (http://192.168.4.1/config).
static constexpr const char *SETUP_PAGE_URL = PMWifi::kSetupSettingsUrl;

/**
 * @brief Copy the path part of @p uri, before any '?'
 *
 * @p out gets "" when @p uri is nullptr or its path does not fit (@p out_size includes the
 * terminator); nothing is written when @p out is nullptr or @p out_size is 0.
 */
void copyUriPath(const char *uri, char *out, size_t out_size);

/**
 * @brief True for the entry points that, while the setup hotspot is up, redirect to the
 *        setup page: the root and the old /settings path (query string ignored)
 */
bool redirectsToSetupPage(const char *uri);

/**
 * @brief True for a path the dashboard app answers: outside /api/, no file extension
 *
 * The catch-all serves the app's index for these (every page: /, /config, /pool,
 * /settings/wifi, ...). Only the path counts: a query string may hold dots.
 */
bool isSpaPath(const char *uri);

} // namespace PMWebUI
