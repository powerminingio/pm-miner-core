// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sta_address_hold.h
 * @brief Keeps the station's address and its open sockets across a roam
 *
 * ESP-IDF's default station handlers take the interface down on every disconnect, which
 * clears the address and aborts every socket. For a move between access points of one
 * network that is not needed: lwIP asks for the same lease again when only the link goes
 * down and up (dhcp_network_changed_link_up), and the sockets survive.
 *
 * The two esp_netif actions behind those handlers are wrapped at link time
 * (CMakeLists.txt). While a roam holds the address, leaving does nothing and joining
 * switches the link down and up; otherwise ESP-IDF's own actions run. The link is not down
 * in between: a write would then fail with "no route", and its owner would close the
 * socket. A frame the driver cannot send is only a lost one, which TCP repeats.
 *
 * A hold starts with the disconnect of a roam and ends with confirmStaAddress(), with another
 * disconnect, or with releaseStaAddress().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "esp_netif_types.h"

namespace PMWifi
{

/// The next disconnect is our own leave for a roam: keep the address through it.
void armStaAddressHold();

/// The leave armStaAddressHold() announced did not start.
void disarmStaAddressHold();

/// A roam is keeping the address and the new access point has not confirmed it yet.
bool isStaAddressHeld();

/**
 * @brief End the hold when the new access point's DHCP server has confirmed the address
 *
 * ESP-IDF posts no IP_EVENT_STA_GOT_IP for an unchanged address, so this posts it: the
 * driver, mDNS and WiFiManager go through their usual online path. Call it once a second.
 */
void confirmStaAddress(esp_netif_t *netif);

/// IP_EVENT_STA_GOT_IP arrived: whatever address it brought is confirmed.
void endStaAddressHold();

/// Give up the hold: the address goes, as on an ordinary disconnect. Nothing when not held.
void releaseStaAddress(esp_netif_t *netif);

} // namespace PMWifi
