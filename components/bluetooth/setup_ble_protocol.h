// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_ble_protocol.h
 * @brief Transport-independent state machine for the BLE setup service
 *
 * This translation unit deliberately depends on neither NimBLE nor
 * ConfigManager so the wire semantics can be exercised by host unit tests
 * (see test/test_setup_ble_protocol.cpp). The NimBLE glue and the NVS
 * persistence live in setup_ble_service.cpp.
 *
 * The field set, length limits, status strings and command verbs replicate
 * ESP-Miner main/setup_ble.c (upstream PR #1827) byte for byte, so an
 * application written against an ESP-Miner device provisions a PM-Miner
 * device unchanged.
 *
 * Based on ESP-Miner's main/setup_ble.c by WantClue (https://github.com/bitaxeorg/ESP-Miner, pull
 * request #1827, GPL-3.0), rewritten in C++ and extended. See THIRD_PARTY_NOTICES.md section 6.1.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMBluetooth
{

/// Maximum value lengths, per upstream setup_ble.c. NUL is not transferred.
static constexpr size_t SETUP_BLE_MAX_SSID_LEN = 32U;
static constexpr size_t SETUP_BLE_MAX_WIFI_PASSWORD_LEN = 64U;
static constexpr size_t SETUP_BLE_MAX_POOL_URL_LEN = 80U;
static constexpr size_t SETUP_BLE_MAX_POOL_USER_LEN = 80U;
static constexpr size_t SETUP_BLE_MAX_POOL_PASSWORD_LEN = 64U;
static constexpr size_t SETUP_BLE_MAX_POOL_PORT_LEN = 5U;
static constexpr size_t SETUP_BLE_MAX_COMMAND_LEN = 16U;
static constexpr size_t SETUP_BLE_STATUS_LEN = 64U;

/// Largest single value any characteristic accepts, used to size scratch buffers.
static constexpr size_t SETUP_BLE_MAX_VALUE_LEN = SETUP_BLE_MAX_POOL_URL_LEN;

/**
 * @brief Characteristic identity, in the order the GATT table declares them.
 *
 * The ordinal is the low nibble of the characteristic UUID
 * (beb5483e-36e1-4688-b7f5-ea07361b26a8 plus the ordinal).
 */
enum class SetupBleField : uint8_t
{
    WIFI_SSID = 0U,
    WIFI_PASSWORD,
    POOL_URL,
    POOL_PORT,
    POOL_USER,
    POOL_PASSWORD,
    STATUS,
    COMMAND,
    COUNT
};

static constexpr size_t SETUP_BLE_FIELD_COUNT = static_cast<size_t>(SetupBleField::COUNT);

/// Outcome of a characteristic write, mapped onto ATT error codes by the caller.
enum class SetupBleWriteResult : uint8_t
{
    OK = 0U,
    INVALID_LENGTH,
    NOT_PERMITTED
};

/// Command verbs accepted on the command characteristic.
enum class SetupBleCommand : uint8_t
{
    APPLY = 0U,
    RESTART,
    STATUS,
    UNKNOWN
};

/// Outcome of rebuilding the persisted pool URL from staged fields.
enum class PoolUrlBuildResult : uint8_t
{
    OK = 0U,
    /// No pool field was written, so the persisted URL is left alone.
    NOT_REQUESTED,
    INVALID_URL,
    INVALID_PORT
};

/// Status strings. The first six are upstream values; the trailing validation
/// errors follow the same ERROR_* convention. Status is an opaque string to
/// clients, so the additional values do not break compatibility.
static constexpr const char *SETUP_BLE_STATUS_READY = "READY";
static constexpr const char *SETUP_BLE_STATUS_PENDING_APPLY = "PENDING_APPLY";
static constexpr const char *SETUP_BLE_STATUS_APPLIED = "APPLIED_RESTART_REQUIRED";
static constexpr const char *SETUP_BLE_STATUS_RESTARTING = "RESTARTING";
static constexpr const char *SETUP_BLE_STATUS_ERR_POOL_PORT = "ERROR_INVALID_POOL_PORT";
static constexpr const char *SETUP_BLE_STATUS_ERR_UNKNOWN_CMD = "ERROR_UNKNOWN_COMMAND";
static constexpr const char *SETUP_BLE_STATUS_ERR_SSID = "ERROR_INVALID_SSID";
static constexpr const char *SETUP_BLE_STATUS_ERR_WIFI_PASSWORD = "ERROR_INVALID_WIFI_PASSWORD";
static constexpr const char *SETUP_BLE_STATUS_ERR_POOL_URL = "ERROR_INVALID_POOL_URL";
static constexpr const char *SETUP_BLE_STATUS_ERR_POOL_USER = "ERROR_INVALID_POOL_USER";
static constexpr const char *SETUP_BLE_STATUS_ERR_POOL_PASSWORD = "ERROR_INVALID_POOL_PASSWORD";
static constexpr const char *SETUP_BLE_STATUS_ERR_PERSIST = "ERROR_PERSIST_FAILED";

/// URL scheme prefixes emitted and accepted on the pool URL characteristic.
static constexpr const char *SETUP_BLE_SCHEME_TCP = "stratum+tcp://";
static constexpr const char *SETUP_BLE_SCHEME_SSL = "stratum+ssl://";
static constexpr const char *SETUP_BLE_SCHEME_TLS = "stratum+tls://";

/// Bytes each field takes in SetupBleState, NUL included, in SetupBleField order.
static constexpr size_t SETUP_BLE_FIELD_BYTES[SETUP_BLE_FIELD_COUNT] = {
    SETUP_BLE_MAX_SSID_LEN + 1U,
    SETUP_BLE_MAX_WIFI_PASSWORD_LEN + 1U,
    SETUP_BLE_MAX_POOL_URL_LEN + 1U,
    SETUP_BLE_MAX_POOL_PORT_LEN + 1U,
    SETUP_BLE_MAX_POOL_USER_LEN + 1U,
    SETUP_BLE_MAX_POOL_PASSWORD_LEN + 1U,
    SETUP_BLE_STATUS_LEN,
    SETUP_BLE_MAX_COMMAND_LEN + 1U,
};

/// Where a field starts in SetupBleState::text; for COUNT, the size of all of them.
constexpr size_t setupBleFieldOffset(SetupBleField field)
{
    size_t offset = 0U;
    for (size_t index = 0U; index < static_cast<size_t>(field); index++)
    {
        offset += SETUP_BLE_FIELD_BYTES[index];
    }
    return offset;
}

/**
 * @brief What the client reads and has written, until APPLY saves it.
 *
 * All fields share one block of text, laid out by SETUP_BLE_FIELD_BYTES. Go through the functions
 * below. APPLY saves only the fields whose bit is set in `written`.
 */
struct SetupBleState
{
    char text[setupBleFieldOffset(SetupBleField::COUNT)];
    uint16_t written;
};

/// The place of one field: a NUL-terminated string in a buffer of `size` bytes.
struct SetupBleText
{
    char *data;
    size_t size;
};

/// A pool endpoint in the split form the BLE contract exposes.
struct PoolEndpoint
{
    char host[SETUP_BLE_MAX_POOL_URL_LEN + 1U];
    uint16_t port;
    bool use_tls;
};

/**
 * @brief Clear every staged value and written mark and set status to READY.
 */
void resetSetupBleState(SetupBleState &state);

/**
 * @brief Where the device itself fills in a field; sets no written mark.
 *
 * @param field Any field but COUNT
 */
SetupBleText setupBleText(SetupBleState &state, SetupBleField field);

/// True when the client has written the field since the last reset or clearSetupBleWritten().
bool isSetupBleFieldWritten(const SetupBleState &state, SetupBleField field);

/// Forget which fields were written; their values stay.
void clearSetupBleWritten(SetupBleState &state);

/**
 * @brief Maximum accepted write length for a field, 0 for read-only fields.
 */
size_t maxSetupBleFieldLength(SetupBleField field);

/**
 * @brief Read the currently staged value of a field.
 *
 * @return Pointer to NUL-terminated storage inside the state, never nullptr
 */
const char *readSetupBleField(const SetupBleState &state, SetupBleField field);

/**
 * @brief Stage a characteristic write.
 *
 * Marks the field written on success. The caller reacts to a COMMAND write and
 * sets PENDING_APPLY on the others.
 *
 * @param state Staged configuration to update
 * @param field Target field
 * @param value Received bytes, not required to be NUL-terminated
 * @param len Number of received bytes
 */
SetupBleWriteResult writeSetupBleField(SetupBleState &state, SetupBleField field,
                                       const char *value, size_t len);

/**
 * @brief Replace the status string (no notification is sent from here).
 */
void setSetupBleStatus(SetupBleState &state, const char *status);

/**
 * @brief Classify a command verb.
 */
SetupBleCommand parseSetupBleCommand(const char *command);

/**
 * @brief Split a stored PM-Miner pool URL into the BLE-visible host and port.
 *
 * PM-Miner persists one flat stratum+tcp://host:port string where ESP-Miner
 * keeps host, port and TLS as separate JSON members, so the split happens here.
 *
 * @param stored_url Persisted pool URL
 * @param out Parsed endpoint on success
 * @return true when stored_url is a valid Stratum URL
 */
bool splitPoolUrl(const char *stored_url, PoolEndpoint &out);

/**
 * @brief Fold a pool URL characteristic write into an existing endpoint.
 *
 * Replicates upstream setup_ble_apply_pool_url(): a stratum+tcp:// prefix
 * clears TLS, stratum+tls:// and stratum+ssl:// set it, any /path suffix is
 * dropped, and a trailing :port sets the port unless the client wrote the pool
 * port characteristic explicitly.
 *
 * @param written_value Raw value staged on the pool URL characteristic
 * @param port_explicit true when the pool port characteristic was also written
 * @param endpoint Endpoint to update in place
 * @return true when a non-empty host survived normalization
 */
bool applyPoolUrlWrite(const char *written_value, bool port_explicit, PoolEndpoint &endpoint);

/**
 * @brief Render an endpoint back into a PM-Miner pool URL.
 *
 * @param endpoint Endpoint to render; a zero port is rejected because PM-Miner
 *                 passes the parsed port straight to the socket
 * @param out Destination buffer
 * @param out_size Destination capacity
 * @return true on success
 */
bool composePoolUrl(const PoolEndpoint &endpoint, char *out, size_t out_size);

/**
 * @brief Rebuild the persisted pool URL from the staged pool fields.
 *
 * Combines splitPoolUrl(), applyPoolUrlWrite() and composePoolUrl() with the
 * written marks, and validates the result through
 * PMCore::parseAndValidateStratumUrl() so BLE cannot persist something the pool
 * connect path would reject.
 *
 * @param state Staged configuration, read for pool_url / pool_port and flags
 * @param stored_url Currently persisted pool URL, supplies whatever the client
 *                   did not write; may be empty or unparseable
 * @param out Destination for the rebuilt URL, cleared when nothing is written
 * @param out_size Destination capacity
 * @return NOT_REQUESTED when neither pool url nor pool port was written
 */
PoolUrlBuildResult buildPoolUrlFromState(const SetupBleState &state, const char *stored_url,
                                         char *out, size_t out_size);

// ===== Wi-Fi scan extension (PM-specific; docs/PROVISIONING.md, Wi-Fi scan characteristics) =====
//
// Two characteristics outside upstream's UUID range let a client list visible
// networks. Nothing above this line changes, so an ESP-Miner client is unaffected.

/// Most bytes one SCAN_RESULT read returns. GATT allows 512 per attribute; 16
/// networks do not fit, so the client pages from a written index.
static constexpr size_t SETUP_BLE_SCAN_PAGE_MAX = 480U;

/// "UNAVAILABLE,16,4294967" plus NUL, rounded up.
static constexpr size_t SETUP_BLE_SCAN_CONTROL_LEN = 32U;

/// Verb written to SCAN_CONTROL to request a scan.
static constexpr const char *SETUP_BLE_SCAN_VERB = "SCAN";

/// State reported on SCAN_CONTROL.
enum class SetupBleScanState : uint8_t
{
    IDLE = 0U,   ///< no scan has completed this boot
    SCANNING,    ///< a scan runs; count is the previous result
    DONE,        ///< count entries available
    THROTTLED,   ///< the last SCAN request was refused; the cache still answers
    UNAVAILABLE  ///< Wi-Fi is down
};

/// One scan result as the protocol layer sees it. ssid points at a NUL-terminated
/// SSID owned by the caller.
struct SetupBleScanEntry
{
    const char *ssid;
    int8_t rssi;
    uint8_t auth_mode;
    uint8_t channel;
};

/**
 * @brief True when a scan entry can be sent.
 *
 * Hidden networks (empty SSID) would show as blank rows, and an SSID holding a
 * line break would break the newline-separated page, so both are left out.
 */
bool isSetupBleScanEntryVisible(const SetupBleScanEntry &entry);

/**
 * @brief Number of entries isSetupBleScanEntryVisible() accepts.
 */
size_t countVisibleSetupBleScanEntries(const SetupBleScanEntry *entries, size_t count);

/**
 * @brief Render the SCAN_CONTROL value "state,count,age_s".
 *
 * @param age_ms Age of the last completed scan; UINT32_MAX renders age_s as "-"
 * @return true when the line fit
 */
bool formatSetupBleScanControl(SetupBleScanState state, size_t count, uint32_t age_ms, char *out,
                               size_t out_size);

/**
 * @brief Render one SCAN_RESULT page.
 *
 * Writes whole "rssi,auth_mode,channel,ssid" lines separated by '\n', starting
 * at the start_index-th visible entry, and stops before a line that would push
 * the page past min(out_size - 1, SETUP_BLE_SCAN_PAGE_MAX). The SSID is last and
 * unescaped, so a client splits on the first three commas only. Output is
 * NUL-terminated.
 *
 * @return Bytes written, excluding the NUL; 0 when start_index is past the end
 */
size_t buildSetupBleScanPage(const SetupBleScanEntry *entries, size_t count, size_t start_index,
                             char *out, size_t out_size);

/**
 * @brief True when a SCAN_CONTROL write is exactly the SCAN verb.
 */
bool parseSetupBleScanCommand(const char *value, size_t len);

} // namespace PMBluetooth
