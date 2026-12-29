// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_codec.cpp
 * @brief Stratum V2 message encoding and decoding
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/sv2/sv2_codec.h"

#include <cstring>

namespace PMPool
{
namespace Sv2
{

namespace
{

/**
 * @brief Finish a frame by backfilling its header once the payload is known
 *
 * @param out Frame buffer, payload already written after the header
 * @param cap Capacity of out
 * @param msg_type Message type identifier
 * @param channel_msg true when the payload starts with a channel_id
 * @param payload_len Payload length in bytes
 * @param writer_ok Whether every payload write stayed in bounds
 * @param out_len Receives the total frame length
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t finishFrame(uint8_t *out, size_t cap, uint8_t msg_type, bool channel_msg,
                      size_t payload_len, bool writer_ok, size_t *out_len)
{
    if (!writer_ok)
    {
        return ESP_ERR_NO_MEM;
    }

    FrameHeader header = {};
    header.extension_type = channel_msg ? kChannelMsgBit : 0U;
    header.msg_type = msg_type;
    header.msg_length = static_cast<uint32_t>(payload_len);

    if (!encodeFrameHeader(out, cap, header))
    {
        return ESP_ERR_NO_MEM;
    }

    *out_len = kFrameHeaderBytes + payload_len;
    return ESP_OK;
}

/**
 * @brief Validate the common arguments every encoder takes
 */
bool encodeArgsValid(const uint8_t *out, size_t cap, const size_t *out_len)
{
    return (out != nullptr) && (out_len != nullptr) && (cap > kFrameHeaderBytes);
}

} // namespace

// ============================================================================
// Encoders
// ============================================================================

esp_err_t encodeSetupConnection(const SetupConnection &msg, uint8_t *out, size_t cap,
                                size_t *out_len)
{
    if (!encodeArgsValid(out, cap, out_len))
    {
        return ESP_ERR_INVALID_ARG;
    }

    Writer writer(out + kFrameHeaderBytes, cap - kFrameHeaderBytes);
    writer.u8(msg.protocol);
    writer.u16(msg.min_version);
    writer.u16(msg.max_version);
    writer.u32(msg.flags);
    writer.str0_255(msg.endpoint_host);
    writer.u16(msg.endpoint_port);
    writer.str0_255(msg.vendor);
    writer.str0_255(msg.hardware_version);
    writer.str0_255(msg.firmware);
    writer.str0_255(msg.device_id);

    return finishFrame(out, cap, kMsgSetupConnection, false, writer.size(), writer.ok(), out_len);
}

esp_err_t encodeOpenMiningChannel(const OpenMiningChannel &msg, bool extended, uint8_t *out,
                                  size_t cap, size_t *out_len)
{
    if (!encodeArgsValid(out, cap, out_len))
    {
        return ESP_ERR_INVALID_ARG;
    }

    Writer writer(out + kFrameHeaderBytes, cap - kFrameHeaderBytes);
    writer.u32(msg.request_id);
    writer.str0_255(msg.user_identity);
    writer.f32(msg.nominal_hash_rate);
    writer.u256(msg.max_target);
    if (extended)
    {
        writer.u16(msg.min_extranonce_size);
    }

    const uint8_t msg_type =
        extended ? kMsgOpenExtendedMiningChannel : kMsgOpenStandardMiningChannel;
    return finishFrame(out, cap, msg_type, false, writer.size(), writer.ok(), out_len);
}

esp_err_t encodeUpdateChannel(const UpdateChannel &msg, uint8_t *out, size_t cap, size_t *out_len)
{
    if (!encodeArgsValid(out, cap, out_len))
    {
        return ESP_ERR_INVALID_ARG;
    }

    Writer writer(out + kFrameHeaderBytes, cap - kFrameHeaderBytes);
    writer.u32(msg.channel_id);
    writer.f32(msg.nominal_hash_rate);
    writer.u256(msg.maximum_target);

    return finishFrame(out, cap, kMsgUpdateChannel, true, writer.size(), writer.ok(), out_len);
}

esp_err_t encodeSubmitShares(const SubmitShares &msg, bool extended, uint8_t *out, size_t cap,
                             size_t *out_len)
{
    if (!encodeArgsValid(out, cap, out_len))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (extended && msg.extranonce_len > kMaxExtranonceSize)
    {
        return ESP_ERR_INVALID_ARG;
    }

    Writer writer(out + kFrameHeaderBytes, cap - kFrameHeaderBytes);
    writer.u32(msg.channel_id);
    writer.u32(msg.sequence_number);
    writer.u32(msg.job_id);
    writer.u32(msg.nonce);
    writer.u32(msg.ntime);
    writer.u32(msg.version);
    if (extended)
    {
        writer.b0_32(msg.extranonce, msg.extranonce_len);
    }

    const uint8_t msg_type = extended ? kMsgSubmitSharesExtended : kMsgSubmitSharesStandard;
    return finishFrame(out, cap, msg_type, true, writer.size(), writer.ok(), out_len);
}

// ============================================================================
// Decoders
// ============================================================================

esp_err_t decodeSetupConnectionSuccess(const uint8_t *payload, size_t len,
                                       SetupConnectionSuccess *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SetupConnectionSuccess{};
    Reader reader(payload, len);
    out->used_version = reader.u16();
    out->flags = reader.u32();

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSetupConnectionError(const uint8_t *payload, size_t len, SetupConnectionError *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SetupConnectionError{};
    Reader reader(payload, len);
    out->flags = reader.u32();
    (void)reader.str0_255(out->error_code, sizeof(out->error_code));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeReconnect(const uint8_t *payload, size_t len, Reconnect *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = Reconnect{};
    Reader reader(payload, len);
    (void)reader.str0_255(out->new_host, sizeof(out->new_host));
    out->new_port = reader.u16();

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeChannelEndpointChanged(const uint8_t *payload, size_t len,
                                       ChannelEndpointChanged *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = ChannelEndpointChanged{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeUpdateChannelError(const uint8_t *payload, size_t len, UpdateChannelError *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = UpdateChannelError{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    (void)reader.str0_255(out->error_code, sizeof(out->error_code));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeCloseChannel(const uint8_t *payload, size_t len, CloseChannel *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = CloseChannel{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    (void)reader.str0_255(out->reason_code, sizeof(out->reason_code));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeOpenMiningChannelSuccess(const uint8_t *payload, size_t len, bool extended,
                                         OpenMiningChannelSuccess *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = OpenMiningChannelSuccess{};
    out->extended = extended;

    Reader reader(payload, len);
    out->request_id = reader.u32();
    out->channel_id = reader.u32();
    reader.u256(out->target);
    if (extended)
    {
        out->extranonce_size = reader.u16();
    }
    out->extranonce_prefix_len =
        static_cast<uint8_t>(reader.b0_32(out->extranonce_prefix, sizeof(out->extranonce_prefix)));
    out->group_channel_id = reader.u32();

    if (!reader.ok())
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (out->extranonce_size > kMaxExtranonceSize)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

esp_err_t decodeOpenMiningChannelError(const uint8_t *payload, size_t len,
                                       OpenMiningChannelError *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = OpenMiningChannelError{};
    Reader reader(payload, len);
    out->request_id = reader.u32();
    (void)reader.str0_255(out->error_code, sizeof(out->error_code));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSetExtranoncePrefix(const uint8_t *payload, size_t len, SetExtranoncePrefix *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SetExtranoncePrefix{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->extranonce_prefix_len =
        static_cast<uint8_t>(reader.b0_32(out->extranonce_prefix, sizeof(out->extranonce_prefix)));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeNewMiningJob(const uint8_t *payload, size_t len, NewMiningJob *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = NewMiningJob{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->job_id = reader.u32();
    out->has_min_ntime = reader.optionU32(&out->min_ntime);
    out->version = reader.u32();
    reader.u256(out->merkle_root);

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeNewExtendedMiningJob(const uint8_t *payload, size_t len, NewExtendedMiningJob *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = NewExtendedMiningJob{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->job_id = reader.u32();
    out->has_min_ntime = reader.optionU32(&out->min_ntime);
    out->version = reader.u32();
    out->version_rolling_allowed = reader.boolean();

    const uint8_t path_count = reader.seq0_255Count();
    if (!reader.ok())
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (path_count > kMaxMerklePath)
    {
        // Deeper than the work pipeline can carry; mining it would be wrong.
        return ESP_ERR_INVALID_SIZE;
    }
    for (uint8_t i = 0U; i < path_count; i++)
    {
        reader.u256(out->merkle_path[i]);
    }
    out->merkle_path_count = path_count;

    out->coinbase_tx_prefix_len = static_cast<uint16_t>(
        reader.b0_64k(out->coinbase_tx_prefix, sizeof(out->coinbase_tx_prefix)));
    out->coinbase_tx_suffix_len = static_cast<uint16_t>(
        reader.b0_64k(out->coinbase_tx_suffix, sizeof(out->coinbase_tx_suffix)));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSetNewPrevHash(const uint8_t *payload, size_t len, SetNewPrevHash *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SetNewPrevHash{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->job_id = reader.u32();
    reader.u256(out->prev_hash);
    out->min_ntime = reader.u32();
    out->nbits = reader.u32();

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSetTarget(const uint8_t *payload, size_t len, SetTarget *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SetTarget{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    reader.u256(out->maximum_target);

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSubmitSharesSuccess(const uint8_t *payload, size_t len, SubmitSharesSuccess *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SubmitSharesSuccess{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->last_sequence_number = reader.u32();
    out->new_submits_accepted_count = reader.u32();
    out->new_shares_sum = reader.u64();

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t decodeSubmitSharesError(const uint8_t *payload, size_t len, SubmitSharesError *out)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = SubmitSharesError{};
    Reader reader(payload, len);
    out->channel_id = reader.u32();
    out->sequence_number = reader.u32();
    (void)reader.str0_255(out->error_code, sizeof(out->error_code));

    return reader.ok() ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t peekChannelId(const uint8_t *payload, size_t len, uint32_t *out_channel_id)
{
    if (out_channel_id == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    Reader reader(payload, len);
    const uint32_t channel_id = reader.u32();
    if (!reader.ok())
    {
        return ESP_ERR_INVALID_SIZE;
    }

    *out_channel_id = channel_id;
    return ESP_OK;
}

const char *messageTypeName(uint8_t msg_type)
{
    switch (msg_type)
    {
    case kMsgSetupConnection:
        return "SetupConnection";
    case kMsgSetupConnectionSuccess:
        return "SetupConnection.Success";
    case kMsgSetupConnectionError:
        return "SetupConnection.Error";
    case kMsgChannelEndpointChanged:
        return "ChannelEndpointChanged";
    case kMsgReconnect:
        return "Reconnect";
    case kMsgOpenStandardMiningChannel:
        return "OpenStandardMiningChannel";
    case kMsgOpenStandardMiningChannelSuccess:
        return "OpenStandardMiningChannel.Success";
    case kMsgOpenMiningChannelError:
        return "OpenMiningChannel.Error";
    case kMsgOpenExtendedMiningChannel:
        return "OpenExtendedMiningChannel";
    case kMsgOpenExtendedMiningChannelSuccess:
        return "OpenExtendedMiningChannel.Success";
    case kMsgNewMiningJob:
        return "NewMiningJob";
    case kMsgUpdateChannel:
        return "UpdateChannel";
    case kMsgUpdateChannelError:
        return "UpdateChannel.Error";
    case kMsgCloseChannel:
        return "CloseChannel";
    case kMsgSetExtranoncePrefix:
        return "SetExtranoncePrefix";
    case kMsgSubmitSharesStandard:
        return "SubmitSharesStandard";
    case kMsgSubmitSharesExtended:
        return "SubmitSharesExtended";
    case kMsgSubmitSharesSuccess:
        return "SubmitShares.Success";
    case kMsgSubmitSharesError:
        return "SubmitShares.Error";
    case kMsgNewExtendedMiningJob:
        return "NewExtendedMiningJob";
    case kMsgSetNewPrevHash:
        return "SetNewPrevHash";
    case kMsgSetTarget:
        return "SetTarget";
    case kMsgSetGroupChannel:
        return "SetGroupChannel";
    default:
        return "unknown";
    }
}

} // namespace Sv2
} // namespace PMPool
