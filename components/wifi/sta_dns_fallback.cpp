// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sta_dns_fallback.cpp
 * @brief Public DNS servers for the station interface when DHCP hands out none, or only one
 *
 * Moved out of wifi_manager.cpp as is; the log tag stays the Wi-Fi manager's.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "sta_dns_fallback.h"
#include "esp_log.h"

static const char *const TAG = "WiFiManager";

namespace PMWifi
{

namespace
{
static bool isDnsV4Configured(const esp_netif_dns_info_t *dns_info)
{
    if (dns_info == nullptr)
    {
        return false;
    }

    if (dns_info->ip.type != ESP_IPADDR_TYPE_V4)
    {
        return false;
    }

    return dns_info->ip.u_addr.ip4.addr != 0U;
}

static esp_err_t setStaDnsV4(esp_netif_t *netif, esp_netif_dns_type_t type, uint8_t octet_a,
                             uint8_t octet_b, uint8_t octet_c, uint8_t octet_d)
{
    if (netif == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_netif_dns_info_t dns_info = {};
    dns_info.ip.type = ESP_IPADDR_TYPE_V4;
    dns_info.ip.u_addr.ip4.addr = ESP_IP4TOADDR(octet_a, octet_b, octet_c, octet_d);
    return esp_netif_set_dns_info(netif, type, &dns_info);
}

} // namespace

esp_err_t configureStaPersistentFallbackDns(esp_netif_t *netif)
{
    esp_err_t err = setStaDnsV4(netif, ESP_NETIF_DNS_FALLBACK, 8U, 8U, 8U, 8U);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set fallback DNS server: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Persistent fallback DNS set to 8.8.8.8");
    return ESP_OK;
}

void applyStaDnsFallbacks(esp_netif_t *netif)
{
    if (netif == nullptr)
    {
        return;
    }

    esp_netif_dns_info_t main_dns = {};
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &main_dns) != ESP_OK)
    {
        main_dns = {};
    }

    if (!isDnsV4Configured(&main_dns))
    {
        ESP_LOGW(TAG, "DHCP did not provide DNS, using 1.1.1.1 and 8.8.8.8");
        (void)setStaDnsV4(netif, ESP_NETIF_DNS_MAIN, 1U, 1U, 1U, 1U);
        (void)setStaDnsV4(netif, ESP_NETIF_DNS_BACKUP, 8U, 8U, 8U, 8U);
        return;
    }

    esp_netif_dns_info_t backup_dns = {};
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_BACKUP, &backup_dns) != ESP_OK)
    {
        backup_dns = {};
    }

    if (!isDnsV4Configured(&backup_dns))
    {
        ESP_LOGI(TAG, "DHCP provided primary DNS only, setting backup to 1.1.1.1");
        (void)setStaDnsV4(netif, ESP_NETIF_DNS_BACKUP, 1U, 1U, 1U, 1U);
    }
}

} // namespace PMWifi
