// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file provisioning_identity.cpp
 * @brief The setup hotspot's name and QR text, free of ESP-IDF (host-tested)
 *
 * Moved out of wifi_manager.cpp as is.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "provisioning_identity.h"
#include "setup_hotspot_address.h"
#include <cstdio>

namespace PMWifi
{

void formatMacSuffix(const uint8_t *mac, char *out, size_t out_len)
{
    if ((mac == nullptr) || (out == nullptr) || (out_len == 0U))
    {
        return;
    }

    (void)std::snprintf(out, out_len, "%02X%02X%02X", static_cast<unsigned int>(mac[3]),
                        static_cast<unsigned int>(mac[4]), static_cast<unsigned int>(mac[5]));
}

void composeProvisioningName(const char *prefix, const char *mac_suffix, char *buf,
                             size_t buf_len)
{
    if ((buf == nullptr) || (buf_len == 0U))
    {
        return;
    }

    const char *resolved_prefix =
        ((prefix != nullptr) && (prefix[0] != '\0')) ? prefix : kDefaultProvisioningPrefix;
    (void)std::snprintf(buf, buf_len, "%s-%s", resolved_prefix,
                        (mac_suffix != nullptr) ? mac_suffix : "");
}

void escapeQrToken(const char *input, char *output, size_t output_len)
{
    if (output == nullptr || output_len == 0U)
    {
        return;
    }

    if (input == nullptr)
    {
        output[0] = '\0';
        return;
    }

    size_t out = 0U;
    for (size_t in = 0U; input[in] != '\0'; in++)
    {
        const char c = input[in];
        const bool escape = (c == '\\') || (c == ';') || (c == ',') || (c == ':') || (c == '"');

        if (escape)
        {
            if (out + 1U >= output_len)
            {
                break;
            }
            output[out++] = '\\';
        }

        if (out + 1U >= output_len)
        {
            break;
        }
        output[out++] = c;
    }

    output[out] = '\0';
}

void buildWifiQrPayload(const char *ssid, char *payload, size_t payload_size)
{
    if ((payload == nullptr) || (payload_size == 0U))
    {
        return;
    }

    char esc_ssid[kProvisioningSsidLength * 2U] = {};
    escapeQrToken(ssid, esc_ssid, sizeof(esc_ssid));
    // Build QR payload with bounded appends to avoid truncation warnings
    // while keeping a well-formed prefix/suffix when possible.
    size_t out = 0U;
    auto append_text = [&](const char *text)
    {
        if (text == nullptr || out + 1U >= payload_size)
        {
            return;
        }
        for (size_t i = 0U; text[i] != '\0' && out + 1U < payload_size; i++)
        {
            payload[out++] = text[i];
        }
        payload[out] = '\0';
    };

    payload[0] = '\0';
    append_text("WIFI:T:nopass;S:");
    append_text(esc_ssid);
    append_text(";;");
}

const char *provisioningQrText(uint8_t client_count, const char *wifi_qr_payload)
{
    if (client_count > 0U)
    {
        return kSetupSettingsUrl;
    }

    return wifi_qr_payload;
}

} // namespace PMWifi
