// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_sv2_client_version_rolling.cpp
 * @brief Host tests for Stratum V2 version rolling negotiation and propagation
 *
 * SetupConnection with flags = 0 is legal, but it lets a server clear
 * version_rolling_allowed on every job, answering SetupConnection.Success with
 * REQUIRES_FIXED_VERSION. The ASIC then has only the nonce range to search and
 * the BIP320 bits sit frozen at whatever the pool chose.
 *
 * These tests drive the real Sv2Client through its public sink interface
 * (onLinkUp / onBytesReceived) with PoolTransport replaced by a recorder, so
 * they cover both halves of the story: the flag actually goes out on the wire,
 * and a job's version_rolling_allowed reaches MiningWork::version_mask.
 *
 * Server->client frames are hand-built here rather than round-tripped through
 * the codec, so the wire layout is pinned independently of the encoder.
 */

#include "pool/sv2/sv2_client.h"
#include "pool/sv2/sv2_codec.h"
#include "pool/sv2/sv2_messages.h"
#include "pool/stratum_work.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_test.h"
#include "pool/pool_transport_stub.h"

using namespace PMPool;
using namespace PMPool::Sv2;

namespace
{

/// Little-endian writer for hand-built server frames.
struct FrameBuilder
{
    uint8_t buf[1024];
    size_t len = 0U;

    void u8v(uint8_t v)
    {
        buf[len++] = v;
    }
    void u16v(uint16_t v)
    {
        buf[len++] = static_cast<uint8_t>(v & 0xFFU);
        buf[len++] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    }
    void u32v(uint32_t v)
    {
        for (int i = 0; i < 4; i++)
        {
            buf[len++] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFU);
        }
    }
    void bytes(const uint8_t *d, size_t n)
    {
        std::memcpy(buf + len, d, n);
        len += n;
    }
    void fill(uint8_t value, size_t n)
    {
        std::memset(buf + len, value, n);
        len += n;
    }
};

/// Wrap a payload in the 6-byte SV2 frame header (ext u16, type u8, len u24).
size_t frame(uint8_t *out, uint8_t msg_type, const uint8_t *payload, size_t payload_len,
             bool channel_msg = false)
{
    const uint16_t ext = channel_msg ? kChannelMsgBit : 0U;
    out[0] = static_cast<uint8_t>(ext & 0xFFU);
    out[1] = static_cast<uint8_t>((ext >> 8) & 0xFFU);
    out[2] = msg_type;
    out[3] = static_cast<uint8_t>(payload_len & 0xFFU);
    out[4] = static_cast<uint8_t>((payload_len >> 8) & 0xFFU);
    out[5] = static_cast<uint8_t>((payload_len >> 16) & 0xFFU);
    std::memcpy(out + 6, payload, payload_len);
    return 6U + payload_len;
}

PoolConfig plaintextConfig()
{
    PoolConfig cfg = {};
    std::snprintf(cfg.hostname, sizeof(cfg.hostname), "pool.example.test");
    cfg.port = 34254U;
    std::snprintf(cfg.worker, sizeof(cfg.worker), "bc1qexample.worker");
    std::snprintf(cfg.password, sizeof(cfg.password), "x");
    cfg.use_noise = false; // plaintext, so SetupConnection goes out in the clear
    return cfg;
}

/// Feed a frame to the client and assert it consumed all of it.
void feed(Sv2Client &client, const uint8_t *data, size_t len)
{
    uint8_t scratch[1024];
    std::memcpy(scratch, data, len);
    const size_t consumed = client.onBytesReceived(scratch, len);
    ASSERT_EQ(consumed, len);
}

/// SetupConnection.Success(used_version, flags)
void feedSetupSuccess(Sv2Client &client, uint32_t server_flags)
{
    FrameBuilder p;
    p.u16v(kProtocolVersion);
    p.u32v(server_flags);
    uint8_t out[64];
    const size_t n = frame(out, kMsgSetupConnectionSuccess, p.buf, p.len);
    feed(client, out, n);
}

/// OpenExtendedMiningChannel.Success for channel 1 with a 4-byte prefix.
void feedChannelSuccess(Sv2Client &client)
{
    FrameBuilder p;
    p.u32v(1U);            // request_id
    p.u32v(1U);            // channel_id
    p.fill(0xFFU, 32);     // target
    p.u16v(8U);            // extranonce_size
    p.u8v(4U);             // extranonce_prefix length
    p.u32v(0x11223344U);   // extranonce_prefix
    p.u32v(0U);            // group_channel_id
    uint8_t out[128];
    const size_t n = frame(out, kMsgOpenExtendedMiningChannelSuccess, p.buf, p.len, true);
    feed(client, out, n);
}

/// SetNewPrevHash so the client has a prevhash and can build work.
void feedSetNewPrevHash(Sv2Client &client, uint32_t job_id)
{
    FrameBuilder p;
    p.u32v(1U);            // channel_id
    p.u32v(job_id);        // job_id
    p.fill(0xABU, 32);     // prev_hash
    p.u32v(1700000000U);   // min_ntime
    p.u32v(0x1D00FFFFU);   // nbits
    uint8_t out[128];
    const size_t n = frame(out, kMsgSetNewPrevHash, p.buf, p.len, true);
    feed(client, out, n);
}

/// NewExtendedMiningJob with the version-rolling permission under test.
void feedExtendedJob(Sv2Client &client, uint32_t job_id, bool version_rolling_allowed)
{
    FrameBuilder p;
    p.u32v(1U);                    // channel_id
    p.u32v(job_id);                // job_id
    p.u8v(1U);                     // min_ntime present
    p.u32v(1700000000U);           // min_ntime
    p.u32v(0x20000000U);           // version
    p.u8v(version_rolling_allowed ? 1U : 0U);
    p.u8v(1U);                     // merkle_path count
    p.fill(0xCDU, 32);             // merkle branch
    p.u16v(8U);                    // coinbase_tx_prefix length
    p.fill(0x01U, 8);
    p.u16v(8U);                    // coinbase_tx_suffix length
    p.fill(0x02U, 8);
    uint8_t out[256];
    const size_t n = frame(out, kMsgNewExtendedMiningJob, p.buf, p.len, true);
    feed(client, out, n);
}

/// Bring a client all the way to "has an active job" for the given permission.
void driveToActiveJob(Sv2Client &client, bool version_rolling_allowed)
{
    pm_test_transport_reset();
    const PoolConfig cfg = plaintextConfig();
    ASSERT_EQ(client.connect(cfg), ESP_OK);
    ASSERT_EQ(client.onLinkUp(), ESP_OK);
    feedSetupSuccess(client, 0U);
    feedChannelSuccess(client);
    feedExtendedJob(client, 7U, version_rolling_allowed);
    feedSetNewPrevHash(client, 7U);
}

} // namespace

// ============================================================================
// SetupConnection flags on the wire
// ============================================================================

/* Without rolling the search space is far smaller: REQUIRES_VERSION_ROLLING
 * must actually reach the server, not merely exist as a constant. */
TEST(setup_connection_requests_version_rolling)
{
    pm_test_transport_reset();
    Sv2Client client;
    const PoolConfig cfg = plaintextConfig();
    ASSERT_EQ(client.connect(cfg), ESP_OK);
    ASSERT_EQ(client.onLinkUp(), ESP_OK);

    const uint8_t *sent = pm_test_transport_sent();
    ASSERT_TRUE(pm_test_transport_sent_len() > kFrameHeaderBytes);

    FrameHeader header = {};
    ASSERT_TRUE(decodeFrameHeader(sent, pm_test_transport_sent_len(), &header));
    ASSERT_EQ(header.msg_type, kMsgSetupConnection);

    // payload: protocol u8, min_version u16, max_version u16, flags u32
    const uint8_t *payload = sent + kFrameHeaderBytes;
    ASSERT_EQ(payload[0], kProtocolMining);
    const uint16_t min_version = static_cast<uint16_t>(payload[1] | (payload[2] << 8));
    const uint16_t max_version = static_cast<uint16_t>(payload[3] | (payload[4] << 8));
    ASSERT_EQ(min_version, kProtocolVersion);
    ASSERT_EQ(max_version, kProtocolVersion);

    const uint32_t flags = static_cast<uint32_t>(payload[5]) |
                           (static_cast<uint32_t>(payload[6]) << 8) |
                           (static_cast<uint32_t>(payload[7]) << 16) |
                           (static_cast<uint32_t>(payload[8]) << 24);

    ASSERT_TRUE((flags & kSetupFlagRequiresVersionRolling) != 0U);
}

/* The device handles extended jobs and selects its own work, so claiming
 * either of these would make a pool serve the wrong thing. */
TEST(setup_connection_does_not_request_standard_jobs_or_work_selection)
{
    pm_test_transport_reset();
    Sv2Client client;
    const PoolConfig cfg = plaintextConfig();
    ASSERT_EQ(client.connect(cfg), ESP_OK);
    ASSERT_EQ(client.onLinkUp(), ESP_OK);

    const uint8_t *payload = pm_test_transport_sent() + kFrameHeaderBytes;
    const uint32_t flags = static_cast<uint32_t>(payload[5]) |
                           (static_cast<uint32_t>(payload[6]) << 8) |
                           (static_cast<uint32_t>(payload[7]) << 16) |
                           (static_cast<uint32_t>(payload[8]) << 24);

    ASSERT_EQ(flags & kSetupFlagRequiresStandardJobs, 0UL);
    ASSERT_EQ(flags & kSetupFlagRequiresWorkSelection, 0UL);
}

// ============================================================================
// version_rolling_allowed -> MiningWork::version_mask
// ============================================================================

/* With rolling permitted the ASIC must be handed the BIP320 mask, which is
 * what actually widens the search space. */
TEST(job_allowing_version_rolling_sets_the_bip320_mask)
{
    Sv2Client client;
    driveToActiveJob(client, true);

    PMAsic::MiningWork work = {};
    ASSERT_EQ(client.generateNextWork(&work), ESP_OK);
    ASSERT_EQ(work.version_mask, kBip320VersionRollingMask);
    ASSERT_EQ(work.version_mask, 0x1FFFE000UL);
}

/* A pool is entitled to forbid rolling; the device must then leave the version
 * alone rather than rolling bits the pool did not sanction. */
TEST(job_forbidding_version_rolling_clears_the_mask)
{
    Sv2Client client;
    driveToActiveJob(client, false);

    PMAsic::MiningWork work = {};
    ASSERT_EQ(client.generateNextWork(&work), ESP_OK);
    ASSERT_EQ(work.version_mask, 0UL);
}

/* The mask is per job, so a pool that changes its mind mid-session must be
 * followed rather than latched. */
TEST(version_mask_follows_a_later_job)
{
    Sv2Client client;
    driveToActiveJob(client, true);

    PMAsic::MiningWork rolling = {};
    ASSERT_EQ(client.generateNextWork(&rolling), ESP_OK);
    ASSERT_EQ(rolling.version_mask, kBip320VersionRollingMask);

    feedExtendedJob(client, 8U, false);
    feedSetNewPrevHash(client, 8U);

    PMAsic::MiningWork fixed = {};
    ASSERT_EQ(client.generateNextWork(&fixed), ESP_OK);
    ASSERT_EQ(fixed.version_mask, 0UL);
}

/* The rollable extranonce bytes count up big-endian from the last byte, one
 * step per piece of work (the job activation took the first value). */
TEST(extended_channel_work_rolls_the_extranonce_big_endian)
{
    Sv2Client client;
    driveToActiveJob(client, true);

    PMAsic::MiningWork first = {};
    PMAsic::MiningWork second = {};
    ASSERT_EQ(client.generateNextWork(&first), ESP_OK);
    ASSERT_EQ(client.generateNextWork(&second), ESP_OK);
    ASSERT_EQ(first.extranonce2_len, 8U);
    ASSERT_EQ(second.extranonce2_len, 8U);
    ASSERT_EQ(first.extranonce2[7], 1U);
    ASSERT_EQ(second.extranonce2[7], 2U);
    ASSERT_TRUE(std::memcmp(first.extranonce2, second.extranonce2, 7U) == 0);
    ASSERT_EQ(first.extranonce2[0], 0U);
}

TEST(telemetry_reports_the_negotiated_mask)
{
    Sv2Client client;
    driveToActiveJob(client, true);

    PoolTelemetry telemetry = {};
    ASSERT_EQ(client.getTelemetry(&telemetry), ESP_OK);
    ASSERT_TRUE(telemetry.has_version_mask);
    ASSERT_EQ(telemetry.version_mask, kBip320VersionRollingMask);
    ASSERT_EQ(telemetry.protocol, PoolProtocol::STRATUM_V2);
}

// ============================================================================
// Reconnect stays within the configured pool
// ============================================================================

void feedReconnect(Sv2Client &client, const char *host, uint16_t port)
{
    FrameBuilder p;
    const size_t host_len = std::strlen(host);
    p.u8v(static_cast<uint8_t>(host_len));
    p.bytes(reinterpret_cast<const uint8_t *>(host), host_len);
    p.u16v(port);
    uint8_t out[300];
    const size_t n = frame(out, kMsgReconnect, p.buf, p.len);
    feed(client, out, n);
}

TEST(reconnect_within_the_pools_domain_is_followed)
{
    Sv2Client client;
    driveToActiveJob(client, true); // pool.example.test
    feedReconnect(client, "eu.pool.example.test", 34255U);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::REDIRECT);
    ASSERT_STREQ(pm_test_transport_redirect_host(), "eu.pool.example.test");
}

TEST(reconnect_outside_the_pools_domain_is_refused)
{
    Sv2Client client;
    driveToActiveJob(client, true);
    feedReconnect(client, "pool.attacker.test", 34254U);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "redirect to pool.attacker.test refused");
    ASSERT_STREQ(pm_test_transport_redirect_host(), "");
}

// ============================================================================
// Flags, errors and channel lifecycle
// ============================================================================

/// Frame with the payload as a string (STR0_255) after a u32.
void feedU32Str(Sv2Client &client, uint8_t type, uint32_t value, const char *text, bool channel_msg)
{
    FrameBuilder p;
    p.u32v(value);
    const size_t n_text = std::strlen(text);
    p.u8v(static_cast<uint8_t>(n_text));
    p.bytes(reinterpret_cast<const uint8_t *>(text), n_text);
    uint8_t out[300];
    const size_t n = frame(out, type, p.buf, p.len, channel_msg);
    feed(client, out, n);
}

/// Payload of the last frame of a type the client sent, or nullptr.
const uint8_t *lastSentPayload(uint8_t type, size_t *out_len)
{
    const uint8_t *sent = pm_test_transport_sent();
    const size_t total = pm_test_transport_sent_len();
    const uint8_t *found = nullptr;
    size_t pos = 0U;
    while (pos + kFrameHeaderBytes <= total)
    {
        FrameHeader header = {};
        if (!decodeFrameHeader(sent + pos, total - pos, &header))
        {
            break;
        }
        const size_t payload_len = header.msg_length;
        if (header.msg_type == type)
        {
            found = sent + pos + kFrameHeaderBytes;
            *out_len = payload_len;
        }
        pos += kFrameHeaderBytes + payload_len;
    }
    return found;
}

int g_sv2_work_calls = 0;

void countSv2Work(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx)
{
    (void)work;
    (void)clean_jobs;
    (void)ctx;
    g_sv2_work_calls++;
}

void openSession(Sv2Client &client, uint32_t server_flags)
{
    pm_test_transport_reset();
    const PoolConfig cfg = plaintextConfig();
    ASSERT_EQ(client.connect(cfg), ESP_OK);
    ASSERT_EQ(client.onLinkUp(), ESP_OK);
    feedSetupSuccess(client, server_flags);
}

TEST(requires_fixed_version_turns_version_rolling_off)
{
    Sv2Client client;
    openSession(client, kSetupSuccessFlagRequiresFixedVersion);
    feedChannelSuccess(client);
    feedExtendedJob(client, 7U, true);
    feedSetNewPrevHash(client, 7U);

    PMAsic::MiningWork work = {};
    ASSERT_EQ(client.generateNextWork(&work), ESP_OK);
    ASSERT_EQ(work.version_mask, 0U);
    PoolTelemetry telemetry = {};
    ASSERT_EQ(client.getTelemetry(&telemetry), ESP_OK);
    ASSERT_EQ(telemetry.version_mask, 0U);
}

TEST(setup_refusals_that_mean_the_wrong_pool_are_configuration_failures)
{
    for (const char *code : {"unsupported-protocol", "protocol-version-mismatch",
                             "unsupported-feature-flags"})
    {
        Sv2Client client;
        pm_test_transport_reset();
        const PoolConfig cfg = plaintextConfig();
        ASSERT_EQ(client.connect(cfg), ESP_OK);
        ASSERT_EQ(client.onLinkUp(), ESP_OK);
        feedU32Str(client, kMsgSetupConnectionError, 0U, code, false);
        ASSERT_TRUE(client.lastFailure().kind == PoolFailure::CONFIG);
    }
    Sv2Client other;
    pm_test_transport_reset();
    const PoolConfig cfg = plaintextConfig();
    ASSERT_EQ(other.connect(cfg), ESP_OK);
    ASSERT_EQ(other.onLinkUp(), ESP_OK);
    feedU32Str(other, kMsgSetupConnectionError, 0U, "busy", false);
    ASSERT_TRUE(other.lastFailure().kind == PoolFailure::PROTOCOL);
}

TEST(unknown_user_is_a_refused_login_without_a_standard_retry)
{
    Sv2Client client;
    openSession(client, 0U);
    const size_t before = pm_test_transport_sent_len();
    feedU32Str(client, kMsgOpenMiningChannelError, 1U, "unknown-user", true);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "unknown-user");
    ASSERT_EQ(pm_test_transport_sent_len(), before); // nothing re-sent
}

TEST(max_target_out_of_range_reopens_once_without_a_floor)
{
    Sv2Client client;
    openSession(client, 0U); // OpenExtendedMiningChannel request 1
    feedU32Str(client, kMsgOpenMiningChannelError, 1U, "max-target-out-of-range", true);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);

    size_t len = 0U;
    const uint8_t *payload = lastSentPayload(kMsgOpenExtendedMiningChannel, &len);
    ASSERT_TRUE(payload != nullptr);
    ASSERT_EQ(payload[0], 2U); // request_id 2
    const size_t identity_len = payload[4];
    const uint8_t *max_target = payload + 4U + 1U + identity_len + 4U;
    for (size_t i = 0U; i < 32U; i++)
    {
        ASSERT_EQ(max_target[i], 0xFFU);
    }
}

TEST(a_channel_error_for_another_request_is_ignored)
{
    Sv2Client client;
    openSession(client, 0U); // request 1 outstanding
    feedU32Str(client, kMsgOpenMiningChannelError, 9U, "unknown-user", true);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
}

TEST(set_new_prev_hash_drops_the_other_cached_jobs)
{
    Sv2Client client;
    openSession(client, 0U);
    client.setWorkCallback(countSv2Work, nullptr);
    feedChannelSuccess(client);
    // Two future jobs (no min_ntime), then the block moves on with job 7.
    for (uint32_t job_id : {7U, 8U})
    {
        FrameBuilder p;
        p.u32v(1U);
        p.u32v(job_id);
        p.u8v(0U); // future
        p.u32v(0x20000000U);
        p.u8v(1U);
        p.u8v(0U); // merkle path count
        p.u16v(4U);
        p.fill(0x01U, 4);
        p.u16v(4U);
        p.fill(0x02U, 4);
        uint8_t out[128];
        const size_t n = frame(out, kMsgNewExtendedMiningJob, p.buf, p.len, true);
        feed(client, out, n);
    }
    g_sv2_work_calls = 0;
    feedSetNewPrevHash(client, 7U);
    ASSERT_EQ(g_sv2_work_calls, 1);
    feedSetNewPrevHash(client, 8U); // built on the old block: gone
    ASSERT_EQ(g_sv2_work_calls, 1);
}

TEST(jobs_for_another_channel_are_ignored)
{
    Sv2Client client;
    openSession(client, 0U);
    client.setWorkCallback(countSv2Work, nullptr);
    feedChannelSuccess(client); // channel 1
    FrameBuilder p;
    p.u32v(2U); // another channel
    p.u32v(9U);
    p.u8v(1U);
    p.u32v(1700000000U);
    p.u32v(0x20000000U);
    p.u8v(1U);
    p.u8v(0U);
    p.u16v(4U);
    p.fill(0x01U, 4);
    p.u16v(4U);
    p.fill(0x02U, 4);
    uint8_t out[128];
    const size_t n = frame(out, kMsgNewExtendedMiningJob, p.buf, p.len, true);
    feed(client, out, n);
    g_sv2_work_calls = 0;
    feedSetNewPrevHash(client, 9U);
    ASSERT_EQ(g_sv2_work_calls, 0);
}

TEST(acks_for_another_channel_are_not_counted)
{
    Sv2Client client;
    driveToActiveJob(client, true); // channel 1
    FrameBuilder p;
    p.u32v(2U);  // channel
    p.u32v(5U);  // last_sequence_number
    p.u32v(3U);  // new_submits_accepted_count
    p.fill(0U, 8); // new_shares_sum (u64)
    uint8_t out[64];
    const size_t n = frame(out, kMsgSubmitSharesSuccess, p.buf, p.len, true);
    feed(client, out, n);
    PoolStats stats = {};
    ASSERT_EQ(client.getStatistics(&stats), ESP_OK);
    ASSERT_EQ(stats.shares_accepted, 0U);
}

TEST(invalid_channel_id_reject_reopens_the_session)
{
    Sv2Client client;
    driveToActiveJob(client, true);
    FrameBuilder p;
    p.u32v(1U); // channel
    p.u32v(0U); // sequence
    const char *code = "invalid-channel-id";
    p.u8v(static_cast<uint8_t>(std::strlen(code)));
    p.bytes(reinterpret_cast<const uint8_t *>(code), std::strlen(code));
    uint8_t out[64];
    const size_t n = frame(out, kMsgSubmitSharesError, p.buf, p.len, true);
    feed(client, out, n);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "pool lost the channel");
}

TEST(close_channel_ends_the_session_and_others_channels_do_not)
{
    Sv2Client client;
    driveToActiveJob(client, true);
    feedU32Str(client, kMsgCloseChannel, 2U, "not ours", true);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
    feedU32Str(client, kMsgCloseChannel, 1U, "maintenance", true);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "channel closed: maintenance");
}

TEST(channel_endpoint_changed_reopens_the_session)
{
    Sv2Client client;
    driveToActiveJob(client, true);
    FrameBuilder p;
    p.u32v(1U);
    uint8_t out[32];
    const size_t n = frame(out, kMsgChannelEndpointChanged, p.buf, p.len, true);
    feed(client, out, n);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
}

TEST(update_channel_follows_a_hashrate_drift_after_a_minute)
{
    test_stubs::timer::setTimeUs(1000000000LL);
    Sv2Client client;
    driveToActiveJob(client, true);
    pm_test_transport_reset();
    client.reportHashrate(1000000000000ULL); // first report goes out
    size_t len = 0U;
    ASSERT_TRUE(lastSentPayload(kMsgUpdateChannel, &len) != nullptr);

    pm_test_transport_reset();
    test_stubs::timer::advanceTimeUs(30LL * 1000000LL);
    client.reportHashrate(1300000000000ULL); // +30 %, but only 30 s later
    ASSERT_TRUE(lastSentPayload(kMsgUpdateChannel, &len) == nullptr);

    test_stubs::timer::advanceTimeUs(31LL * 1000000LL);
    client.reportHashrate(1300000000000ULL); // 61 s: reported
    ASSERT_TRUE(lastSentPayload(kMsgUpdateChannel, &len) != nullptr);

    pm_test_transport_reset();
    test_stubs::timer::advanceTimeUs(120LL * 1000000LL);
    client.reportHashrate(1350000000000ULL); // within 10 %: waits for the 300 s refresh
    ASSERT_TRUE(lastSentPayload(kMsgUpdateChannel, &len) == nullptr);
}

PM_HOST_TEST_MAIN()
