// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_scan_list.cpp
 * @brief Scan result list: one entry per SSID, strongest first
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_scan_list.h"

#include <cstring>

namespace PMWifi
{

namespace
{

void copyScanSsid(const uint8_t *src, char *dst, size_t dst_len)
{
    if (src == nullptr || dst == nullptr || dst_len == 0U)
    {
        return;
    }

    size_t i = 0U;
    while (i < (dst_len - 1U) && i < 32U && src[i] != 0U)
    {
        dst[i] = static_cast<char>(src[i]);
        i++;
    }
    dst[i] = '\0';
}

} // namespace

bool findScannedNetwork(const ScannedNetwork *networks, size_t count, const char *ssid,
                        size_t *out_index)
{
    if (networks == nullptr || ssid == nullptr || out_index == nullptr)
    {
        return false;
    }

    for (size_t i = 0U; i < count; i++)
    {
        if (std::strcmp(networks[i].ssid, ssid) == 0)
        {
            *out_index = i;
            return true;
        }
    }

    return false;
}

void clearScannedNetworks(ScannedNetwork *networks, size_t count)
{
    if (networks == nullptr)
    {
        return;
    }

    for (size_t i = 0U; i < count; i++)
    {
        networks[i] = {};
    }
}

void upsertScannedNetwork(ScannedNetwork *networks, size_t max_networks, size_t *count,
                          const wifi_ap_record_t &record)
{
    if (networks == nullptr || count == nullptr || record.ssid[0] == 0U)
    {
        return;
    }

    ScannedNetwork candidate = {};
    copyScanSsid(record.ssid, candidate.ssid, sizeof(candidate.ssid));
    if (candidate.ssid[0] == '\0')
    {
        return;
    }
    candidate.rssi = record.rssi;
    candidate.auth_mode = record.authmode;
    candidate.channel = record.primary;
    (void)std::memcpy(candidate.bssid, record.bssid, sizeof(candidate.bssid));

    size_t existing_index = 0U;
    if (findScannedNetwork(networks, *count, candidate.ssid, &existing_index))
    {
        if (candidate.rssi > networks[existing_index].rssi)
        {
            networks[existing_index] = candidate;
        }
        return;
    }

    if (*count < max_networks)
    {
        networks[*count] = candidate;
        (*count)++;
    }
}

void sortScannedNetworksBySignal(ScannedNetwork *networks, size_t count)
{
    if (networks == nullptr)
    {
        return;
    }

    for (size_t i = 0U; i < count; i++)
    {
        size_t best_index = i;
        for (size_t j = i + 1U; j < count; j++)
        {
            if (networks[j].rssi > networks[best_index].rssi)
            {
                best_index = j;
            }
        }

        if (best_index != i)
        {
            const ScannedNetwork temp = networks[i];
            networks[i] = networks[best_index];
            networks[best_index] = temp;
        }
    }
}

} // namespace PMWifi
