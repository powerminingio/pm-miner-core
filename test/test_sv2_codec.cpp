// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sv2_codec.cpp
 * @brief Host-based tests for the Stratum V2 framing and message codec
 */

#include "pool/sv2/sv2_codec.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using namespace PMPool::Sv2;

namespace
{

/// Build a bare frame: header for msg_type plus a caller-supplied payload.
size_t makeFrame(uint8_t *out, size_t cap, uint8_t msg_type, bool channel_msg,
                 const uint8_t *payload, size_t payload_len)
{
    FrameHeader header = {};
    header.extension_type = channel_msg ? kChannelMsgBit : 0U;
    header.msg_type = msg_type;
    header.msg_length = static_cast<uint32_t>(payload_len);
    if (!encodeFrameHeader(out, cap, header))
    {
        return 0U;
    }
    std::memcpy(out + kFrameHeaderBytes, payload, payload_len);
    return kFrameHeaderBytes + payload_len;
}

} // namespace

// ============================================================================
// Primitive encoding
// ============================================================================

TEST(integers_are_little_endian)
{
    uint8_t buf[16] = {};
    Writer writer(buf, sizeof(buf));
    writer.u16(0x0201U);
    writer.u24(0x050403UL);
    writer.u32(0x09080706UL);
    ASSERT_TRUE(writer.ok());
    ASSERT_EQ(writer.size(), 9U);

    ASSERT_EQ(buf[0], 0x01U);
    ASSERT_EQ(buf[1], 0x02U);
    ASSERT_EQ(buf[2], 0x03U);
    ASSERT_EQ(buf[3], 0x04U);
    ASSERT_EQ(buf[4], 0x05U);
    ASSERT_EQ(buf[5], 0x06U);
    ASSERT_EQ(buf[8], 0x09U);

    Reader reader(buf, 9U);
    ASSERT_EQ(reader.u16(), 0x0201U);
    ASSERT_EQ(reader.u24(), 0x050403UL);
    ASSERT_EQ(reader.u32(), 0x09080706UL);
    ASSERT_TRUE(reader.ok());
    ASSERT_EQ(reader.remaining(), 0U);
}

TEST(reader_latches_failure_past_end)
{
    uint8_t buf[2] = {0xAAU, 0xBBU};
    Reader reader(buf, sizeof(buf));
    ASSERT_EQ(reader.u16(), 0xBBAAU);
    ASSERT_TRUE(reader.ok());

    (void)reader.u32();
    ASSERT_TRUE(!reader.ok());
    ASSERT_EQ(reader.remaining(), 0U);
}

TEST(writer_latches_failure_when_full)
{
    uint8_t buf[3] = {};
    Writer writer(buf, sizeof(buf));
    writer.u16(0x1234U);
    ASSERT_TRUE(writer.ok());
    writer.u32(0xDEADBEEFUL);
    ASSERT_TRUE(!writer.ok());
}

TEST(str0_255_round_trips_and_rejects_overlong)
{
    uint8_t buf[32] = {};
    Writer writer(buf, sizeof(buf));
    writer.str0_255("worker.1");
    ASSERT_TRUE(writer.ok());
    ASSERT_EQ(buf[0], 8U);

    char small[4] = {};
    Reader tight(buf, writer.size());
    (void)tight.str0_255(small, sizeof(small));
    // Rejected rather than truncated: a clipped worker name is silently wrong.
    ASSERT_TRUE(!tight.ok());

    char text[32] = {};
    Reader reader(buf, writer.size());
    ASSERT_EQ(reader.str0_255(text, sizeof(text)), 8U);
    ASSERT_TRUE(reader.ok());
    ASSERT_EQ(std::strcmp(text, "worker.1"), 0);
}

TEST(option_u32_encodes_presence)
{
    uint8_t buf[8] = {};

    Writer absent(buf, sizeof(buf));
    absent.optionU32(false, 0U);
    ASSERT_EQ(absent.size(), 1U);
    Reader absent_reader(buf, absent.size());
    uint32_t value = 0xFFFFFFFFUL;
    ASSERT_TRUE(!absent_reader.optionU32(&value));
    ASSERT_TRUE(absent_reader.ok());

    Writer present(buf, sizeof(buf));
    present.optionU32(true, 0x11223344UL);
    ASSERT_EQ(present.size(), 5U);
    Reader present_reader(buf, present.size());
    ASSERT_TRUE(present_reader.optionU32(&value));
    ASSERT_EQ(value, 0x11223344UL);
    ASSERT_TRUE(present_reader.ok());
}

// ============================================================================
// Framing
// ============================================================================

TEST(frame_header_round_trips_with_channel_bit)
{
    uint8_t buf[kFrameHeaderBytes] = {};
    FrameHeader header = {};
    header.extension_type = kChannelMsgBit;
    header.msg_type = kMsgSetNewPrevHash;
    header.msg_length = 0x00ABCDEFUL;
    ASSERT_TRUE(encodeFrameHeader(buf, sizeof(buf), header));

    FrameHeader decoded = {};
    ASSERT_TRUE(decodeFrameHeader(buf, sizeof(buf), &decoded));
    ASSERT_TRUE(decoded.isChannelMsg());
    ASSERT_EQ(decoded.extensionId(), 0U);
    ASSERT_EQ(decoded.msg_type, kMsgSetNewPrevHash);
    ASSERT_EQ(decoded.msg_length, 0x00ABCDEFUL);
}

TEST(frame_header_rejects_truncated_buffer)
{
    uint8_t buf[kFrameHeaderBytes - 1U] = {};
    FrameHeader decoded = {};
    ASSERT_TRUE(!decodeFrameHeader(buf, sizeof(buf), &decoded));
}

// ============================================================================
// Encoders
// ============================================================================

TEST(setup_connection_encodes_expected_layout)
{
    SetupConnection msg = {};
    msg.protocol = kProtocolMining;
    msg.min_version = kProtocolVersion;
    msg.max_version = kProtocolVersion;
    msg.flags = 0U;
    std::snprintf(msg.endpoint_host, sizeof(msg.endpoint_host), "pool.example.com");
    msg.endpoint_port = 34254U;
    std::snprintf(msg.vendor, sizeof(msg.vendor), "PowerMining.io");
    std::snprintf(msg.hardware_version, sizeof(msg.hardware_version), "nerdqaxe_pp");
    std::snprintf(msg.firmware, sizeof(msg.firmware), "pm-miner");
    std::snprintf(msg.device_id, sizeof(msg.device_id), "worker.1");

    uint8_t frame[256] = {};
    size_t frame_len = 0U;
    ASSERT_EQ(encodeSetupConnection(msg, frame, sizeof(frame), &frame_len), ESP_OK);

    FrameHeader header = {};
    ASSERT_TRUE(decodeFrameHeader(frame, frame_len, &header));
    ASSERT_EQ(header.msg_type, kMsgSetupConnection);
    ASSERT_TRUE(!header.isChannelMsg());
    ASSERT_EQ(header.msg_length, frame_len - kFrameHeaderBytes);

    // Walk the payload back in field order.
    Reader reader(frame + kFrameHeaderBytes, header.msg_length);
    ASSERT_EQ(reader.u8(), kProtocolMining);
    ASSERT_EQ(reader.u16(), kProtocolVersion);
    ASSERT_EQ(reader.u16(), kProtocolVersion);
    ASSERT_EQ(reader.u32(), 0UL);
    char host[kMaxHostLength] = {};
    (void)reader.str0_255(host, sizeof(host));
    ASSERT_EQ(std::strcmp(host, "pool.example.com"), 0);
    ASSERT_EQ(reader.u16(), 34254U);
    char field[kMaxIdentityLength] = {};
    (void)reader.str0_255(field, sizeof(field));
    ASSERT_EQ(std::strcmp(field, "PowerMining.io"), 0);
    (void)reader.str0_255(field, sizeof(field));
    ASSERT_EQ(std::strcmp(field, "nerdqaxe_pp"), 0);
    (void)reader.str0_255(field, sizeof(field));
    ASSERT_EQ(std::strcmp(field, "pm-miner"), 0);
    (void)reader.str0_255(field, sizeof(field));
    ASSERT_EQ(std::strcmp(field, "worker.1"), 0);
    ASSERT_TRUE(reader.ok());
    ASSERT_EQ(reader.remaining(), 0U);
}

TEST(setup_connection_reports_no_mem_when_buffer_too_small)
{
    SetupConnection msg = {};
    std::snprintf(msg.endpoint_host, sizeof(msg.endpoint_host), "pool.example.com");

    uint8_t frame[10] = {};
    size_t frame_len = 0U;
    ASSERT_EQ(encodeSetupConnection(msg, frame, sizeof(frame), &frame_len), ESP_ERR_NO_MEM);
}

TEST(open_extended_channel_appends_min_extranonce_size)
{
    OpenMiningChannel msg = {};
    msg.request_id = 7U;
    std::snprintf(msg.user_identity, sizeof(msg.user_identity), "btc.worker");
    msg.nominal_hash_rate = 5.0e11F;
    std::memset(msg.max_target, 0xFFU, sizeof(msg.max_target));
    msg.min_extranonce_size = 4U;

    uint8_t standard[256] = {};
    size_t standard_len = 0U;
    ASSERT_EQ(encodeOpenMiningChannel(msg, false, standard, sizeof(standard), &standard_len),
              ESP_OK);

    uint8_t extended[256] = {};
    size_t extended_len = 0U;
    ASSERT_EQ(encodeOpenMiningChannel(msg, true, extended, sizeof(extended), &extended_len), ESP_OK);

    // The extended form is exactly the standard form plus a U16.
    ASSERT_EQ(extended_len, standard_len + 2U);
    ASSERT_EQ(standard[2], kMsgOpenStandardMiningChannel);
    ASSERT_EQ(extended[2], kMsgOpenExtendedMiningChannel);

    Reader reader(extended + kFrameHeaderBytes, extended_len - kFrameHeaderBytes);
    ASSERT_EQ(reader.u32(), 7UL);
    char identity[kMaxIdentityLength] = {};
    (void)reader.str0_255(identity, sizeof(identity));
    ASSERT_EQ(std::strcmp(identity, "btc.worker"), 0);
    ASSERT_TRUE(reader.f32() > 4.9e11F);
    uint8_t target[kU256Bytes] = {};
    reader.u256(target);
    ASSERT_EQ(target[0], 0xFFU);
    ASSERT_EQ(reader.u16(), 4U);
    ASSERT_TRUE(reader.ok());
}

TEST(submit_shares_extended_is_channel_routed)
{
    SubmitShares msg = {};
    msg.channel_id = 0x0A0B0C0DUL;
    msg.sequence_number = 42U;
    msg.job_id = 9U;
    msg.nonce = 0x11223344UL;
    msg.ntime = 0x55667788UL;
    msg.version = 0x20000000UL;
    msg.extranonce_len = 4U;
    msg.extranonce[0] = 0xDEU;
    msg.extranonce[1] = 0xADU;
    msg.extranonce[2] = 0xBEU;
    msg.extranonce[3] = 0xEFU;

    uint8_t frame[128] = {};
    size_t frame_len = 0U;
    ASSERT_EQ(encodeSubmitShares(msg, true, frame, sizeof(frame), &frame_len), ESP_OK);

    FrameHeader header = {};
    ASSERT_TRUE(decodeFrameHeader(frame, frame_len, &header));
    ASSERT_EQ(header.msg_type, kMsgSubmitSharesExtended);
    ASSERT_TRUE(header.isChannelMsg());

    // Channel-routed payloads start with the channel id.
    uint32_t channel_id = 0U;
    ASSERT_EQ(peekChannelId(frame + kFrameHeaderBytes, header.msg_length, &channel_id), ESP_OK);
    ASSERT_EQ(channel_id, 0x0A0B0C0DUL);

    Reader reader(frame + kFrameHeaderBytes, header.msg_length);
    (void)reader.u32();
    ASSERT_EQ(reader.u32(), 42UL);
    ASSERT_EQ(reader.u32(), 9UL);
    ASSERT_EQ(reader.u32(), 0x11223344UL);
    ASSERT_EQ(reader.u32(), 0x55667788UL);
    ASSERT_EQ(reader.u32(), 0x20000000UL);
    uint8_t extranonce[kMaxExtranonceSize] = {};
    ASSERT_EQ(reader.b0_32(extranonce, sizeof(extranonce)), 4U);
    ASSERT_EQ(extranonce[0], 0xDEU);
    ASSERT_EQ(extranonce[3], 0xEFU);
    ASSERT_TRUE(reader.ok());
    ASSERT_EQ(reader.remaining(), 0U);
}

TEST(submit_shares_standard_omits_extranonce)
{
    SubmitShares msg = {};
    msg.channel_id = 1U;
    msg.extranonce_len = 4U;

    uint8_t frame[128] = {};
    size_t frame_len = 0U;
    ASSERT_EQ(encodeSubmitShares(msg, false, frame, sizeof(frame), &frame_len), ESP_OK);
    // 6 fixed U32 fields, no extranonce.
    ASSERT_EQ(frame_len, kFrameHeaderBytes + 24U);
    ASSERT_EQ(frame[2], kMsgSubmitSharesStandard);
}

// ============================================================================
// Decoders
// ============================================================================

TEST(setup_connection_success_decodes)
{
    uint8_t payload[6] = {};
    Writer writer(payload, sizeof(payload));
    writer.u16(2U);
    writer.u32(kSetupSuccessFlagRequiresExtendedChannels);

    SetupConnectionSuccess msg = {};
    ASSERT_EQ(decodeSetupConnectionSuccess(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.used_version, 2U);
    ASSERT_EQ(msg.flags, kSetupSuccessFlagRequiresExtendedChannels);
}

TEST(setup_connection_success_rejects_short_payload)
{
    uint8_t payload[3] = {};
    SetupConnectionSuccess msg = {};
    ASSERT_EQ(decodeSetupConnectionSuccess(payload, sizeof(payload), &msg), ESP_ERR_INVALID_SIZE);
}

TEST(open_extended_channel_success_decodes)
{
    uint8_t payload[128] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(7U);  // request_id
    writer.u32(11U); // channel_id
    uint8_t target[kU256Bytes] = {};
    target[31] = 0x7FU;
    writer.u256(target);
    writer.u16(4U); // extranonce_size
    const uint8_t prefix[3] = {0xA1U, 0xB2U, 0xC3U};
    writer.b0_32(prefix, sizeof(prefix));
    writer.u32(99U); // group_channel_id
    ASSERT_TRUE(writer.ok());

    OpenMiningChannelSuccess msg = {};
    ASSERT_EQ(decodeOpenMiningChannelSuccess(payload, writer.size(), true, &msg), ESP_OK);
    ASSERT_EQ(msg.request_id, 7UL);
    ASSERT_EQ(msg.channel_id, 11UL);
    ASSERT_EQ(msg.target[31], 0x7FU);
    ASSERT_EQ(msg.extranonce_size, 4U);
    ASSERT_EQ(msg.extranonce_prefix_len, 3U);
    ASSERT_EQ(msg.extranonce_prefix[2], 0xC3U);
    ASSERT_EQ(msg.group_channel_id, 99UL);
    ASSERT_TRUE(msg.extended);
}

TEST(open_standard_channel_success_has_no_extranonce_size)
{
    uint8_t payload[128] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(1U);
    writer.u32(2U);
    uint8_t target[kU256Bytes] = {};
    writer.u256(target);
    const uint8_t prefix[4] = {1U, 2U, 3U, 4U};
    writer.b0_32(prefix, sizeof(prefix));
    writer.u32(0U);

    OpenMiningChannelSuccess msg = {};
    ASSERT_EQ(decodeOpenMiningChannelSuccess(payload, writer.size(), false, &msg), ESP_OK);
    ASSERT_EQ(msg.extranonce_size, 0U);
    ASSERT_EQ(msg.extranonce_prefix_len, 4U);
    ASSERT_TRUE(!msg.extended);
}

TEST(new_extended_mining_job_decodes_future_job)
{
    uint8_t payload[512] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U); // channel_id
    writer.u32(5U);  // job_id
    writer.optionU32(false, 0U);
    writer.u32(0x20000000UL); // version
    writer.boolean(true);     // version_rolling_allowed
    writer.seq0_255Count(2U);
    uint8_t branch[kU256Bytes] = {};
    branch[0] = 0x01U;
    writer.u256(branch);
    branch[0] = 0x02U;
    writer.u256(branch);
    const uint8_t cb_prefix[5] = {0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU};
    writer.b0_64k(cb_prefix, sizeof(cb_prefix));
    const uint8_t cb_suffix[3] = {0x11U, 0x22U, 0x33U};
    writer.b0_64k(cb_suffix, sizeof(cb_suffix));
    ASSERT_TRUE(writer.ok());

    NewExtendedMiningJob msg = {};
    ASSERT_EQ(decodeNewExtendedMiningJob(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.channel_id, 11UL);
    ASSERT_EQ(msg.job_id, 5UL);
    ASSERT_TRUE(!msg.has_min_ntime); // empty min_ntime marks a future job
    ASSERT_EQ(msg.version, 0x20000000UL);
    ASSERT_TRUE(msg.version_rolling_allowed);
    ASSERT_EQ(msg.merkle_path_count, 2U);
    ASSERT_EQ(msg.merkle_path[0][0], 0x01U);
    ASSERT_EQ(msg.merkle_path[1][0], 0x02U);
    ASSERT_EQ(msg.coinbase_tx_prefix_len, 5U);
    ASSERT_EQ(msg.coinbase_tx_prefix[4], 0xEEU);
    ASSERT_EQ(msg.coinbase_tx_suffix_len, 3U);
    ASSERT_EQ(msg.coinbase_tx_suffix[2], 0x33U);
}

TEST(new_extended_mining_job_rejects_deep_merkle_path)
{
    uint8_t payload[2048] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U);
    writer.u32(5U);
    writer.optionU32(true, 1000U);
    writer.u32(0x20000000UL);
    writer.boolean(true);
    const uint8_t too_deep = static_cast<uint8_t>(kMaxMerklePath + 1U);
    writer.seq0_255Count(too_deep);
    uint8_t branch[kU256Bytes] = {};
    for (uint8_t i = 0U; i < too_deep; i++)
    {
        writer.u256(branch);
    }
    writer.b0_64k(branch, 1U);
    writer.b0_64k(branch, 1U);
    ASSERT_TRUE(writer.ok());

    // A path deeper than the work pipeline can carry must be refused, not clipped.
    NewExtendedMiningJob msg = {};
    ASSERT_EQ(decodeNewExtendedMiningJob(payload, writer.size(), &msg), ESP_ERR_INVALID_SIZE);
}

TEST(new_extended_mining_job_rejects_oversized_coinbase)
{
    uint8_t payload[4096] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U);
    writer.u32(5U);
    writer.optionU32(true, 1000U);
    writer.u32(0x20000000UL);
    writer.boolean(true);
    writer.seq0_255Count(0U);
    uint8_t big[kMaxCoinbasePrefix + 1U] = {};
    writer.b0_64k(big, sizeof(big));
    writer.b0_64k(big, 1U);
    ASSERT_TRUE(writer.ok());

    NewExtendedMiningJob msg = {};
    ASSERT_EQ(decodeNewExtendedMiningJob(payload, writer.size(), &msg), ESP_ERR_INVALID_SIZE);
}

TEST(new_mining_job_decodes_active_job)
{
    uint8_t payload[128] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(3U);
    writer.u32(8U);
    writer.optionU32(true, 1700000000UL);
    writer.u32(0x20000000UL);
    uint8_t root[kU256Bytes] = {};
    root[0] = 0x5AU;
    writer.u256(root);

    NewMiningJob msg = {};
    ASSERT_EQ(decodeNewMiningJob(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.channel_id, 3UL);
    ASSERT_EQ(msg.job_id, 8UL);
    ASSERT_TRUE(msg.has_min_ntime);
    ASSERT_EQ(msg.min_ntime, 1700000000UL);
    ASSERT_EQ(msg.merkle_root[0], 0x5AU);
}

TEST(set_new_prev_hash_decodes)
{
    uint8_t payload[128] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U);
    writer.u32(5U);
    uint8_t prev[kU256Bytes] = {};
    prev[0] = 0x77U;
    writer.u256(prev);
    writer.u32(1700000000UL);
    writer.u32(0x17034FA2UL);

    SetNewPrevHash msg = {};
    ASSERT_EQ(decodeSetNewPrevHash(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.channel_id, 11UL);
    ASSERT_EQ(msg.job_id, 5UL);
    ASSERT_EQ(msg.prev_hash[0], 0x77U);
    ASSERT_EQ(msg.min_ntime, 1700000000UL);
    ASSERT_EQ(msg.nbits, 0x17034FA2UL);
}

TEST(set_target_decodes)
{
    uint8_t payload[64] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U);
    uint8_t target[kU256Bytes] = {};
    target[29] = 0x0FU;
    writer.u256(target);

    SetTarget msg = {};
    ASSERT_EQ(decodeSetTarget(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.channel_id, 11UL);
    ASSERT_EQ(msg.maximum_target[29], 0x0FU);
}

TEST(submit_shares_success_and_error_decode)
{
    uint8_t payload[64] = {};
    Writer ok_writer(payload, sizeof(payload));
    ok_writer.u32(11U);
    ok_writer.u32(41U);
    ok_writer.u32(3U);
    ok_writer.u64(4096U);

    SubmitSharesSuccess ok_msg = {};
    ASSERT_EQ(decodeSubmitSharesSuccess(payload, ok_writer.size(), &ok_msg), ESP_OK);
    ASSERT_EQ(ok_msg.last_sequence_number, 41UL);
    ASSERT_EQ(ok_msg.new_submits_accepted_count, 3UL);
    ASSERT_EQ(static_cast<uint32_t>(ok_msg.new_shares_sum), 4096UL);

    uint8_t err_payload[64] = {};
    Writer err_writer(err_payload, sizeof(err_payload));
    err_writer.u32(11U);
    err_writer.u32(42U);
    err_writer.str0_255("stale-share");

    SubmitSharesError err_msg = {};
    ASSERT_EQ(decodeSubmitSharesError(err_payload, err_writer.size(), &err_msg), ESP_OK);
    ASSERT_EQ(err_msg.sequence_number, 42UL);
    ASSERT_EQ(std::strcmp(err_msg.error_code, "stale-share"), 0);
}

TEST(reconnect_decodes_empty_host_as_same_endpoint)
{
    uint8_t payload[8] = {};
    Writer writer(payload, sizeof(payload));
    writer.str0_255("");
    writer.u16(0U);

    Reconnect msg = {};
    ASSERT_EQ(decodeReconnect(payload, writer.size(), &msg), ESP_OK);
    ASSERT_EQ(msg.new_host[0], '\0');
    ASSERT_EQ(msg.new_port, 0U);
}

TEST(decoders_reject_truncated_payloads)
{
    // A frame that claims more than it carries must not be decoded.
    uint8_t payload[8] = {};
    SetNewPrevHash prev = {};
    ASSERT_EQ(decodeSetNewPrevHash(payload, sizeof(payload), &prev), ESP_ERR_INVALID_SIZE);

    SetTarget target = {};
    ASSERT_EQ(decodeSetTarget(payload, 2U, &target), ESP_ERR_INVALID_SIZE);

    uint32_t channel_id = 0U;
    ASSERT_EQ(peekChannelId(payload, 3U, &channel_id), ESP_ERR_INVALID_SIZE);
}

TEST(message_type_names_cover_mining_protocol)
{
    ASSERT_EQ(std::strcmp(messageTypeName(kMsgNewExtendedMiningJob), "NewExtendedMiningJob"), 0);
    ASSERT_EQ(std::strcmp(messageTypeName(kMsgSetNewPrevHash), "SetNewPrevHash"), 0);
    ASSERT_EQ(std::strcmp(messageTypeName(0xEEU), "unknown"), 0);
}

TEST(round_trip_through_a_full_frame)
{
    // Encode a payload, wrap it in a frame, then strip and decode it again.
    uint8_t payload[64] = {};
    Writer writer(payload, sizeof(payload));
    writer.u32(11U);
    uint8_t target[kU256Bytes] = {};
    target[0] = 0x42U;
    writer.u256(target);

    uint8_t frame[128] = {};
    const size_t frame_len =
        makeFrame(frame, sizeof(frame), kMsgSetTarget, true, payload, writer.size());
    ASSERT_TRUE(frame_len > 0U);

    FrameHeader header = {};
    ASSERT_TRUE(decodeFrameHeader(frame, frame_len, &header));
    ASSERT_TRUE(header.isChannelMsg());
    ASSERT_EQ(header.msg_type, kMsgSetTarget);
    ASSERT_EQ(kFrameHeaderBytes + header.msg_length, frame_len);

    SetTarget msg = {};
    ASSERT_EQ(decodeSetTarget(frame + kFrameHeaderBytes, header.msg_length, &msg), ESP_OK);
    ASSERT_EQ(msg.channel_id, 11UL);
    ASSERT_EQ(msg.maximum_target[0], 0x42U);
}

TEST(channel_lifecycle_messages_decode)
{
    const uint8_t close_payload[] = {0x05, 0x00, 0x00, 0x00, 0x04, 'g', 'o', 'n', 'e'};
    CloseChannel close = {};
    ASSERT_EQ(decodeCloseChannel(close_payload, sizeof(close_payload), &close), ESP_OK);
    ASSERT_EQ(close.channel_id, 5U);
    ASSERT_STREQ(close.reason_code, "gone");

    const uint8_t update_payload[] = {0x07, 0x00, 0x00, 0x00, 0x03, 'b', 'a', 'd'};
    UpdateChannelError update = {};
    ASSERT_EQ(decodeUpdateChannelError(update_payload, sizeof(update_payload), &update), ESP_OK);
    ASSERT_EQ(update.channel_id, 7U);
    ASSERT_STREQ(update.error_code, "bad");

    const uint8_t endpoint_payload[] = {0x09, 0x00, 0x00, 0x00};
    ChannelEndpointChanged endpoint = {};
    ASSERT_EQ(decodeChannelEndpointChanged(endpoint_payload, sizeof(endpoint_payload), &endpoint),
              ESP_OK);
    ASSERT_EQ(endpoint.channel_id, 9U);

    ASSERT_EQ(decodeCloseChannel(close_payload, 3U, &close), ESP_ERR_INVALID_SIZE);
}

PM_HOST_TEST_MAIN()
