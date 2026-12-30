// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_wifi_disconnect.cpp
 * @brief Host tests for Wi-Fi disconnect classification and the scan result list
 *
 * With failure_retry_cnt the driver reports only the last attempt's reason, and with some access
 * points (RouterOS) a wrong password arrives as ASSOC_FAIL; it must count as refused credentials,
 * not a missing network.
 */

#include "host_test.h"
#include "wifi_disconnect_reason.h"
#include "wifi_scan_list.h"

#include <cstring>

using namespace PMWifi;

namespace
{

wifi_ap_record_t record(const char *ssid, int8_t rssi, uint8_t channel = 6U, uint8_t bssid_tail = 0U)
{
    wifi_ap_record_t r = {};
    std::memcpy(r.ssid, ssid, std::strlen(ssid));
    r.rssi = rssi;
    r.primary = channel;
    r.authmode = WIFI_AUTH_WPA2_PSK;
    r.bssid[5] = bssid_tail;
    return r;
}

} // namespace

TEST(wrong_password_reasons_count_as_refused)
{
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_ASSOC_FAIL) == DisconnectKind::AUTH_REFUSED);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_AUTH_FAIL) == DisconnectKind::AUTH_REFUSED);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT) ==
                DisconnectKind::AUTH_REFUSED);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_HANDSHAKE_TIMEOUT) == DisconnectKind::AUTH_REFUSED);
    ASSERT_TRUE(isAuthCredentialFailureReason(WIFI_REASON_ASSOC_FAIL));
}

TEST(missing_network_reasons_are_transient)
{
    for (wifi_err_reason_t reason : {WIFI_REASON_NO_AP_FOUND, WIFI_REASON_BEACON_TIMEOUT,
                                     WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD, WIFI_REASON_TIMEOUT})
    {
        ASSERT_TRUE(classifyDisconnect(reason) == DisconnectKind::NETWORK_MISSING);
        ASSERT_TRUE(isTransientDisconnectReason(reason));
    }
    ASSERT_FALSE(isTransientDisconnectReason(WIFI_REASON_ASSOC_FAIL));
}

TEST(security_mismatch_roaming_and_own_leave)
{
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY) ==
                DisconnectKind::SECURITY_MISMATCH);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD) ==
                DisconnectKind::SECURITY_MISMATCH);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_ROAMING) == DisconnectKind::ROAMING);
    // 802.11v: the supplicant leaving for the access point a BSS transition request named.
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_BSS_TRANSITION_DISASSOC) == DisconnectKind::ROAMING);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_ASSOC_LEAVE) == DisconnectKind::LOCAL_LEAVE);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_CONNECTION_FAIL) == DisconnectKind::OTHER);
    ASSERT_TRUE(classifyDisconnect(WIFI_REASON_AUTH_LEAVE) == DisconnectKind::OTHER);
}

TEST(reason_names_for_logs)
{
    ASSERT_STREQ(wifiReasonToString(WIFI_REASON_ASSOC_FAIL), "ASSOC_FAIL");
    ASSERT_STREQ(wifiReasonToString(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT), "4WAY_HANDSHAKE_TIMEOUT");
    ASSERT_STREQ(wifiReasonToString(WIFI_REASON_BSS_TRANSITION_DISASSOC), "BSS_TRANSITION_DISASSOC");
    ASSERT_STREQ(wifiReasonToString(static_cast<wifi_err_reason_t>(99)), "OTHER");
}

TEST(scan_keeps_one_entry_per_ssid_with_the_strongest_signal)
{
    ScannedNetwork networks[4] = {};
    size_t count = 0U;
    upsertScannedNetwork(networks, 4U, &count, record("home", -70, 1U));
    upsertScannedNetwork(networks, 4U, &count, record("home", -50, 11U)); // stronger AP, same SSID
    upsertScannedNetwork(networks, 4U, &count, record("home", -80, 6U));  // weaker: ignored
    ASSERT_EQ(count, 1U);
    ASSERT_EQ(networks[0].rssi, -50);
    ASSERT_EQ(networks[0].channel, 11U);
}

TEST(scan_entry_keeps_the_strongest_access_points_bssid)
{
    ScannedNetwork networks[2] = {};
    size_t count = 0U;
    upsertScannedNetwork(networks, 2U, &count, record("office", -72, 1U, 0xA1U));
    upsertScannedNetwork(networks, 2U, &count, record("office", -48, 6U, 0xB2U)); // the near one
    upsertScannedNetwork(networks, 2U, &count, record("office", -80, 11U, 0xC3U));
    ASSERT_EQ(count, 1U);
    ASSERT_EQ(networks[0].bssid[5], 0xB2U);
    ASSERT_EQ(networks[0].channel, 6U);

    size_t index = 99U;
    ASSERT_TRUE(findScannedNetwork(networks, count, "office", &index));
    ASSERT_EQ(index, 0U);
    ASSERT_FALSE(findScannedNetwork(networks, count, "elsewhere", &index));
}

TEST(scan_skips_hidden_networks_and_stops_at_capacity)
{
    ScannedNetwork networks[2] = {};
    size_t count = 0U;
    upsertScannedNetwork(networks, 2U, &count, record("", -40));
    upsertScannedNetwork(networks, 2U, &count, record("a", -60));
    upsertScannedNetwork(networks, 2U, &count, record("b", -61));
    upsertScannedNetwork(networks, 2U, &count, record("c", -30)); // full: dropped
    ASSERT_EQ(count, 2U);
    ASSERT_STREQ(networks[0].ssid, "a");
    ASSERT_STREQ(networks[1].ssid, "b");
}

TEST(scan_sort_puts_the_strongest_first)
{
    ScannedNetwork networks[3] = {};
    size_t count = 0U;
    upsertScannedNetwork(networks, 3U, &count, record("weak", -85));
    upsertScannedNetwork(networks, 3U, &count, record("strong", -40));
    upsertScannedNetwork(networks, 3U, &count, record("mid", -60));
    sortScannedNetworksBySignal(networks, count);
    ASSERT_STREQ(networks[0].ssid, "strong");
    ASSERT_STREQ(networks[1].ssid, "mid");
    ASSERT_STREQ(networks[2].ssid, "weak");
    clearScannedNetworks(networks, count);
    ASSERT_STREQ(networks[0].ssid, "");
}

TEST(scan_ssid_of_full_32_bytes_is_kept_whole)
{
    ScannedNetwork networks[1] = {};
    size_t count = 0U;
    wifi_ap_record_t r = record("", -50);
    std::memset(r.ssid, 'x', 32U); // no terminator inside the 32 SSID bytes
    upsertScannedNetwork(networks, 1U, &count, r);
    ASSERT_EQ(count, 1U);
    ASSERT_EQ(std::strlen(networks[0].ssid), 32U);
}

TEST(the_strongest_access_point_that_is_not_avoided_is_the_one_to_join)
{
    const wifi_ap_record_t records[] = {
        record("office", -45, 1U, 0xA1U),
        record("office guests", -30, 1U, 0xA9U),
        record("office", -73, 9U, 0xC3U),
        record("office", -60, 6U, 0xB2U),
    };
    const size_t count = sizeof(records) / sizeof(records[0]);
    AvoidedAccessPoints avoided = {};
    ScannedNetwork best = {};
    ASSERT_TRUE(strongestAccessPoint(records, count, "office", avoided, &best));
    ASSERT_EQ(best.bssid[5], 0xA1U);

    avoided.bssid[0][5] = 0xA1U;
    avoided.count = 1U;
    ASSERT_TRUE(strongestAccessPoint(records, count, "office", avoided, &best));
    ASSERT_EQ(best.bssid[5], 0xB2U);
    ASSERT_EQ(best.channel, 6U);

    avoided.bssid[1][5] = 0xB2U;
    avoided.bssid[2][5] = 0xC3U;
    avoided.count = 3U;
    ASSERT_FALSE(strongestAccessPoint(records, count, "office", avoided, &best));
    ASSERT_FALSE(strongestAccessPoint(records, count, "elsewhere", AvoidedAccessPoints{}, &best));
}

PM_HOST_TEST_MAIN()
