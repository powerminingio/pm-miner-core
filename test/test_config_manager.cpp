// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_config_manager.cpp
 * @brief Host tests for the real ConfigManager over the in-memory NVS stub
 */

#include "core/config_manager.h"
#include "host_test.h"
#include "nvs_flash.h"

using PMCore::ConfigManager;

namespace
{

ConfigManager &cfg()
{
    return ConfigManager::instance();
}

void freshStore()
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
}

} // namespace

// Registered first: runs before anything initialises the singleton.
TEST(calls_before_initialize_are_refused)
{
    uint32_t value = 0U;
    ASSERT_EQ(cfg().setUint32("k", 1U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(cfg().getUint32("k", &value, 7U), ESP_ERR_INVALID_STATE);
    size_t count = 99U;
    ASSERT_EQ(cfg().getUsedEntryCount(&count), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(count, 0U);
}

TEST(initialize_erases_and_retries_when_partition_needs_reformat)
{
    test_stubs::nvs::reset();
    test_stubs::nvs::state().entries["stale"] = {test_stubs::nvs::EntryType::U8, {1U}};
    test_stubs::nvs::state().flash_init_result = ESP_ERR_NVS_NO_FREE_PAGES;
    ASSERT_EQ(cfg().initialize("pm_miner"), ESP_OK);
    ASSERT_EQ(test_stubs::nvs::state().flash_erase_count, 1U);
    ASSERT_EQ(test_stubs::nvs::state().flash_init_count, 2U);
    ASSERT_FALSE(test_stubs::nvs::contains("stale"));
    ASSERT_STREQ(test_stubs::nvs::state().opened_namespace.c_str(), "pm_miner");
}

TEST(missing_value_returns_default_and_persists_it_once)
{
    freshStore();
    uint32_t value = 0U;
    ASSERT_EQ(cfg().getUint32("fan_min_spd", &value, 25U), ESP_OK);
    ASSERT_EQ(value, 25U);
    ASSERT_TRUE(test_stubs::nvs::contains("fan_min_spd"));

    ASSERT_EQ(cfg().getUint32("fan_min_spd", &value, 40U), ESP_OK);
    ASSERT_EQ(value, 25U); // the persisted default wins over a later default
    ASSERT_EQ(test_stubs::nvs::setCount("fan_min_spd"), 1U);
}

TEST(persist_if_missing_false_leaves_store_untouched)
{
    freshStore();
    uint16_t value = 0U;
    ASSERT_EQ(cfg().getUint16("probe", &value, 300U, false), ESP_OK);
    ASSERT_EQ(value, 300U);
    ASSERT_FALSE(test_stubs::nvs::contains("probe"));

    char text[16] = {};
    size_t length = sizeof(text);
    ASSERT_EQ(cfg().getString("probe_s", text, &length, "dflt", false), ESP_OK);
    ASSERT_STREQ(text, "dflt");
    ASSERT_FALSE(test_stubs::nvs::contains("probe_s"));
}

TEST(string_round_trip_reports_length_with_terminator)
{
    freshStore();
    ASSERT_EQ(cfg().setString("wifi_ssid", "mywifi"), ESP_OK);
    char text[32] = {};
    size_t length = sizeof(text);
    ASSERT_EQ(cfg().getString("wifi_ssid", text, &length), ESP_OK);
    ASSERT_STREQ(text, "mywifi");
    ASSERT_EQ(length, 7U);
}

TEST(string_longer_than_buffer_without_default_returns_empty)
{
    freshStore();
    ASSERT_EQ(cfg().setString("pool_url", "stratum+tcp://example.com:3333"), ESP_OK);
    char text[8] = {'x', 'x', 'x', 'x', 'x', 'x', 'x', '\0'};
    size_t length = sizeof(text);
    ASSERT_EQ(cfg().getString("pool_url", text, &length), ESP_ERR_NVS_INVALID_LENGTH);
    ASSERT_STREQ(text, "");
    ASSERT_EQ(length, 0U);
}

TEST(string_longer_than_buffer_with_default_returns_default_and_keeps_stored_value)
{
    freshStore();
    ASSERT_EQ(cfg().setString("pool_url", "stratum+tcp://example.com:3333"), ESP_OK);
    char text[8] = {};
    size_t length = sizeof(text);
    ASSERT_EQ(cfg().getString("pool_url", text, &length, "abcdefghij"), ESP_OK);
    ASSERT_STREQ(text, "abcdefg"); // default truncated to the buffer, always terminated
    ASSERT_EQ(length, 7U);
    ASSERT_EQ(test_stubs::nvs::setCount("pool_url"), 1U); // stored value not overwritten
}

TEST(float_round_trip_and_default_persisted_as_blob)
{
    freshStore();
    float value = 0.0f;
    ASSERT_EQ(cfg().getFloat("pid_kp", &value, 1.5f), ESP_OK);
    ASSERT_NEAR(value, 1.5f, 0.0f);
    ASSERT_TRUE(test_stubs::nvs::state().entries["pid_kp"].type == test_stubs::nvs::EntryType::BLOB);

    ASSERT_EQ(cfg().setFloat("pid_kp", 0.125f), ESP_OK);
    ASSERT_EQ(cfg().getFloat("pid_kp", &value, 9.0f), ESP_OK);
    ASSERT_NEAR(value, 0.125f, 0.0f);
}

TEST(bool_is_stored_as_u8)
{
    freshStore();
    ASSERT_EQ(cfg().setBool("self_test", true), ESP_OK);
    uint8_t raw = 0U;
    ASSERT_EQ(cfg().getUint8("self_test", &raw), ESP_OK);
    ASSERT_EQ(raw, 1U);
    bool value = false;
    ASSERT_EQ(cfg().getBool("self_test", &value), ESP_OK);
    ASSERT_TRUE(value);
}

TEST(typed_read_of_a_different_type_is_a_mismatch_not_a_default)
{
    freshStore();
    ASSERT_EQ(cfg().setUint16("asic_frequency", 525U), ESP_OK);
    uint32_t value = 77U;
    ASSERT_EQ(cfg().getUint32("asic_frequency", &value, 1U), ESP_ERR_NVS_TYPE_MISMATCH);
    ASSERT_EQ(test_stubs::nvs::setCount("asic_frequency"), 1U);
}

TEST(key_longer_than_fifteen_characters_is_rejected)
{
    freshStore();
    ASSERT_EQ(cfg().setUint8("sixteen_chars_ky", 1U), ESP_ERR_NVS_KEY_TOO_LONG);
    ASSERT_EQ(cfg().setUint8("fifteen_chars_k", 1U), ESP_OK);
}

TEST(blob_short_buffer_is_invalid_length)
{
    freshStore();
    const uint8_t record[6] = {1U, 2U, 3U, 4U, 5U, 6U};
    ASSERT_EQ(cfg().setBlob("rec", record, sizeof(record)), ESP_OK);
    uint8_t out[4] = {};
    size_t length = sizeof(out);
    ASSERT_EQ(cfg().getBlob("rec", out, &length), ESP_ERR_NVS_INVALID_LENGTH);
    uint8_t full[6] = {};
    length = sizeof(full);
    ASSERT_EQ(cfg().getBlob("rec", full, &length), ESP_OK);
    ASSERT_EQ(length, 6U);
    ASSERT_EQ(full[5], 6U);
}

TEST(failed_write_is_reported_and_not_stored)
{
    freshStore();
    test_stubs::nvs::state().next_set_result = ESP_FAIL;
    ASSERT_EQ(cfg().setUint32("vr_freq_khz", 750U), ESP_FAIL);
    ASSERT_FALSE(test_stubs::nvs::contains("vr_freq_khz"));
}

TEST(erase_and_erase_all)
{
    freshStore();
    ASSERT_EQ(cfg().setUint8("a", 1U), ESP_OK);
    ASSERT_EQ(cfg().setUint8("b", 2U), ESP_OK);
    size_t count = 0U;
    ASSERT_EQ(cfg().getUsedEntryCount(&count), ESP_OK);
    ASSERT_EQ(count, 2U);

    ASSERT_EQ(cfg().erase("a"), ESP_OK);
    ASSERT_EQ(cfg().erase("a"), ESP_ERR_NVS_NOT_FOUND);

    ASSERT_EQ(cfg().eraseAll(), ESP_OK);
    ASSERT_EQ(cfg().getUsedEntryCount(&count), ESP_OK);
    ASSERT_EQ(count, 0U);
}

TEST(every_scalar_type_round_trips_and_persists_its_default_with_its_nvs_type)
{
    using test_stubs::nvs::EntryType;
    freshStore();
    uint8_t u8 = 0U;
    uint16_t u16 = 0U;
    uint32_t u32 = 0U;
    uint64_t u64 = 0U;
    int32_t i32 = 0;
    int64_t i64 = 0;
    ASSERT_EQ(cfg().getUint8("u8", &u8, 200U), ESP_OK);
    ASSERT_EQ(cfg().getUint16("u16", &u16, 60000U), ESP_OK);
    ASSERT_EQ(cfg().getUint32("u32", &u32, 4000000000U), ESP_OK);
    ASSERT_EQ(cfg().getUint64("u64", &u64, 0x123456789ULL), ESP_OK);
    ASSERT_EQ(cfg().getInt32("i32", &i32, -7), ESP_OK);
    ASSERT_EQ(cfg().getInt64("i64", &i64, -0x123456789LL), ESP_OK);
    ASSERT_EQ(u8, 200U);
    ASSERT_EQ(u16, 60000U);
    ASSERT_EQ(u32, 4000000000U);
    ASSERT_TRUE(u64 == 0x123456789ULL);
    ASSERT_EQ(i32, -7);
    ASSERT_TRUE(i64 == -0x123456789LL);
    ASSERT_TRUE(test_stubs::nvs::state().entries["u8"].type == EntryType::U8);
    ASSERT_TRUE(test_stubs::nvs::state().entries["u16"].type == EntryType::U16);
    ASSERT_TRUE(test_stubs::nvs::state().entries["u32"].type == EntryType::U32);
    ASSERT_TRUE(test_stubs::nvs::state().entries["u64"].type == EntryType::U64);
    ASSERT_TRUE(test_stubs::nvs::state().entries["i32"].type == EntryType::I32);
    ASSERT_TRUE(test_stubs::nvs::state().entries["i64"].type == EntryType::I64);

    ASSERT_EQ(cfg().setUint8("u8", 3U), ESP_OK);
    ASSERT_EQ(cfg().setUint16("u16", 4U), ESP_OK);
    ASSERT_EQ(cfg().setUint32("u32", 5U), ESP_OK);
    ASSERT_EQ(cfg().setUint64("u64", 6U), ESP_OK);
    ASSERT_EQ(cfg().setInt32("i32", -8), ESP_OK);
    ASSERT_EQ(cfg().setInt64("i64", -9), ESP_OK);
    ASSERT_EQ(cfg().getUint8("u8", &u8, 0U), ESP_OK);
    ASSERT_EQ(cfg().getUint16("u16", &u16, 0U), ESP_OK);
    ASSERT_EQ(cfg().getUint32("u32", &u32, 0U), ESP_OK);
    ASSERT_EQ(cfg().getUint64("u64", &u64, 0U), ESP_OK);
    ASSERT_EQ(cfg().getInt32("i32", &i32, 0), ESP_OK);
    ASSERT_EQ(cfg().getInt64("i64", &i64, 0), ESP_OK);
    ASSERT_EQ(u8, 3U);
    ASSERT_EQ(u16, 4U);
    ASSERT_EQ(u32, 5U);
    ASSERT_TRUE(u64 == 6U);
    ASSERT_EQ(i32, -8);
    ASSERT_TRUE(i64 == -9);

    bool flag = true;
    ASSERT_EQ(cfg().getBool("flag", &flag, false, false), ESP_OK);
    ASSERT_FALSE(flag);
    ASSERT_FALSE(test_stubs::nvs::contains("flag"));
    ASSERT_EQ(cfg().getBool("flag", &flag, true), ESP_OK);
    ASSERT_TRUE(flag);
    ASSERT_TRUE(test_stubs::nvs::state().entries["flag"].type == EntryType::U8);
}

TEST(every_typed_accessor_refuses_a_null_key_or_output)
{
    freshStore();
    uint8_t u8 = 0U;
    uint32_t u32 = 0U;
    float f = 0.0f;
    bool b = false;
    ASSERT_EQ(cfg().setUint8(nullptr, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().setUint32(nullptr, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().setFloat(nullptr, 1.0f), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().setBool(nullptr, true), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getUint8(nullptr, &u8, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getUint32(nullptr, &u32, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getFloat(nullptr, &f, 1.0f), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getBool(nullptr, &b, true), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getUint8("k", nullptr, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getUint64("k", nullptr, 1U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getInt64("k", nullptr, 1), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getFloat("k", nullptr, 1.0f), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(cfg().getBool("k", nullptr, true), ESP_ERR_INVALID_ARG);
    size_t count = 99U;
    ASSERT_EQ(cfg().getUsedEntryCount(&count), ESP_OK);
    ASSERT_EQ(count, 0U);
}

PM_HOST_TEST_MAIN()
