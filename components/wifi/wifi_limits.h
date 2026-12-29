// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_limits.h
 * @brief Wi-Fi credential and hostname buffer sizes, free of ESP-IDF Wi-Fi headers
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>

namespace PMWifi
{

/// Maximum SSID length (IEEE 802.11 = 32 bytes)
static constexpr size_t kMaxSsidLength = 33;

/// Maximum password length (WPA2 = 63 chars + NUL)
static constexpr size_t kMaxPasswordLength = 64;

/// Maximum hostname length
static constexpr size_t kMaxHostnameLength = 32;

} // namespace PMWifi
