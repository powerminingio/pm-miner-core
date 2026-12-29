// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_provisioning_identity.cpp
 * @brief Host tests for the setup hotspot's name and QR text
 *
 * The name "<prefix>-XXXXXX" is an external contract (AGENTS.md "Setup SSID"):
 * Bitcube-XXXXXX on Bitcube boards, PMMiner-XXXXXX elsewhere.
 */

#include "provisioning_identity.h"
#include "setup_hotspot_address.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "host_test.h"

static const uint8_t kMac[6] = {0x24U, 0x0AU, 0xC4U, 0xA1U, 0xB2U, 0xC3U};

TEST(mac_suffix_is_the_last_three_bytes_in_upper_case_hex)
{
    char suffix[PMWifi::kMacSuffixLength] = {};
    PMWifi::formatMacSuffix(kMac, suffix, sizeof(suffix));
    ASSERT_STREQ(suffix, "A1B2C3");

    const uint8_t low[6] = {0xFFU, 0xFFU, 0xFFU, 0x00U, 0x0AU, 0x0FU};
    PMWifi::formatMacSuffix(low, suffix, sizeof(suffix));
    ASSERT_STREQ(suffix, "000A0F");

    // An unreadable MAC is passed in as zeros.
    const uint8_t zeros[6] = {};
    PMWifi::formatMacSuffix(zeros, suffix, sizeof(suffix));
    ASSERT_STREQ(suffix, "000000");
}

TEST(mac_suffix_ignores_missing_buffers)
{
    char suffix[PMWifi::kMacSuffixLength] = {'x', '\0'};
    PMWifi::formatMacSuffix(nullptr, suffix, sizeof(suffix));
    ASSERT_STREQ(suffix, "x");
    PMWifi::formatMacSuffix(kMac, nullptr, sizeof(suffix));
    PMWifi::formatMacSuffix(kMac, suffix, 0U);
    ASSERT_STREQ(suffix, "x");
}

TEST(bitcube_name_is_prefix_dash_mac_suffix)
{
    char suffix[PMWifi::kMacSuffixLength] = {};
    PMWifi::formatMacSuffix(kMac, suffix, sizeof(suffix));
    char name[PMWifi::kProvisioningSsidLength] = {};
    PMWifi::composeProvisioningName("Bitcube", suffix, name, sizeof(name));
    ASSERT_STREQ(name, "Bitcube-A1B2C3");
}

TEST(board_without_prefix_is_pmminer)
{
    char name[PMWifi::kProvisioningSsidLength] = {};
    PMWifi::composeProvisioningName(nullptr, "A1B2C3", name, sizeof(name));
    ASSERT_STREQ(name, "PMMiner-A1B2C3");
    PMWifi::composeProvisioningName("", "A1B2C3", name, sizeof(name));
    ASSERT_STREQ(name, "PMMiner-A1B2C3");
    ASSERT_STREQ(PMWifi::kDefaultProvisioningPrefix, "PMMiner");
}

TEST(name_is_cut_to_the_buffer_and_terminated)
{
    char name[8] = {};
    PMWifi::composeProvisioningName("Bitcube", "A1B2C3", name, sizeof(name));
    ASSERT_STREQ(name, "Bitcube");

    char untouched[4] = {'x', '\0'};
    PMWifi::composeProvisioningName("Bitcube", "A1B2C3", untouched, 0U);
    ASSERT_STREQ(untouched, "x");
    PMWifi::composeProvisioningName("Bitcube", "A1B2C3", nullptr, 8U);
}

TEST(qr_token_escapes_the_wifi_qr_specials)
{
    char out[64] = {};
    PMWifi::escapeQrToken("a\\b;c,d:e\"f", out, sizeof(out));
    ASSERT_STREQ(out, "a\\\\b\\;c\\,d\\:e\\\"f");

    PMWifi::escapeQrToken("Bitcube-A1B2C3", out, sizeof(out));
    ASSERT_STREQ(out, "Bitcube-A1B2C3");

    PMWifi::escapeQrToken(nullptr, out, sizeof(out));
    ASSERT_STREQ(out, "");
}

TEST(qr_token_is_cut_to_the_buffer_and_terminated)
{
    // Room for "ab" and the terminator only: the escaped ';' does not fit.
    char out[3] = {};
    PMWifi::escapeQrToken("ab;", out, sizeof(out));
    ASSERT_STREQ(out, "ab");

    char two[4] = {};
    PMWifi::escapeQrToken("a;b", two, sizeof(two));
    ASSERT_STREQ(two, "a\\;");
}

TEST(wifi_qr_joins_the_open_hotspot)
{
    char payload[PMWifi::kProvisioningQrPayloadLength] = {};
    PMWifi::buildWifiQrPayload("Bitcube-A1B2C3", payload, sizeof(payload));
    ASSERT_STREQ(payload, "WIFI:T:nopass;S:Bitcube-A1B2C3;;");

    PMWifi::buildWifiQrPayload("odd;name", payload, sizeof(payload));
    ASSERT_STREQ(payload, "WIFI:T:nopass;S:odd\\;name;;");
}

TEST(wifi_qr_is_cut_and_terminated_in_a_small_buffer)
{
    char payload[12] = {};
    PMWifi::buildWifiQrPayload("Bitcube-A1B2C3", payload, sizeof(payload));
    ASSERT_STREQ(payload, "WIFI:T:nopa");

    // The longest name (32 characters, every one escaped) still fits the real buffer.
    char ssid[PMWifi::kProvisioningSsidLength] = {};
    std::memset(ssid, ';', PMWifi::kProvisioningSsidLength - 1U);
    char full[PMWifi::kProvisioningQrPayloadLength] = {};
    PMWifi::buildWifiQrPayload(ssid, full, sizeof(full));
    ASSERT_EQ(std::strlen(full), std::strlen("WIFI:T:nopass;S:;;") + 64U);
}

TEST(qr_shows_the_settings_url_once_a_phone_is_on_the_hotspot)
{
    const char *payload = "WIFI:T:nopass;S:Bitcube-A1B2C3;;";
    ASSERT_TRUE(PMWifi::provisioningQrText(0U, payload) == payload);
    ASSERT_STREQ(PMWifi::provisioningQrText(1U, payload), "http://192.168.4.1/config");
    ASSERT_TRUE(PMWifi::provisioningQrText(4U, payload) == PMWifi::kSetupSettingsUrl);
}

PM_HOST_TEST_MAIN()
