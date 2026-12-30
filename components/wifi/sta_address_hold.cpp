// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sta_address_hold.cpp
 * @brief Keeps the station's address and its open sockets across a roam
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "sta_address_hold.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "lwip/dhcp.h"
#include "lwip/netif.h"
#include <atomic>

static const char *const TAG = "WiFiManager";

// MISRA deviation (docs/MISRA_DEVIATIONS.md): the linker's --wrap fixes these names.
extern "C"
{
    void __real_esp_netif_action_connected(void *esp_netif, esp_event_base_t base,
                                           int32_t event_id, void *data);
    void __real_esp_netif_action_disconnected(void *esp_netif, esp_event_base_t base,
                                              int32_t event_id, void *data);
    void __wrap_esp_netif_action_connected(void *esp_netif, esp_event_base_t base,
                                           int32_t event_id, void *data);
    void __wrap_esp_netif_action_disconnected(void *esp_netif, esp_event_base_t base,
                                              int32_t event_id, void *data);
}

namespace PMWifi
{

namespace
{

enum class HoldState : uint8_t
{
    IDLE = 0U, ///< ESP-IDF's own actions run
    ARMED,     ///< Our leave for a roam is on its way
    LEFT,      ///< Between access points; the address is kept
    JOINED     ///< On the next access point; its DHCP server has been asked
};

/// Written by the event loop, the timer task and httpd.
std::atomic<HoldState> s_state{HoldState::IDLE};

struct netif *lwipNetif(void *esp_netif)
{
    return static_cast<struct netif *>(
        esp_netif_get_netif_impl(static_cast<esp_netif_t *>(esp_netif)));
}

bool hasAddress(void *esp_netif)
{
    esp_netif_ip_info_t info = {};
    return (esp_netif_get_ip_info(static_cast<esp_netif_t *>(esp_netif), &info) == ESP_OK) &&
           (info.ip.addr != 0U);
}

/// On the lwIP task: ESP_OK when the DHCP client is bound.
esp_err_t leaseIsBound(void *ctx)
{
    return (dhcp_supplied_address(static_cast<struct netif *>(ctx)) != 0U)
               ? ESP_OK
               : ESP_ERR_NOT_FINISHED;
}

/// On the lwIP task, so no socket sees the link down: lwIP asks the DHCP server for the same
/// address again and announces it (ARP).
esp_err_t restartLink(void *ctx)
{
    auto *netif = static_cast<struct netif *>(ctx);
    netif_set_link_down(netif);
    netif_set_link_up(netif);
    return ESP_OK;
}

/// Our announced leave, or a move the access point asked for: an 802.11v BSS transition.
bool startsOrContinuesRoam(void *esp_netif, const void *event_data)
{
    if (event_data == nullptr)
    {
        return false;
    }
    const uint8_t reason =
        static_cast<const wifi_event_sta_disconnected_t *>(event_data)->reason;
    const bool our_leave = (s_state.load() == HoldState::ARMED) &&
                           (reason == static_cast<uint8_t>(WIFI_REASON_ASSOC_LEAVE));
    return (our_leave || (reason == static_cast<uint8_t>(WIFI_REASON_BSS_TRANSITION_DISASSOC))) &&
           hasAddress(esp_netif);
}

} // namespace

void armStaAddressHold()
{
    s_state.store(HoldState::ARMED);
}

void disarmStaAddressHold()
{
    HoldState expected = HoldState::ARMED;
    (void)s_state.compare_exchange_strong(expected, HoldState::IDLE);
}

bool isStaAddressHeld()
{
    const HoldState state = s_state.load();
    return (state == HoldState::LEFT) || (state == HoldState::JOINED);
}

void confirmStaAddress(esp_netif_t *netif)
{
    if ((s_state.load() != HoldState::JOINED) ||
        (esp_netif_tcpip_exec(&leaseIsBound, lwipNetif(netif)) != ESP_OK))
    {
        return;
    }

    ip_event_got_ip_t event = {};
    event.esp_netif = netif;
    event.ip_changed = false;
    if (esp_netif_get_ip_info(netif, &event.ip_info) != ESP_OK)
    {
        return;
    }
    // The handler ends the hold; a full event queue is retried on the next call.
    const esp_err_t err =
        esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &event, sizeof(event), 0U);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Address confirmed, event not posted: %s", esp_err_to_name(err));
    }
}

void endStaAddressHold()
{
    s_state.store(HoldState::IDLE);
}

void releaseStaAddress(esp_netif_t *netif)
{
    const HoldState before = s_state.exchange(HoldState::IDLE);
    if ((before == HoldState::LEFT) || (before == HoldState::JOINED))
    {
        __real_esp_netif_action_disconnected(netif, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                             nullptr);
    }
}

} // namespace PMWifi

extern "C" void __wrap_esp_netif_action_disconnected(void *esp_netif, esp_event_base_t base,
                                                     int32_t event_id, void *data)
{
    if (PMWifi::startsOrContinuesRoam(esp_netif, data))
    {
        PMWifi::s_state.store(PMWifi::HoldState::LEFT);
        return;
    }
    PMWifi::s_state.store(PMWifi::HoldState::IDLE);
    __real_esp_netif_action_disconnected(esp_netif, base, event_id, data);
}

extern "C" void __wrap_esp_netif_action_connected(void *esp_netif, esp_event_base_t base,
                                                  int32_t event_id, void *data)
{
    if (PMWifi::s_state.load() == PMWifi::HoldState::LEFT)
    {
        (void)esp_netif_tcpip_exec(&PMWifi::restartLink, PMWifi::lwipNetif(esp_netif));
        PMWifi::s_state.store(PMWifi::HoldState::JOINED);
        return;
    }
    __real_esp_netif_action_connected(esp_netif, base, event_id, data);
}
