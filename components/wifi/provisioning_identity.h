// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file provisioning_identity.h
 * @brief The setup hotspot's name and QR text, free of ESP-IDF (host-tested)
 *
 * The name is "<prefix>-XXXXXX": the board's wifi.ap_ssid_prefix (PMMiner when the board
 * has none) and the last three STA MAC bytes in upper-case hex, e.g. "Bitcube-A1B2C3". It is
 * an external contract (AGENTS.md "Setup SSID"): the SoftAP SSID, the BLE setup name and the
 * setup QR all use it. The QR joins the open hotspot until a phone is on it, then opens the
 * settings page. WiFiManager reads the MAC and the board, and keeps the buffers.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMWifi
{

/// Maximum provisioning AP SSID length
static constexpr size_t kProvisioningSsidLength = 33;

/// Maximum provisioning AP password length
static constexpr size_t kProvisioningPasswordLength = 64;

/// Maximum provisioning QR payload length
static constexpr size_t kProvisioningQrPayloadLength = 192;

/// Maximum provisioning settings URL length
static constexpr size_t kProvisioningUrlLength = 64;

/// "XXXXXX" plus the terminator.
static constexpr size_t kMacSuffixLength = 7U;

/// The name's prefix on a board that declares no wifi.ap_ssid_prefix.
static constexpr const char *kDefaultProvisioningPrefix = "PMMiner";

/**
 * @brief The last three bytes of a 6-byte MAC as "XXXXXX" (upper-case hex)
 *
 * @param mac     The six MAC bytes
 * @param out     Output, kMacSuffixLength bytes for the whole suffix
 * @param out_len Size of @p out
 */
void formatMacSuffix(const uint8_t *mac, char *out, size_t out_len);

/**
 * @brief "<prefix>-<mac_suffix>", with kDefaultProvisioningPrefix for a missing or empty prefix
 *
 * @param buf     Output, kProvisioningSsidLength bytes for the whole name (truncated to fit)
 * @param buf_len Size of @p buf
 */
void composeProvisioningName(const char *prefix, const char *mac_suffix, char *buf,
                             size_t buf_len);

/**
 * @brief Escape a field of a "WIFI:" QR payload: \ ; , : and " get a backslash
 *
 * Cut to the buffer and always terminated; a missing input gives "".
 */
void escapeQrToken(const char *input, char *output, size_t output_len);

/**
 * @brief The QR that joins the open setup hotspot: "WIFI:T:nopass;S:<escaped ssid>;;"
 *
 * Bounded appends: a payload that does not fit is cut, and always terminated.
 */
void buildWifiQrPayload(const char *ssid, char *payload, size_t payload_size);

/**
 * @brief What the setup QR shows: the settings URL once a phone is on the hotspot,
 *        otherwise the Wi-Fi join payload
 */
const char *provisioningQrText(uint8_t client_count, const char *wifi_qr_payload);

} // namespace PMWifi
