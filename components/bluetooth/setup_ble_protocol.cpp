// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_ble_protocol.cpp
 * @brief Transport-independent state machine for the BLE setup service
 *
 * Based on ESP-Miner's main/setup_ble.c by WantClue (https://github.com/bitaxeorg/ESP-Miner, pull
 * request #1827, GPL-3.0), rewritten in C++ and extended. See THIRD_PARTY_NOTICES.md section 6.1.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bluetooth/setup_ble_protocol.h"

#include "core/input_validation.h"
#include "helpers/format/bounded_copy.h"

#include <cstdio>
#include <cstring>

namespace PMBluetooth
{

namespace
{

/// Every supported scheme prefix is the same length, which keeps the stripping
/// logic below a single subtraction.
constexpr size_t SCHEME_PREFIX_LEN = 14U;

char toLowerAscii(char value)
{
    return ((value >= 'A') && (value <= 'Z')) ? static_cast<char>(value + ('a' - 'A')) : value;
}

/**
 * @brief ASCII case-insensitive prefix test.
 *
 * Hand-rolled rather than strncasecmp so the host test build does not depend on
 * a POSIX-only symbol.
 */
bool startsWithIgnoreCase(const char *value, const char *prefix)
{
    size_t index = 0U;
    while (prefix[index] != '\0')
    {
        if (toLowerAscii(value[index]) != toLowerAscii(prefix[index]))
        {
            return false;
        }
        index++;
    }
    return true;
}

/// The field's bit in SetupBleState::written.
uint16_t writtenBit(SetupBleField field)
{
    return static_cast<uint16_t>(1UL << static_cast<unsigned>(field));
}

} // namespace

void resetSetupBleState(SetupBleState &state)
{
    std::memset(state.text, 0, sizeof(state.text));
    clearSetupBleWritten(state);
    setSetupBleStatus(state, SETUP_BLE_STATUS_READY);
}

SetupBleText setupBleText(SetupBleState &state, SetupBleField field)
{
    return {&state.text[setupBleFieldOffset(field)],
            SETUP_BLE_FIELD_BYTES[static_cast<size_t>(field)]};
}

bool isSetupBleFieldWritten(const SetupBleState &state, SetupBleField field)
{
    return (state.written & writtenBit(field)) != 0U;
}

void clearSetupBleWritten(SetupBleState &state)
{
    state.written = 0U;
}

size_t maxSetupBleFieldLength(SetupBleField field)
{
    // Clients can read the status and be notified of it, never write it.
    if ((field >= SetupBleField::COUNT) || (field == SetupBleField::STATUS))
    {
        return 0U;
    }
    return SETUP_BLE_FIELD_BYTES[static_cast<size_t>(field)] - 1U;
}

const char *readSetupBleField(const SetupBleState &state, SetupBleField field)
{
    return (field < SetupBleField::COUNT) ? &state.text[setupBleFieldOffset(field)] : "";
}

SetupBleWriteResult writeSetupBleField(SetupBleState &state, SetupBleField field,
                                       const char *value, size_t len)
{
    const size_t max_len = maxSetupBleFieldLength(field);
    if (max_len == 0U)
    {
        return SetupBleWriteResult::NOT_PERMITTED;
    }

    if ((value == nullptr) || (len > max_len))
    {
        return SetupBleWriteResult::INVALID_LENGTH;
    }

    const SetupBleText text = setupBleText(state, field);
    std::memcpy(text.data, value, len);
    text.data[len] = '\0';
    state.written = static_cast<uint16_t>(state.written | writtenBit(field));
    return SetupBleWriteResult::OK;
}

void setSetupBleStatus(SetupBleState &state, const char *status)
{
    const SetupBleText text = setupBleText(state, SetupBleField::STATUS);
    PMHelpers::copyBounded(text.data, text.size, status);
}

SetupBleCommand parseSetupBleCommand(const char *command)
{
    if (command == nullptr)
    {
        return SetupBleCommand::UNKNOWN;
    }
    if (std::strcmp(command, "APPLY") == 0)
    {
        return SetupBleCommand::APPLY;
    }
    if (std::strcmp(command, "RESTART") == 0)
    {
        return SetupBleCommand::RESTART;
    }
    if (std::strcmp(command, "STATUS") == 0)
    {
        return SetupBleCommand::STATUS;
    }
    return SetupBleCommand::UNKNOWN;
}

bool splitPoolUrl(const char *stored_url, PoolEndpoint &out)
{
    out.host[0] = '\0';
    out.port = 0U;
    out.use_tls = false;

    if ((stored_url == nullptr) || (stored_url[0] == '\0'))
    {
        return false;
    }

    return PMCore::parseAndValidateStratumUrl(stored_url, out.host, sizeof(out.host), &out.port,
                                              &out.use_tls);
}

bool applyPoolUrlWrite(const char *written_value, bool port_explicit, PoolEndpoint &endpoint)
{
    if (written_value == nullptr)
    {
        return false;
    }

    const char *host = written_value;
    if (startsWithIgnoreCase(host, SETUP_BLE_SCHEME_TCP))
    {
        host += SCHEME_PREFIX_LEN;
        endpoint.use_tls = false;
    }
    else if (startsWithIgnoreCase(host, SETUP_BLE_SCHEME_TLS) ||
             startsWithIgnoreCase(host, SETUP_BLE_SCHEME_SSL))
    {
        host += SCHEME_PREFIX_LEN;
        endpoint.use_tls = true;
    }

    char normalized[SETUP_BLE_MAX_POOL_URL_LEN + 1U];
    PMHelpers::copyBounded(normalized, sizeof(normalized), host);

    char *path = std::strchr(normalized, '/');
    if (path != nullptr)
    {
        *path = '\0';
    }

    char *port_start = std::strrchr(normalized, ':');
    if (port_start != nullptr)
    {
        uint16_t parsed_port = 0U;
        if (PMCore::parsePortNumber(port_start + 1, &parsed_port))
        {
            *port_start = '\0';
            if (!port_explicit)
            {
                endpoint.port = parsed_port;
            }
        }
    }

    if (normalized[0] == '\0')
    {
        return false;
    }

    PMHelpers::copyBounded(endpoint.host, sizeof(endpoint.host), normalized);
    return true;
}

bool composePoolUrl(const PoolEndpoint &endpoint, char *out, size_t out_size)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return false;
    }

    out[0] = '\0';

    // PM-Miner hands the parsed port straight to the socket, so a portless URL
    // is not usable here even though the validator tolerates one.
    if ((endpoint.host[0] == '\0') || (endpoint.port == 0U))
    {
        return false;
    }

    const char *scheme = endpoint.use_tls ? SETUP_BLE_SCHEME_SSL : SETUP_BLE_SCHEME_TCP;
    const int written = std::snprintf(out, out_size, "%s%s:%u", scheme, endpoint.host,
                                      static_cast<unsigned>(endpoint.port));

    if ((written < 0) || (static_cast<size_t>(written) >= out_size))
    {
        out[0] = '\0';
        return false;
    }

    return true;
}

PoolUrlBuildResult buildPoolUrlFromState(const SetupBleState &state, const char *stored_url,
                                         char *out, size_t out_size)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return PoolUrlBuildResult::INVALID_URL;
    }

    out[0] = '\0';

    const bool url_written = isSetupBleFieldWritten(state, SetupBleField::POOL_URL);
    const bool port_written = isSetupBleFieldWritten(state, SetupBleField::POOL_PORT);
    if (!url_written && !port_written)
    {
        return PoolUrlBuildResult::NOT_REQUESTED;
    }

    // A missing or unparseable stored URL is not fatal as long as the client
    // supplied enough to rebuild one.
    PoolEndpoint endpoint = {};
    (void)splitPoolUrl(stored_url, endpoint);

    if (url_written && !applyPoolUrlWrite(readSetupBleField(state, SetupBleField::POOL_URL),
                                          port_written, endpoint))
    {
        return PoolUrlBuildResult::INVALID_URL;
    }

    if (port_written)
    {
        uint16_t staged_port = 0U;
        if (!PMCore::parsePortNumber(readSetupBleField(state, SetupBleField::POOL_PORT),
                                     &staged_port))
        {
            return PoolUrlBuildResult::INVALID_PORT;
        }
        endpoint.port = staged_port;
    }

    if (endpoint.host[0] == '\0')
    {
        return PoolUrlBuildResult::INVALID_URL;
    }

    // composePoolUrl() rejects a zero port too, but reporting it as a port
    // problem rather than a URL problem is the more useful status for a client.
    if (endpoint.port == 0U)
    {
        return PoolUrlBuildResult::INVALID_PORT;
    }

    if (!composePoolUrl(endpoint, out, out_size))
    {
        return PoolUrlBuildResult::INVALID_URL;
    }

    // Final gate through the validator the rest of the firmware uses.
    char check_host[SETUP_BLE_MAX_POOL_URL_LEN + 1U] = {};
    uint16_t check_port = 0U;
    bool check_tls = false;
    if (!PMCore::parseAndValidateStratumUrl(out, check_host, sizeof(check_host), &check_port,
                                            &check_tls))
    {
        out[0] = '\0';
        return PoolUrlBuildResult::INVALID_URL;
    }

    return PoolUrlBuildResult::OK;
}

namespace
{

/// Longest SSID the scan cache holds (802.11 limit).
constexpr size_t SCAN_SSID_MAX_LEN = 32U;

/// "-128,255,255," plus a 32-byte SSID, rounded up.
constexpr size_t SCAN_LINE_MAX_LEN = 64U;

const char *scanStateName(SetupBleScanState state)
{
    switch (state)
    {
        case SetupBleScanState::SCANNING:
            return "SCANNING";
        case SetupBleScanState::DONE:
            return "DONE";
        case SetupBleScanState::THROTTLED:
            return "THROTTLED";
        case SetupBleScanState::UNAVAILABLE:
            return "UNAVAILABLE";
        default:
            return "IDLE";
    }
}

/// Length of a scan SSID, bounded so an unterminated buffer is never overrun.
size_t scanSsidLength(const char *ssid)
{
    size_t length = 0U;
    while ((length < SCAN_SSID_MAX_LEN) && (ssid[length] != '\0'))
    {
        length++;
    }
    return length;
}

} // namespace

bool isSetupBleScanEntryVisible(const SetupBleScanEntry &entry)
{
    if ((entry.ssid == nullptr) || (entry.ssid[0] == '\0'))
    {
        return false;
    }

    const size_t length = scanSsidLength(entry.ssid);
    for (size_t index = 0U; index < length; index++)
    {
        if ((entry.ssid[index] == '\n') || (entry.ssid[index] == '\r'))
        {
            return false;
        }
    }
    return true;
}

size_t countVisibleSetupBleScanEntries(const SetupBleScanEntry *entries, size_t count)
{
    if (entries == nullptr)
    {
        return 0U;
    }

    size_t visible = 0U;
    for (size_t index = 0U; index < count; index++)
    {
        if (isSetupBleScanEntryVisible(entries[index]))
        {
            visible++;
        }
    }
    return visible;
}

bool formatSetupBleScanControl(SetupBleScanState state, size_t count, uint32_t age_ms, char *out,
                               size_t out_size)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return false;
    }

    int written = 0;
    if (age_ms == UINT32_MAX)
    {
        written = std::snprintf(out, out_size, "%s,%u,-", scanStateName(state),
                                static_cast<unsigned>(count));
    }
    else
    {
        written = std::snprintf(out, out_size, "%s,%u,%lu", scanStateName(state),
                                static_cast<unsigned>(count),
                                static_cast<unsigned long>(age_ms / 1000U));
    }

    if ((written < 0) || (static_cast<size_t>(written) >= out_size))
    {
        out[0] = '\0';
        return false;
    }
    return true;
}

size_t buildSetupBleScanPage(const SetupBleScanEntry *entries, size_t count, size_t start_index,
                             char *out, size_t out_size)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return 0U;
    }

    out[0] = '\0';
    if (entries == nullptr)
    {
        return 0U;
    }

    const size_t limit = ((out_size - 1U) < SETUP_BLE_SCAN_PAGE_MAX) ? (out_size - 1U)
                                                                     : SETUP_BLE_SCAN_PAGE_MAX;
    size_t used = 0U;
    size_t visible_index = 0U;

    for (size_t index = 0U; index < count; index++)
    {
        const SetupBleScanEntry &entry = entries[index];
        if (!isSetupBleScanEntryVisible(entry))
        {
            continue;
        }
        if (visible_index < start_index)
        {
            visible_index++;
            continue;
        }

        char line[SCAN_LINE_MAX_LEN] = {};
        const int prefix_len =
            std::snprintf(line, sizeof(line), "%s%d,%u,%u,", (used > 0U) ? "\n" : "",
                          static_cast<int>(entry.rssi), static_cast<unsigned>(entry.auth_mode),
                          static_cast<unsigned>(entry.channel));
        if ((prefix_len < 0) || (static_cast<size_t>(prefix_len) >= sizeof(line)))
        {
            break;
        }

        const size_t ssid_len = scanSsidLength(entry.ssid);
        const size_t line_len = static_cast<size_t>(prefix_len) + ssid_len;
        if ((used + line_len) > limit)
        {
            break;
        }

        // SSIDs are raw bytes (any UTF-8); copied as-is, never interpreted.
        std::memcpy(&out[used], line, static_cast<size_t>(prefix_len));
        std::memcpy(&out[used + static_cast<size_t>(prefix_len)], entry.ssid, ssid_len);
        used += line_len;
        visible_index++;
    }

    out[used] = '\0';
    return used;
}

bool parseSetupBleScanCommand(const char *value, size_t len)
{
    const size_t verb_len = std::strlen(SETUP_BLE_SCAN_VERB);
    return (value != nullptr) && (len == verb_len) &&
           (std::memcmp(value, SETUP_BLE_SCAN_VERB, verb_len) == 0);
}

} // namespace PMBluetooth
