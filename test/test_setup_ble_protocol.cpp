// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_setup_ble_protocol.cpp
 * @brief Host-based tests for the BLE setup service protocol layer
 *
 * These lock down the wire semantics PM-Miner shares with ESP-Miner
 * (upstream PR #1827): field length limits, command verbs, status strings and
 * the pool URL translation between ESP-Miner's split host/port model and
 * PM-Miner's single flat pool_url.
 */

#include "bluetooth/setup_ble_protocol.h"
#include "core/input_validation.h"
#include "helpers/format/bounded_copy.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include "host_test.h"

using namespace PMBluetooth;

static void fillAscii(char *buf, size_t len)
{
    for (size_t i = 0U; i < len; i++)
    {
        buf[i] = static_cast<char>('a' + static_cast<char>(i % 26U));
    }
    buf[len] = '\0';
}

static SetupBleState freshState()
{
    SetupBleState state = {};
    resetSetupBleState(state);
    return state;
}

// ===== PMHelpers::copyBounded, the protocol's string copy =====

TEST(copy_bounded_truncates_and_terminates)
{
    char dest[5] = {};
    PMHelpers::copyBounded(dest, sizeof(dest), "abcdefgh");
    ASSERT_STREQ(dest, "abcd");
}

TEST(copy_bounded_handles_null_source)
{
    char dest[5] = {'x', 'x', 'x', 'x', '\0'};
    PMHelpers::copyBounded(dest, sizeof(dest), nullptr);
    ASSERT_STREQ(dest, "");
}

// ===== PMCore::parsePortNumber, the protocol's port parser: zero is accepted here =====

TEST(parse_port_accepts_plain_decimal)
{
    uint16_t port = 0U;
    ASSERT_TRUE(PMCore::parsePortNumber("3333", &port));
    ASSERT_EQ(port, static_cast<uint16_t>(3333));

    ASSERT_TRUE(PMCore::parsePortNumber("65535", &port));
    ASSERT_EQ(port, static_cast<uint16_t>(65535));

    ASSERT_TRUE(PMCore::parsePortNumber("0", &port));
    ASSERT_EQ(port, static_cast<uint16_t>(0));
}

TEST(parse_port_rejects_malformed_input)
{
    uint16_t port = 0U;
    ASSERT_FALSE(PMCore::parsePortNumber("", &port));
    ASSERT_FALSE(PMCore::parsePortNumber(nullptr, &port));
    ASSERT_FALSE(PMCore::parsePortNumber("abc", &port));
    ASSERT_FALSE(PMCore::parsePortNumber("12a", &port));
    ASSERT_FALSE(PMCore::parsePortNumber(" 33", &port));
    ASSERT_FALSE(PMCore::parsePortNumber("-1", &port));
    ASSERT_FALSE(PMCore::parsePortNumber("+1", &port));
    ASSERT_FALSE(PMCore::parsePortNumber("65536", &port));
    ASSERT_FALSE(PMCore::parsePortNumber("999999", &port));
}

// ===== field metadata, matching upstream setup_ble.c =====

TEST(field_length_limits_match_upstream)
{
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::WIFI_SSID), static_cast<size_t>(32));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::WIFI_PASSWORD), static_cast<size_t>(64));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::POOL_URL), static_cast<size_t>(80));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::POOL_PORT), static_cast<size_t>(5));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::POOL_USER), static_cast<size_t>(80));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::POOL_PASSWORD), static_cast<size_t>(64));
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::COMMAND), static_cast<size_t>(16));
    // Status is read/notify only.
    ASSERT_EQ(maxSetupBleFieldLength(SetupBleField::STATUS), static_cast<size_t>(0));
    ASSERT_EQ(SETUP_BLE_FIELD_COUNT, static_cast<size_t>(8));
}

// ===== write / read =====

TEST(write_accepts_exact_maximum_length)
{
    SetupBleState state = freshState();
    char value[SETUP_BLE_MAX_SSID_LEN + 1U] = {};
    fillAscii(value, SETUP_BLE_MAX_SSID_LEN);

    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::WIFI_SSID, value,
                                   SETUP_BLE_MAX_SSID_LEN) == SetupBleWriteResult::OK);
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::WIFI_SSID), value);
    ASSERT_TRUE(isSetupBleFieldWritten(state, SetupBleField::WIFI_SSID));
}

TEST(write_rejects_one_byte_over_maximum)
{
    SetupBleState state = freshState();
    char value[SETUP_BLE_MAX_SSID_LEN + 2U] = {};
    fillAscii(value, SETUP_BLE_MAX_SSID_LEN + 1U);

    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::WIFI_SSID, value,
                                   SETUP_BLE_MAX_SSID_LEN + 1U) ==
                SetupBleWriteResult::INVALID_LENGTH);
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::WIFI_SSID), "");
    ASSERT_FALSE(isSetupBleFieldWritten(state, SetupBleField::WIFI_SSID));
}

TEST(write_to_status_is_not_permitted)
{
    SetupBleState state = freshState();
    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::STATUS, "X", 1U) ==
                SetupBleWriteResult::NOT_PERMITTED);
    // The status the client can read is unchanged.
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::STATUS), SETUP_BLE_STATUS_READY);
}

TEST(write_does_not_require_nul_terminated_input)
{
    SetupBleState state = freshState();
    // A GATT write carries a length, not a terminator.
    const char raw[] = {'p', 'o', 'o', 'l', 'X', 'X'};
    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::POOL_USER, raw, 4U) ==
                SetupBleWriteResult::OK);
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::POOL_USER), "pool");
}

TEST(write_of_zero_length_clears_the_field)
{
    SetupBleState state = freshState();
    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::WIFI_PASSWORD, "secret", 6U) ==
                SetupBleWriteResult::OK);
    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::WIFI_PASSWORD, "", 0U) ==
                SetupBleWriteResult::OK);
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::WIFI_PASSWORD), "");
}

TEST(reset_clears_values_and_returns_to_ready)
{
    SetupBleState state = freshState();
    ASSERT_TRUE(writeSetupBleField(state, SetupBleField::WIFI_SSID, "net", 3U) ==
                SetupBleWriteResult::OK);
    setSetupBleStatus(state, SETUP_BLE_STATUS_PENDING_APPLY);

    resetSetupBleState(state);

    ASSERT_STREQ(readSetupBleField(state, SetupBleField::WIFI_SSID), "");
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::STATUS), SETUP_BLE_STATUS_READY);
    for (size_t i = 0U; i < SETUP_BLE_FIELD_COUNT; i++)
    {
        ASSERT_FALSE(isSetupBleFieldWritten(state, static_cast<SetupBleField>(i)));
    }
}

TEST(full_fields_do_not_touch_each_other)
{
    SetupBleState state = freshState();
    char values[SETUP_BLE_FIELD_COUNT][SETUP_BLE_MAX_VALUE_LEN + 1U] = {};
    for (size_t i = 0U; i < SETUP_BLE_FIELD_COUNT; i++)
    {
        const SetupBleField field = static_cast<SetupBleField>(i);
        std::memset(values[i], static_cast<int>('a' + i), maxSetupBleFieldLength(field));
        if (field != SetupBleField::STATUS)
        {
            ASSERT_TRUE(writeSetupBleField(state, field, values[i], std::strlen(values[i])) ==
                        SetupBleWriteResult::OK);
        }
    }
    std::memset(values[static_cast<size_t>(SetupBleField::STATUS)], 's', SETUP_BLE_STATUS_LEN - 1U);
    setSetupBleStatus(state, values[static_cast<size_t>(SetupBleField::STATUS)]);

    for (size_t i = 0U; i < SETUP_BLE_FIELD_COUNT; i++)
    {
        const SetupBleField field = static_cast<SetupBleField>(i);
        ASSERT_STREQ(readSetupBleField(state, field), values[i]);
        ASSERT_EQ(isSetupBleFieldWritten(state, field), field != SetupBleField::STATUS);
    }

    clearSetupBleWritten(state);
    ASSERT_FALSE(isSetupBleFieldWritten(state, SetupBleField::COMMAND));
    ASSERT_STREQ(readSetupBleField(state, SetupBleField::COMMAND),
                 values[static_cast<size_t>(SetupBleField::COMMAND)]);
}

TEST(status_string_is_bounded)
{
    SetupBleState state = freshState();
    char oversized[SETUP_BLE_STATUS_LEN + 32U] = {};
    fillAscii(oversized, sizeof(oversized) - 1U);

    setSetupBleStatus(state, oversized);
    ASSERT_EQ(std::strlen(readSetupBleField(state, SetupBleField::STATUS)),
              SETUP_BLE_STATUS_LEN - 1U);
}

// ===== commands =====

TEST(command_verbs_match_upstream)
{
    ASSERT_TRUE(parseSetupBleCommand("APPLY") == SetupBleCommand::APPLY);
    ASSERT_TRUE(parseSetupBleCommand("RESTART") == SetupBleCommand::RESTART);
    ASSERT_TRUE(parseSetupBleCommand("STATUS") == SetupBleCommand::STATUS);
    ASSERT_TRUE(parseSetupBleCommand("apply") == SetupBleCommand::UNKNOWN);
    ASSERT_TRUE(parseSetupBleCommand("") == SetupBleCommand::UNKNOWN);
    ASSERT_TRUE(parseSetupBleCommand(nullptr) == SetupBleCommand::UNKNOWN);
}

// ===== pool URL split =====

TEST(split_pool_url_extracts_host_port_and_tls)
{
    PoolEndpoint endpoint = {};
    ASSERT_TRUE(splitPoolUrl("stratum+tcp://pool.powermining.io:3333", endpoint));
    ASSERT_STREQ(endpoint.host, "pool.powermining.io");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(3333));
    ASSERT_FALSE(endpoint.use_tls);

    ASSERT_TRUE(splitPoolUrl("stratum+ssl://secure.example.com:443", endpoint));
    ASSERT_STREQ(endpoint.host, "secure.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(443));
    ASSERT_TRUE(endpoint.use_tls);

    ASSERT_TRUE(splitPoolUrl("stratum+tls://secure.example.com:443", endpoint));
    ASSERT_TRUE(endpoint.use_tls);
}

TEST(split_pool_url_rejects_empty_and_malformed)
{
    PoolEndpoint endpoint = {};
    ASSERT_FALSE(splitPoolUrl("", endpoint));
    ASSERT_FALSE(splitPoolUrl(nullptr, endpoint));
    ASSERT_FALSE(splitPoolUrl("http://example.com:80", endpoint));
}

// ===== pool URL write folding (upstream setup_ble_apply_pool_url) =====

static PoolEndpoint baseEndpoint()
{
    PoolEndpoint endpoint = {};
    PMHelpers::copyBounded(endpoint.host, sizeof(endpoint.host), "old.example.com");
    endpoint.port = 3333U;
    endpoint.use_tls = false;
    return endpoint;
}

TEST(apply_pool_url_bare_host_keeps_existing_port_and_tls)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_TRUE(applyPoolUrlWrite("new.example.com", false, endpoint));
    ASSERT_STREQ(endpoint.host, "new.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(3333));
    ASSERT_FALSE(endpoint.use_tls);
}

TEST(apply_pool_url_embedded_port_is_adopted)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_TRUE(applyPoolUrlWrite("new.example.com:21496", false, endpoint));
    ASSERT_STREQ(endpoint.host, "new.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(21496));
}

TEST(explicit_pool_port_beats_embedded_port)
{
    PoolEndpoint endpoint = baseEndpoint();
    // port_explicit=true means the client also wrote the pool port
    // characteristic, which upstream lets win.
    ASSERT_TRUE(applyPoolUrlWrite("new.example.com:21496", true, endpoint));
    ASSERT_STREQ(endpoint.host, "new.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(3333));
}

TEST(apply_pool_url_scheme_drives_tls)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_TRUE(applyPoolUrlWrite("stratum+ssl://secure.example.com", false, endpoint));
    ASSERT_TRUE(endpoint.use_tls);

    ASSERT_TRUE(applyPoolUrlWrite("stratum+tls://secure.example.com", false, endpoint));
    ASSERT_TRUE(endpoint.use_tls);

    ASSERT_TRUE(applyPoolUrlWrite("stratum+tcp://plain.example.com", false, endpoint));
    ASSERT_FALSE(endpoint.use_tls);
}

TEST(apply_pool_url_scheme_match_is_case_insensitive)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_TRUE(applyPoolUrlWrite("STRATUM+SSL://secure.example.com:443", false, endpoint));
    ASSERT_STREQ(endpoint.host, "secure.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(443));
    ASSERT_TRUE(endpoint.use_tls);
}

TEST(apply_pool_url_drops_path_suffix)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_TRUE(applyPoolUrlWrite("stratum+tcp://pool.example.com:3333/worker", false, endpoint));
    ASSERT_STREQ(endpoint.host, "pool.example.com");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(3333));
}

TEST(apply_pool_url_rejects_empty_host)
{
    PoolEndpoint endpoint = baseEndpoint();
    ASSERT_FALSE(applyPoolUrlWrite("", false, endpoint));
    ASSERT_FALSE(applyPoolUrlWrite("stratum+tcp://", false, endpoint));
    ASSERT_FALSE(applyPoolUrlWrite(nullptr, false, endpoint));
}

TEST(apply_pool_url_ignores_non_numeric_port_suffix)
{
    PoolEndpoint endpoint = baseEndpoint();
    // Not a port, so it stays part of the host and the existing port survives.
    ASSERT_TRUE(applyPoolUrlWrite("pool.example.com:abc", false, endpoint));
    ASSERT_STREQ(endpoint.host, "pool.example.com:abc");
    ASSERT_EQ(endpoint.port, static_cast<uint16_t>(3333));
}

// ===== pool URL compose =====

TEST(compose_pool_url_renders_scheme_host_and_port)
{
    PoolEndpoint endpoint = {};
    PMHelpers::copyBounded(endpoint.host, sizeof(endpoint.host), "pool.example.com");
    endpoint.port = 3333U;
    endpoint.use_tls = false;

    char out[128] = {};
    ASSERT_TRUE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "stratum+tcp://pool.example.com:3333");

    endpoint.use_tls = true;
    ASSERT_TRUE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "stratum+ssl://pool.example.com:3333");
}

TEST(compose_pool_url_rejects_missing_host_or_port)
{
    PoolEndpoint endpoint = {};
    char out[128] = {};

    endpoint.port = 3333U;
    ASSERT_FALSE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "");

    PMHelpers::copyBounded(endpoint.host, sizeof(endpoint.host), "pool.example.com");
    endpoint.port = 0U;
    ASSERT_FALSE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "");
}

TEST(compose_pool_url_rejects_undersized_buffer)
{
    PoolEndpoint endpoint = {};
    PMHelpers::copyBounded(endpoint.host, sizeof(endpoint.host), "pool.example.com");
    endpoint.port = 3333U;

    char out[8] = {};
    ASSERT_FALSE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "");
}

// ===== round trip =====

TEST(round_trip_preserves_an_unchanged_pool_url)
{
    // What a client that reads the fields and writes them straight back sees.
    const char *stored = "stratum+ssl://secure.example.com:443";

    PoolEndpoint endpoint = {};
    ASSERT_TRUE(splitPoolUrl(stored, endpoint));

    // The BLE contract exposes the bare host, so a naive write-back carries no
    // scheme; the stored TLS setting must survive that.
    char host_readback[SETUP_BLE_MAX_POOL_URL_LEN + 1U] = {};
    PMHelpers::copyBounded(host_readback, sizeof(host_readback), endpoint.host);
    ASSERT_TRUE(applyPoolUrlWrite(host_readback, true, endpoint));

    char out[128] = {};
    ASSERT_TRUE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, stored);
}

TEST(round_trip_applies_a_changed_host_and_port)
{
    PoolEndpoint endpoint = {};
    ASSERT_TRUE(splitPoolUrl("stratum+tcp://old.example.com:3333", endpoint));
    ASSERT_TRUE(applyPoolUrlWrite("new.example.com", true, endpoint));
    endpoint.port = 21496U;

    char out[128] = {};
    ASSERT_TRUE(composePoolUrl(endpoint, out, sizeof(out)));
    ASSERT_STREQ(out, "stratum+tcp://new.example.com:21496");

    // And the result is something the rest of the firmware accepts.
    PoolEndpoint reparsed = {};
    ASSERT_TRUE(splitPoolUrl(out, reparsed));
    ASSERT_STREQ(reparsed.host, "new.example.com");
    ASSERT_EQ(reparsed.port, static_cast<uint16_t>(21496));
    ASSERT_FALSE(reparsed.use_tls);
}

// ===== buildPoolUrlFromState (the whole APPLY-time pool translation) =====

static void stage(SetupBleState &state, SetupBleField field, const char *value)
{
    ASSERT_TRUE(writeSetupBleField(state, field, value, std::strlen(value)) ==
                SetupBleWriteResult::OK);
}

TEST(build_pool_url_is_not_requested_without_pool_writes)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::WIFI_SSID, "somenet");

    char out[128] = {"seed"};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://a.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::NOT_REQUESTED);
    ASSERT_STREQ(out, "");
}

TEST(build_pool_url_host_only_write_keeps_stored_port_and_tls)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "new.example.com");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+ssl://old.example.com:443", out,
                                      sizeof(out)) == PoolUrlBuildResult::OK);
    ASSERT_STREQ(out, "stratum+ssl://new.example.com:443");
}

TEST(build_pool_url_port_only_write_keeps_stored_host_and_tls)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_PORT, "21496");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::OK);
    ASSERT_STREQ(out, "stratum+tcp://old.example.com:21496");
}

TEST(build_pool_url_explicit_port_wins_over_embedded_port)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "new.example.com:1111");
    stage(state, SetupBleField::POOL_PORT, "2222");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::OK);
    ASSERT_STREQ(out, "stratum+tcp://new.example.com:2222");
}

TEST(build_pool_url_scheme_write_switches_tls)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "stratum+ssl://secure.example.com:443");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::OK);
    ASSERT_STREQ(out, "stratum+ssl://secure.example.com:443");
}

TEST(build_pool_url_reports_invalid_port)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_PORT, "abcd");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::INVALID_PORT);
}

TEST(build_pool_url_reports_zero_port_as_a_port_problem)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_PORT, "0");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::INVALID_PORT);
}

TEST(build_pool_url_reports_invalid_url)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "stratum+tcp://");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::INVALID_URL);
}

TEST(build_pool_url_rejects_host_the_firmware_validator_would_refuse)
{
    SetupBleState state = freshState();
    // Whitespace never survives PMCore::parseAndValidateStratumUrl.
    stage(state, SetupBleField::POOL_URL, "bad host.example.com");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "stratum+tcp://old.example.com:3333", out,
                                      sizeof(out)) == PoolUrlBuildResult::INVALID_URL);
    ASSERT_STREQ(out, "");
}

TEST(build_pool_url_works_from_an_unset_stored_url)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "pool.example.com:3333");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "", out, sizeof(out)) == PoolUrlBuildResult::OK);
    ASSERT_STREQ(out, "stratum+tcp://pool.example.com:3333");
}

TEST(build_pool_url_needs_a_port_when_nothing_is_stored)
{
    SetupBleState state = freshState();
    stage(state, SetupBleField::POOL_URL, "pool.example.com");

    char out[128] = {};
    ASSERT_TRUE(buildPoolUrlFromState(state, "", out, sizeof(out)) ==
                PoolUrlBuildResult::INVALID_PORT);
}

// ===== Wi-Fi scan extension =====

static SetupBleScanEntry scanEntry(const char *ssid, int8_t rssi, uint8_t auth, uint8_t channel)
{
    SetupBleScanEntry entry = {};
    entry.ssid = ssid;
    entry.rssi = rssi;
    entry.auth_mode = auth;
    entry.channel = channel;
    return entry;
}

TEST(scan_control_reports_state_count_and_age)
{
    char line[SETUP_BLE_SCAN_CONTROL_LEN] = {};
    ASSERT_TRUE(formatSetupBleScanControl(SetupBleScanState::DONE, 7U, 12999U, line, sizeof(line)));
    ASSERT_STREQ(line, "DONE,7,12");

    ASSERT_TRUE(formatSetupBleScanControl(SetupBleScanState::SCANNING, 3U, 0U, line, sizeof(line)));
    ASSERT_STREQ(line, "SCANNING,3,0");

    ASSERT_TRUE(
        formatSetupBleScanControl(SetupBleScanState::THROTTLED, 16U, 4000U, line, sizeof(line)));
    ASSERT_STREQ(line, "THROTTLED,16,4");
}

TEST(scan_control_renders_missing_age_as_dash)
{
    char line[SETUP_BLE_SCAN_CONTROL_LEN] = {};
    ASSERT_TRUE(formatSetupBleScanControl(SetupBleScanState::IDLE, 0U, UINT32_MAX, line,
                                          sizeof(line)));
    ASSERT_STREQ(line, "IDLE,0,-");

    ASSERT_TRUE(formatSetupBleScanControl(SetupBleScanState::UNAVAILABLE, 0U, UINT32_MAX, line,
                                          sizeof(line)));
    ASSERT_STREQ(line, "UNAVAILABLE,0,-");
}

TEST(scan_control_longest_line_fits)
{
    char line[SETUP_BLE_SCAN_CONTROL_LEN] = {};
    ASSERT_TRUE(formatSetupBleScanControl(SetupBleScanState::UNAVAILABLE, 16U, UINT32_MAX - 1U,
                                          line, sizeof(line)));
    ASSERT_STREQ(line, "UNAVAILABLE,16,4294967");
}

TEST(scan_page_renders_entries_in_order)
{
    const SetupBleScanEntry entries[] = {
        scanEntry("HomeNet", -42, 3, 6),
        scanEntry("Cafe", -71, 0, 11),
    };
    char page[SETUP_BLE_SCAN_PAGE_MAX + 1U] = {};
    const size_t len = buildSetupBleScanPage(entries, 2U, 0U, page, sizeof(page));
    ASSERT_STREQ(page, "-42,3,6,HomeNet\n-71,0,11,Cafe");
    ASSERT_EQ(len, std::strlen(page));
}

TEST(scan_page_keeps_commas_in_ssid_after_the_third_field)
{
    const SetupBleScanEntry entries[] = {scanEntry("a,b,,c", -50, 4, 1)};
    char page[SETUP_BLE_SCAN_PAGE_MAX + 1U] = {};
    (void)buildSetupBleScanPage(entries, 1U, 0U, page, sizeof(page));

    // Split on the first three commas only, as a client does.
    const char *cursor = page;
    for (int field = 0; field < 3; field++)
    {
        cursor = std::strchr(cursor, ',');
        ASSERT_TRUE(cursor != nullptr);
        cursor++;
    }
    ASSERT_STREQ(cursor, "a,b,,c");
}

TEST(scan_page_skips_hidden_and_line_breaking_ssids)
{
    const SetupBleScanEntry entries[] = {
        scanEntry("", -30, 3, 1),
        scanEntry("One", -40, 3, 1),
        scanEntry("Bad\nName", -45, 3, 1),
        scanEntry("Also\rBad", -46, 3, 1),
        scanEntry(nullptr, -47, 3, 1),
        scanEntry("Two", -50, 3, 1),
    };
    ASSERT_EQ(countVisibleSetupBleScanEntries(entries, 6U), static_cast<size_t>(2));

    char page[SETUP_BLE_SCAN_PAGE_MAX + 1U] = {};
    (void)buildSetupBleScanPage(entries, 6U, 0U, page, sizeof(page));
    ASSERT_STREQ(page, "-40,3,1,One\n-50,3,1,Two");

    // The index counts visible entries only, matching the advertised count.
    (void)buildSetupBleScanPage(entries, 6U, 1U, page, sizeof(page));
    ASSERT_STREQ(page, "-50,3,1,Two");
}

TEST(scan_page_index_past_the_end_reads_empty)
{
    const SetupBleScanEntry entries[] = {scanEntry("One", -40, 3, 1)};
    char page[SETUP_BLE_SCAN_PAGE_MAX + 1U] = {};
    ASSERT_EQ(buildSetupBleScanPage(entries, 1U, 1U, page, sizeof(page)), static_cast<size_t>(0));
    ASSERT_STREQ(page, "");
    ASSERT_EQ(buildSetupBleScanPage(entries, 1U, 255U, page, sizeof(page)),
              static_cast<size_t>(0));
    ASSERT_EQ(buildSetupBleScanPage(entries, 0U, 0U, page, sizeof(page)), static_cast<size_t>(0));
}

TEST(scan_page_caps_at_480_bytes_with_whole_lines_and_pages_through_all)
{
    // 16 worst-case entries: 32-byte SSIDs, three-digit fields.
    static char ssids[16][33] = {};
    SetupBleScanEntry entries[16] = {};
    for (size_t i = 0U; i < 16U; i++)
    {
        fillAscii(ssids[i], 32U);
        ssids[i][0] = static_cast<char>('A' + static_cast<char>(i));
        entries[i] = scanEntry(ssids[i], -100, 7, 165);
    }

    // A buffer larger than the cap must still stop at 480.
    char page[1024] = {};
    size_t index = 0U;
    size_t lines_total = 0U;
    size_t pages = 0U;
    while (true)
    {
        const size_t len = buildSetupBleScanPage(entries, 16U, index, page, sizeof(page));
        if (len == 0U)
        {
            break;
        }
        ASSERT_TRUE(len <= SETUP_BLE_SCAN_PAGE_MAX);
        ASSERT_EQ(len, std::strlen(page));

        // Every line is whole and starts with the expected entry.
        size_t lines = 0U;
        const char *line = page;
        while (line != nullptr)
        {
            const char *comma = line;
            for (int field = 0; field < 3; field++)
            {
                comma = std::strchr(comma, ',');
                ASSERT_TRUE(comma != nullptr);
                comma++;
            }
            ASSERT_EQ(std::strncmp(comma, ssids[index + lines], 32U), 0);
            lines++;
            line = std::strchr(line, '\n');
            if (line != nullptr)
            {
                line++;
            }
        }
        index += lines;
        lines_total += lines;
        pages++;
    }
    ASSERT_EQ(lines_total, static_cast<size_t>(16));
    ASSERT_EQ(pages, static_cast<size_t>(2));
}

TEST(scan_command_accepts_only_the_exact_verb)
{
    ASSERT_TRUE(parseSetupBleScanCommand("SCAN", 4U));
    ASSERT_FALSE(parseSetupBleScanCommand("scan", 4U));
    ASSERT_FALSE(parseSetupBleScanCommand("SCAN\n", 5U));
    ASSERT_FALSE(parseSetupBleScanCommand("SCA", 3U));
    ASSERT_FALSE(parseSetupBleScanCommand("", 0U));
    ASSERT_FALSE(parseSetupBleScanCommand(nullptr, 4U));
}

PM_HOST_TEST_MAIN()
