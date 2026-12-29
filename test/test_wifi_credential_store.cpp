// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_wifi_credential_store.cpp
 * @brief Host tests for the verified / previous Wi-Fi credential store over the NVS stub
 *
 * An absent `wifi_unverif` means verified; an unverified set never replaces a working fallback
 * (typo after typo); restore puts the last verified set back.
 */

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "host_test.h"
#include "nvs_flash.h"
#include "wifi_credential_store.h"
#include "wifi_limits.h"

#include <string>

using PMCore::ConfigManager;
using namespace PMWifi;

namespace
{

BoardConfig::WiFiConfig g_board_wifi = {"bitcube", "", "", true, "Bitcube"};

ConfigManager &cfg()
{
    return ConfigManager::instance();
}

void fresh()
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    g_board_wifi.ssid = "";
    g_board_wifi.password = "";
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
}

std::string read(const char *key)
{
    char value[80] = {};
    size_t length = sizeof(value);
    if (cfg().getString(key, value, &length, nullptr, false) != ESP_OK)
    {
        return "<absent>";
    }
    return value;
}

void saveWorking(const char *ssid, const char *pass)
{
    cfg().setString("wifi_ssid", ssid);
    cfg().setString("wifi_pass", pass);
}

} // namespace

namespace BoardConfig
{
const WiFiConfig *getWiFiConfig()
{
    return &g_board_wifi;
}
} // namespace BoardConfig

TEST(absent_flag_means_verified)
{
    fresh();
    saveWorking("home", "pw1");
    const StoredCredentialState state = loadStoredCredentialState(cfg());
    ASSERT_TRUE(state.verified);
    ASSERT_FALSE(state.has_previous);
}

TEST(staging_over_a_verified_set_keeps_it_as_previous)
{
    fresh();
    saveWorking("home", "pw1");
    StoredCredentialState state = {};
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "hoem", "pw2", &state), ESP_OK);
    ASSERT_FALSE(state.verified);
    ASSERT_TRUE(state.has_previous);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "hoem");
    ASSERT_STREQ(read("wifi_prev_ssid").c_str(), "home");
    ASSERT_STREQ(read("wifi_prev_pass").c_str(), "pw1");
}

TEST(typo_after_typo_keeps_the_original_fallback)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "hoem", "pw2", nullptr), ESP_OK);
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "hmoe", "pw3", nullptr), ESP_OK);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "hmoe");
    ASSERT_STREQ(read("wifi_prev_ssid").c_str(), "home");
    ASSERT_STREQ(read("wifi_prev_pass").c_str(), "pw1");
}

TEST(saving_the_same_set_again_changes_nothing)
{
    fresh();
    saveWorking("home", "pw1");
    const uint32_t before = test_stubs::nvs::setCount("wifi_ssid");
    StoredCredentialState state = {};
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "home", "pw1", &state), ESP_OK);
    ASSERT_EQ(test_stubs::nvs::setCount("wifi_ssid"), before);
    ASSERT_TRUE(state.verified);
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_unverif"));
}

TEST(null_ssid_keeps_the_saved_ssid)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), nullptr, "newpass", nullptr), ESP_OK);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "home");
    ASSERT_STREQ(read("wifi_pass").c_str(), "newpass");
    ASSERT_STREQ(read("wifi_prev_pass").c_str(), "pw1");
}

TEST(board_default_set_counts_as_the_current_one)
{
    fresh();
    g_board_wifi.ssid = "factory";
    g_board_wifi.password = "fpw";
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "home", "pw1", nullptr), ESP_OK);
    ASSERT_STREQ(read("wifi_prev_ssid").c_str(), "factory");
    ASSERT_STREQ(read("wifi_prev_pass").c_str(), "fpw");
}

TEST(no_saved_set_leaves_nothing_to_fall_back_to)
{
    fresh();
    StoredCredentialState state = {};
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "home", "pw1", &state), ESP_OK);
    ASSERT_FALSE(state.verified);
    ASSERT_FALSE(state.has_previous);
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_prev_ssid"));
}

TEST(restore_puts_the_previous_set_back_as_verified)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "hoem", "pw2", nullptr), ESP_OK);
    char ssid[kMaxSsidLength] = {};
    char pass[kMaxPasswordLength] = {};
    ASSERT_EQ(restorePreviousCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass)), ESP_OK);
    ASSERT_STREQ(ssid, "home");
    ASSERT_STREQ(pass, "pw1");
    ASSERT_STREQ(read("wifi_ssid").c_str(), "home");
    const StoredCredentialState state = loadStoredCredentialState(cfg());
    ASSERT_TRUE(state.verified);
    ASSERT_FALSE(state.has_previous);
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_prev_ssid"));
}

TEST(restore_without_a_previous_set_is_not_found)
{
    fresh();
    saveWorking("home", "pw1");
    char ssid[kMaxSsidLength] = {};
    char pass[kMaxPasswordLength] = {};
    ASSERT_EQ(restorePreviousCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass)),
              ESP_ERR_NOT_FOUND);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "home");
}

TEST(mark_verified_drops_the_previous_set)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "office", "pw2", nullptr), ESP_OK);
    ASSERT_EQ(markStoredCredentialsVerified(cfg()), ESP_OK);
    const StoredCredentialState state = loadStoredCredentialState(cfg());
    ASSERT_TRUE(state.verified);
    ASSERT_FALSE(state.has_previous);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "office");
    ASSERT_EQ(markStoredCredentialsVerified(cfg()), ESP_OK); // idempotent, keys already gone
}

TEST(save_verified_replaces_set_and_clears_history)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "hoem", "pw2", nullptr), ESP_OK);
    ASSERT_EQ(saveVerifiedCredentials(cfg(), "portal", nullptr), ESP_OK);
    ASSERT_STREQ(read("wifi_ssid").c_str(), "portal");
    ASSERT_STREQ(read("wifi_pass").c_str(), "");
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_unverif"));
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_prev_ssid"));
    ASSERT_EQ(saveVerifiedCredentials(cfg(), nullptr, "x"), ESP_ERR_INVALID_ARG);
}

// One validated board-default rule for every reader of the saved set.

TEST(load_current_uses_a_valid_saved_set)
{
    fresh();
    g_board_wifi.ssid = "factory";
    g_board_wifi.password = "fpw";
    saveWorking("home", "pw1");
    char ssid[kMaxSsidLength] = {};
    char pass[kMaxPasswordLength] = {};
    const CurrentCredentials loaded =
        loadCurrentCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass));
    ASSERT_TRUE(loaded.has_ssid);
    ASSERT_TRUE(loaded.password_valid);
    ASSERT_FALSE(loaded.board_default);
    ASSERT_STREQ(ssid, "home");
    ASSERT_STREQ(pass, "pw1");
}

TEST(load_current_falls_back_to_the_board_default_pair_for_a_missing_or_invalid_ssid)
{
    fresh();
    g_board_wifi.ssid = "factory";
    g_board_wifi.password = "fpw";
    char ssid[kMaxSsidLength] = {};
    char pass[kMaxPasswordLength] = {};
    CurrentCredentials loaded = loadCurrentCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass));
    ASSERT_TRUE(loaded.has_ssid);
    ASSERT_TRUE(loaded.board_default);
    ASSERT_STREQ(ssid, "factory");
    ASSERT_STREQ(pass, "fpw");

    // An invalid saved SSID is not used.
    saveWorking("bad\x01ssid", "pw1");
    loaded = loadCurrentCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass));
    ASSERT_TRUE(loaded.board_default);
    ASSERT_STREQ(ssid, "factory");
    ASSERT_STREQ(pass, "fpw"); // the board default is used as a pair
}

TEST(load_current_without_any_valid_ssid_is_empty)
{
    fresh();
    saveWorking("", "pw1");
    char ssid[kMaxSsidLength] = {'x', '\0'};
    char pass[kMaxPasswordLength] = {'y', '\0'};
    const CurrentCredentials loaded =
        loadCurrentCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass));
    ASSERT_FALSE(loaded.has_ssid);
    ASSERT_STREQ(ssid, "");
    ASSERT_STREQ(pass, "");
}

TEST(load_current_with_an_invalid_password_reports_it_and_leaves_it_empty)
{
    fresh();
    saveWorking("home", "pw\x02");
    char ssid[kMaxSsidLength] = {};
    char pass[kMaxPasswordLength] = {};
    const CurrentCredentials loaded =
        loadCurrentCredentials(cfg(), ssid, sizeof(ssid), pass, sizeof(pass));
    ASSERT_TRUE(loaded.has_ssid);
    ASSERT_FALSE(loaded.password_valid);
    ASSERT_STREQ(pass, "");

    // SSID only (the BLE setup readback).
    char only[kMaxSsidLength] = {};
    ASSERT_TRUE(loadCurrentCredentials(cfg(), only, sizeof(only), nullptr, 0U).has_ssid);
    ASSERT_STREQ(only, "home");
}

TEST(staging_compares_against_the_validated_current_set)
{
    fresh();
    g_board_wifi.ssid = "factory";
    g_board_wifi.password = "fpw";
    saveWorking("bad\x01ssid", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "home", "pw2", nullptr), ESP_OK);
    ASSERT_STREQ(read("wifi_prev_ssid").c_str(), "factory");
}

TEST(clear_stored_credentials_forgets_the_set_and_its_history)
{
    fresh();
    saveWorking("home", "pw1");
    ASSERT_EQ(stageUnverifiedCredentials(cfg(), "office", "pw2", nullptr), ESP_OK);
    ASSERT_EQ(clearStoredCredentials(cfg()), ESP_OK);
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_ssid"));
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_pass"));
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_unverif"));
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_prev_ssid"));
    ASSERT_FALSE(test_stubs::nvs::contains("wifi_prev_pass"));
    ASSERT_EQ(clearStoredCredentials(cfg()), ESP_OK); // nothing left to erase
}

PM_HOST_TEST_MAIN()
