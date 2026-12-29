// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_codec.h
 * @brief Stratum V2 message encoding and decoding
 *
 * Encoders produce a complete frame (6-byte header plus payload) into a
 * caller-supplied buffer. Decoders take the payload only, with the frame header
 * already stripped by the caller, and never read past the payload length.
 *
 * Every function is pure and free of ESP-IDF dependencies beyond esp_err_t, so
 * the whole codec is exercised by host tests.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "pool/sv2/sv2_messages.h"

namespace PMPool
{
namespace Sv2
{

// ============================================================================
// Encoders (client -> server)
// ============================================================================

/**
 * @brief Encode a SetupConnection frame
 *
 * @param msg Message to encode
 * @param out Destination buffer
 * @param cap Capacity of out in bytes
 * @param out_len Receives the total frame length on success
 * @return ESP_OK, ESP_ERR_INVALID_ARG on null output, ESP_ERR_NO_MEM when the
 *         frame does not fit
 */
esp_err_t encodeSetupConnection(const SetupConnection &msg, uint8_t *out, size_t cap,
                                size_t *out_len);

/**
 * @brief Encode an OpenStandardMiningChannel or OpenExtendedMiningChannel frame
 *
 * @param msg Message to encode
 * @param extended true to emit the extended form (adds min_extranonce_size)
 * @param out Destination buffer
 * @param cap Capacity of out in bytes
 * @param out_len Receives the total frame length on success
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t encodeOpenMiningChannel(const OpenMiningChannel &msg, bool extended, uint8_t *out,
                                  size_t cap, size_t *out_len);

/**
 * @brief Encode an UpdateChannel frame
 *
 * @param msg Message to encode
 * @param out Destination buffer
 * @param cap Capacity of out in bytes
 * @param out_len Receives the total frame length on success
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t encodeUpdateChannel(const UpdateChannel &msg, uint8_t *out, size_t cap, size_t *out_len);

/**
 * @brief Encode a SubmitSharesStandard or SubmitSharesExtended frame
 *
 * @param msg Message to encode
 * @param extended true to emit the extended form (appends the extranonce)
 * @param out Destination buffer
 * @param cap Capacity of out in bytes
 * @param out_len Receives the total frame length on success
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t encodeSubmitShares(const SubmitShares &msg, bool extended, uint8_t *out, size_t cap,
                             size_t *out_len);

// ============================================================================
// Decoders (server -> client)
// ============================================================================

/**
 * @brief Decode a SetupConnection.Success payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSetupConnectionSuccess(const uint8_t *payload, size_t len,
                                       SetupConnectionSuccess *out);

/**
 * @brief Decode a SetupConnection.Error payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSetupConnectionError(const uint8_t *payload, size_t len, SetupConnectionError *out);

/**
 * @brief Decode a Reconnect payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeReconnect(const uint8_t *payload, size_t len, Reconnect *out);

/**
 * @brief Decode a ChannelEndpointChanged payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeChannelEndpointChanged(const uint8_t *payload, size_t len,
                                       ChannelEndpointChanged *out);

/**
 * @brief Decode an UpdateChannel.Error payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeUpdateChannelError(const uint8_t *payload, size_t len, UpdateChannelError *out);

/**
 * @brief Decode a CloseChannel payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeCloseChannel(const uint8_t *payload, size_t len, CloseChannel *out);

/**
 * @brief Decode an Open*MiningChannel.Success payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param extended true when decoding the extended form
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeOpenMiningChannelSuccess(const uint8_t *payload, size_t len, bool extended,
                                         OpenMiningChannelSuccess *out);

/**
 * @brief Decode an OpenMiningChannel.Error payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeOpenMiningChannelError(const uint8_t *payload, size_t len,
                                       OpenMiningChannelError *out);

/**
 * @brief Decode a SetExtranoncePrefix payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSetExtranoncePrefix(const uint8_t *payload, size_t len, SetExtranoncePrefix *out);

/**
 * @brief Decode a NewMiningJob payload (standard channels)
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeNewMiningJob(const uint8_t *payload, size_t len, NewMiningJob *out);

/**
 * @brief Decode a NewExtendedMiningJob payload
 *
 * Rejects jobs whose coinbase parts or merkle path exceed what the ASIC work
 * pipeline can carry, rather than truncating them.
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed or oversized
 *         payload
 */
esp_err_t decodeNewExtendedMiningJob(const uint8_t *payload, size_t len, NewExtendedMiningJob *out);

/**
 * @brief Decode a SetNewPrevHash payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSetNewPrevHash(const uint8_t *payload, size_t len, SetNewPrevHash *out);

/**
 * @brief Decode a SetTarget payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSetTarget(const uint8_t *payload, size_t len, SetTarget *out);

/**
 * @brief Decode a SubmitShares.Success payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSubmitSharesSuccess(const uint8_t *payload, size_t len, SubmitSharesSuccess *out);

/**
 * @brief Decode a SubmitShares.Error payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out Receives the decoded message
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE on a malformed payload
 */
esp_err_t decodeSubmitSharesError(const uint8_t *payload, size_t len, SubmitSharesError *out);

/**
 * @brief Read the channel_id that prefixes every channel-routed payload
 *
 * @param payload Message payload, header already stripped
 * @param len Payload length in bytes
 * @param out_channel_id Receives the channel identifier
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE when the payload is too short
 */
esp_err_t peekChannelId(const uint8_t *payload, size_t len, uint32_t *out_channel_id);

/**
 * @brief Get a short human-readable name for a core message type
 *
 * Used for logging unknown or unhandled messages.
 *
 * @param msg_type Message type identifier
 * @return Static message name, or "unknown" when unrecognized
 */
const char *messageTypeName(uint8_t msg_type);

} // namespace Sv2
} // namespace PMPool
