// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_messages.h
 * @brief Stratum V2 message identifiers and decoded message structures
 *
 * Covers the Common and Mining sub-protocols from the Stratum V2 specification,
 * chapters 5 and 8. The Job Declaration and Template Distribution protocols are
 * deliberately absent: both require a local Bitcoin node.
 *
 * Structures are plain data sized to what the ASIC work pipeline can accept, so
 * a job that would not fit is rejected at decode time rather than truncated.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "pool/sv2/sv2_types.h"

namespace PMPool
{
namespace Sv2
{

// ============================================================================
// Message type identifiers (specification chapter 8)
// ============================================================================

/// Common protocol messages
enum : uint8_t
{
    kMsgSetupConnection = 0x00U,
    kMsgSetupConnectionSuccess = 0x01U,
    kMsgSetupConnectionError = 0x02U,
    kMsgChannelEndpointChanged = 0x03U,
    kMsgReconnect = 0x04U,
};

/// Mining protocol messages
enum : uint8_t
{
    kMsgOpenStandardMiningChannel = 0x10U,
    kMsgOpenStandardMiningChannelSuccess = 0x11U,
    kMsgOpenMiningChannelError = 0x12U,
    kMsgOpenExtendedMiningChannel = 0x13U,
    kMsgOpenExtendedMiningChannelSuccess = 0x14U,
    kMsgNewMiningJob = 0x15U,
    kMsgUpdateChannel = 0x16U,
    kMsgUpdateChannelError = 0x17U,
    kMsgCloseChannel = 0x18U,
    kMsgSetExtranoncePrefix = 0x19U,
    kMsgSubmitSharesStandard = 0x1AU,
    kMsgSubmitSharesExtended = 0x1BU,
    kMsgSubmitSharesSuccess = 0x1CU,
    kMsgSubmitSharesError = 0x1DU,
    kMsgNewExtendedMiningJob = 0x1FU,
    kMsgSetNewPrevHash = 0x20U,
    kMsgSetTarget = 0x21U,
    kMsgSetCustomMiningJob = 0x22U,
    kMsgSetCustomMiningJobSuccess = 0x23U,
    kMsgSetCustomMiningJobError = 0x24U,
    kMsgSetGroupChannel = 0x25U,
};

// ============================================================================
// Protocol constants
// ============================================================================

/// Protocol identifier for the Mining protocol in SetupConnection
static constexpr uint8_t kProtocolMining = 0U;

/// The only protocol version this implementation speaks
static constexpr uint16_t kProtocolVersion = 2U;

/// SetupConnection.flags bits (client -> server)
enum : uint32_t
{
    kSetupFlagRequiresStandardJobs = 1UL << 0U,
    kSetupFlagRequiresWorkSelection = 1UL << 1U,
    kSetupFlagRequiresVersionRolling = 1UL << 2U,
};

/// SetupConnection.Success.flags bits (server -> client)
enum : uint32_t
{
    kSetupSuccessFlagRequiresFixedVersion = 1UL << 0U,
    kSetupSuccessFlagRequiresExtendedChannels = 1UL << 1U,
};

// ============================================================================
// Field size limits
// ============================================================================

/// Maximum endpoint hostname length carried in SetupConnection
static constexpr size_t kMaxHostLength = 128U;

/// Maximum user identity (worker name) length
static constexpr size_t kMaxIdentityLength = 128U;

/// Maximum device-information string length
static constexpr size_t kMaxDeviceInfoLength = 48U;

/// Maximum error-code string length retained from an error message
static constexpr size_t kMaxErrorCodeLength = 64U;

/// Maximum extranonce prefix the pool may assign
static constexpr size_t kMaxExtranoncePrefix = 32U;

/// Maximum rollable extranonce this device will accept
static constexpr size_t kMaxExtranonceSize = 32U;

/**
 * Coinbase and merkle-path limits.
 *
 * These fit PMPool::kMaxCoinbase1Size and PMAsic::kWorkMerkleBranchMax. A
 * job exceeding them cannot be turned into MiningWork, so the decoder rejects it
 * instead of producing work that hashes to garbage. Note the ASIC-side
 * kWorkCoinbasePrefixMax of 288 covers coinbase_tx_prefix *plus* the pool's
 * extranonce prefix, so the prefix limit here is the smaller 256.
 */
static constexpr size_t kMaxCoinbasePrefix = 256U;
static constexpr size_t kMaxCoinbaseSuffix = 256U;
static constexpr size_t kMaxMerklePath = 16U;

// ============================================================================
// Common protocol messages
// ============================================================================

/**
 * @brief SetupConnection (client -> server), message type 0x00
 */
struct SetupConnection
{
    uint8_t protocol;                        ///< 0 = Mining protocol
    uint16_t min_version;                    ///< Minimum supported version
    uint16_t max_version;                    ///< Maximum supported version
    uint32_t flags;                          ///< Requested optional features
    char endpoint_host[kMaxHostLength];      ///< Host the client connected to
    uint16_t endpoint_port;                  ///< Port the client connected to
    char vendor[kMaxDeviceInfoLength];       ///< Device vendor
    char hardware_version[kMaxDeviceInfoLength]; ///< Device hardware revision
    char firmware[kMaxDeviceInfoLength];     ///< Firmware identifier
    char device_id[kMaxIdentityLength];      ///< Unique device identifier
};

/**
 * @brief SetupConnection.Success (server -> client), message type 0x01
 */
struct SetupConnectionSuccess
{
    uint16_t used_version; ///< Version selected for this connection
    uint32_t flags;        ///< Optional features the server supports
};

/**
 * @brief SetupConnection.Error (server -> client), message type 0x02
 */
struct SetupConnectionError
{
    uint32_t flags;                          ///< Feature flags that caused the error
    char error_code[kMaxErrorCodeLength];    ///< Human-readable error code
};

/**
 * @brief ChannelEndpointChanged (server -> client), message type 0x03
 */
struct ChannelEndpointChanged
{
    uint32_t channel_id; ///< Channel whose upstream endpoint changed
};

/**
 * @brief Reconnect (server -> client), message type 0x04
 */
struct Reconnect
{
    char new_host[kMaxHostLength]; ///< New host, empty to keep the current one
    uint16_t new_port;             ///< New port, 0 to keep the current one
};

// ============================================================================
// Mining protocol: channel setup
// ============================================================================

/**
 * @brief OpenStandardMiningChannel / OpenExtendedMiningChannel (client -> server)
 *
 * The extended form appends min_extranonce_size; both share every other field.
 */
struct OpenMiningChannel
{
    uint32_t request_id;                   ///< Client-chosen request identifier
    char user_identity[kMaxIdentityLength]; ///< Worker name presented to the pool
    float nominal_hash_rate;               ///< Expected device hashrate in H/s
    uint8_t max_target[kU256Bytes];        ///< Largest target the device accepts
    uint16_t min_extranonce_size;          ///< Extended channels only
};

/**
 * @brief OpenStandardMiningChannel.Success / OpenExtendedMiningChannel.Success
 *
 * extranonce_size is zero for a standard channel, which has no rollable
 * extranonce space of its own.
 */
struct OpenMiningChannelSuccess
{
    uint32_t request_id;                              ///< Echoed request identifier
    uint32_t channel_id;                              ///< Assigned channel identifier
    uint8_t target[kU256Bytes];                       ///< Initial channel target
    uint16_t extranonce_size;                         ///< Rollable extranonce bytes
    uint8_t extranonce_prefix[kMaxExtranoncePrefix];  ///< Pool-assigned prefix
    uint8_t extranonce_prefix_len;                    ///< Valid bytes in the prefix
    uint32_t group_channel_id;                        ///< Owning group channel
    bool extended;                                    ///< True for an extended channel
};

/**
 * @brief UpdateChannel.Error (server -> client), message type 0x17
 */
struct UpdateChannelError
{
    uint32_t channel_id;                  ///< Channel the update was for
    char error_code[kMaxErrorCodeLength]; ///< Human-readable error code
};

/**
 * @brief CloseChannel (either direction), message type 0x18
 */
struct CloseChannel
{
    uint32_t channel_id;                   ///< Channel being closed
    char reason_code[kMaxErrorCodeLength]; ///< Human-readable reason
};

/**
 * @brief OpenMiningChannel.Error (server -> client), message type 0x12
 */
struct OpenMiningChannelError
{
    uint32_t request_id;                  ///< Echoed request identifier
    char error_code[kMaxErrorCodeLength]; ///< Human-readable error code
};

/**
 * @brief SetExtranoncePrefix (server -> client), message type 0x19
 */
struct SetExtranoncePrefix
{
    uint32_t channel_id;                             ///< Target channel
    uint8_t extranonce_prefix[kMaxExtranoncePrefix]; ///< New prefix
    uint8_t extranonce_prefix_len;                   ///< Valid bytes in the prefix
};

/**
 * @brief UpdateChannel (client -> server), message type 0x16
 */
struct UpdateChannel
{
    uint32_t channel_id;                ///< Target channel
    float nominal_hash_rate;            ///< Updated device hashrate in H/s
    uint8_t maximum_target[kU256Bytes]; ///< Requested maximum target
};

// ============================================================================
// Mining protocol: jobs
// ============================================================================

/**
 * @brief NewMiningJob (server -> client), message type 0x15
 *
 * Standard channels only: the merkle root arrives fully formed.
 */
struct NewMiningJob
{
    uint32_t channel_id;            ///< Target standard channel
    uint32_t job_id;                ///< Server's job identifier
    bool has_min_ntime;             ///< False marks a future job
    uint32_t min_ntime;             ///< Smallest usable nTime when present
    uint32_t version;               ///< Block header version
    uint8_t merkle_root[kU256Bytes]; ///< Precomputed merkle root
};

/**
 * @brief NewExtendedMiningJob (server -> client), message type 0x1F
 */
struct NewExtendedMiningJob
{
    uint32_t channel_id;             ///< Target extended or group channel
    uint32_t job_id;                 ///< Server's job identifier
    bool has_min_ntime;              ///< False marks a future job
    uint32_t min_ntime;              ///< Smallest usable nTime when present
    uint32_t version;                ///< Block header version
    bool version_rolling_allowed;    ///< BIP320 bits may be rolled locally
    uint8_t merkle_path[kMaxMerklePath][kU256Bytes]; ///< Merkle path, deepest first
    uint8_t merkle_path_count;       ///< Number of valid merkle path entries
    uint8_t coinbase_tx_prefix[kMaxCoinbasePrefix]; ///< Coinbase bytes before extranonce
    uint16_t coinbase_tx_prefix_len; ///< Valid bytes in coinbase_tx_prefix
    uint8_t coinbase_tx_suffix[kMaxCoinbaseSuffix]; ///< Coinbase bytes after extranonce
    uint16_t coinbase_tx_suffix_len; ///< Valid bytes in coinbase_tx_suffix
};

/**
 * @brief SetNewPrevHash (server -> client), message type 0x20
 */
struct SetNewPrevHash
{
    uint32_t channel_id;           ///< Target channel or group channel
    uint32_t job_id;               ///< Job this prev hash activates
    uint8_t prev_hash[kU256Bytes]; ///< Previous block hash, wire order
    uint32_t min_ntime;            ///< Smallest usable nTime
    uint32_t nbits;                ///< Network difficulty in compact form
};

/**
 * @brief SetTarget (server -> client), message type 0x21
 */
struct SetTarget
{
    uint32_t channel_id;               ///< Target channel
    uint8_t maximum_target[kU256Bytes]; ///< Largest accepted hash, wire order
};

// ============================================================================
// Mining protocol: shares
// ============================================================================

/**
 * @brief SubmitSharesStandard / SubmitSharesExtended (client -> server)
 *
 * The extended form appends the rollable extranonce the device used.
 */
struct SubmitShares
{
    uint32_t channel_id;                      ///< Channel the share belongs to
    uint32_t sequence_number;                 ///< Per-channel submission counter
    uint32_t job_id;                          ///< Job the share was found against
    uint32_t nonce;                           ///< Header nonce
    uint32_t ntime;                           ///< Header timestamp
    uint32_t version;                         ///< Full nVersion, rolled bits applied
    uint8_t extranonce[kMaxExtranonceSize];   ///< Extended channels only
    uint8_t extranonce_len;                   ///< Valid bytes in extranonce
};

/**
 * @brief SubmitShares.Success (server -> client), message type 0x1C
 */
struct SubmitSharesSuccess
{
    uint32_t channel_id;                 ///< Channel being acknowledged
    uint32_t last_sequence_number;       ///< Most recent correct submission
    uint32_t new_submits_accepted_count; ///< Submissions accepted in this batch
    uint64_t new_shares_sum;             ///< Summed difficulty of those shares
};

/**
 * @brief SubmitShares.Error (server -> client), message type 0x1D
 */
struct SubmitSharesError
{
    uint32_t channel_id;                  ///< Channel the error refers to
    uint32_t sequence_number;             ///< Submission that failed
    char error_code[kMaxErrorCodeLength]; ///< Human-readable error code
};

} // namespace Sv2
} // namespace PMPool
