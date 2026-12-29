// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_stratum_client_errors.cpp
 * @brief Host tests for how the Stratum V1 client ends a session and why
 *
 * Before the pool supervisor, a refused login left the client in AUTHORIZING
 * (or ERROR with the link still up) for good, Stratum error arrays were never
 * parsed, and a stale share looked like any other reject. These tests drive the
 * real StratumClient through its sink interface (onLinkUp / onBytesReceived /
 * onLinkDown) with PoolTransport replaced by a recorder, and check the reason
 * the supervisor reads back from lastFailure().
 */

#include "pool/stratum_client.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "host_test.h"
#include "pool/pool_transport_stub.h"

using namespace PMPool;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

struct ShareLog
{
    int calls;
    bool accepted;
    bool stale;
    char reason[128];
};

ShareLog g_shares = {};

void onShare(const ShareResponse &response, void *ctx)
{
    (void)ctx;
    g_shares.calls++;
    g_shares.accepted = response.accepted;
    g_shares.stale = response.stale;
    (void)std::snprintf(g_shares.reason, sizeof(g_shares.reason), "%s",
                        (response.reason != nullptr) ? response.reason : "(null)");
}

void feed(StratumClient &client, const char *line)
{
    std::string text(line);
    text += "\n";
    std::vector<uint8_t> bytes(text.begin(), text.end());
    (void)client.onBytesReceived(bytes.data(), bytes.size());
}

/// Fresh transport recorder and share log, then connect and send mining.configure (id 1).
void linkUp(StratumClient &client, uint32_t suggest_difficulty = 0U)
{
    pm_test_transport_reset();
    g_shares = ShareLog{};
    client.setShareResponseCallback(onShare, nullptr);

    PoolConfig config = {};
    (void)std::snprintf(config.hostname, sizeof(config.hostname), "pool.example.com");
    config.port = 3333U;
    (void)std::snprintf(config.worker, sizeof(config.worker), "bc1qexample.worker");
    (void)std::snprintf(config.password, sizeof(config.password), "x");
    config.suggest_difficulty = suggest_difficulty;
    ASSERT_TRUE(client.connect(config) == ESP_OK);
    ASSERT_TRUE(client.onLinkUp() == ESP_OK);
}

/// configure accepted (subscribe goes out as id 2), subscribe accepted (authorize as id 3).
void throughSubscribe(StratumClient &client)
{
    feed(
        client,
        R"({"id":1,"result":{"version-rolling":true,"version-rolling.mask":"1fffe000"},"error":null})");
    feed(client, R"({"id":2,"result":[[["mining.notify","ae68"]],"08000002",4],"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZING);
}

void loggedIn(StratumClient &client)
{
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":true,"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

std::string sentText()
{
    return std::string(reinterpret_cast<const char *>(pm_test_transport_sent()),
                       pm_test_transport_sent_len());
}

/// Submit one share and return the request id it went out with.
int submitOne(StratumClient &client)
{
    PMAsic::MiningResult result = {};
    (void)std::snprintf(result.job_id_str, sizeof(result.job_id_str), "a1");
    result.extranonce2_len = 4U;
    const size_t before = pm_test_transport_sent_len();
    ASSERT_TRUE(client.submitShare(result) == ESP_OK);
    const std::string sent = sentText().substr(before);
    const std::string prefix = "{\"id\":";
    ASSERT_TRUE(sent.compare(0U, prefix.size(), prefix) == 0);
    ASSERT_TRUE(sent.find(",\"method\":\"mining.submit\"") != std::string::npos);
    return std::atoi(sent.c_str() + prefix.size());
}

/// Feed a reply line for request id: the text is prefix, the id, then rest.
void feedReply(StratumClient &client, int id, const char *rest)
{
    std::string line = "{\"id\":" + std::to_string(id) + rest;
    feed(client, line.c_str());
}

} // namespace

// ---------------------------------------------------------------------------
// Login and setup refusals end the session
// ---------------------------------------------------------------------------

TEST(refused_login_keeps_the_pools_text_and_drops_the_link)
{
    StratumClient client;
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":null,"error":[24,"Unauthorized worker",null]})");

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "Unauthorized worker");
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(authorize_false_is_a_refused_login)
{
    StratumClient client;
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":false,"error":null})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "login refused");
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(error_object_form_is_parsed)
{
    StratumClient client;
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":null,"error":{"code":24,"message":"Bad user"}})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "Bad user");
}

TEST(refused_subscribe_is_a_protocol_failure)
{
    StratumClient client;
    linkUp(client);
    feed(client, R"({"id":1,"result":{"version-rolling":false},"error":null})");
    feed(client, R"({"id":2,"result":null,"error":[20,"Service unavailable",null]})");

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "subscribe refused: Service unavailable");
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(unusable_extranonce2_size_is_a_protocol_failure)
{
    StratumClient client;
    linkUp(client);
    feed(client, R"({"id":1,"result":{"version-rolling":false},"error":null})");
    feed(client, R"({"id":2,"result":[[["mining.notify","ae68"]],"08000002",0],"error":null})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "unusable extranonce2 size 0");
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(refused_configure_still_subscribes)
{
    StratumClient client;
    linkUp(client);
    feed(client, R"({"id":1,"result":null,"error":[20,"Unsupported method",null]})");

    ASSERT_TRUE(client.getState() == PoolState::SUBSCRIBING);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
    ASSERT_EQ(pm_test_transport_drop_count(), 0U);
    ASSERT_EQ(g_shares.calls, 0);
}

// ---------------------------------------------------------------------------
// Share results
// ---------------------------------------------------------------------------

TEST(code_21_is_a_stale_share)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[21,"Stale share",null]})");

    ASSERT_EQ(g_shares.calls, 1);
    ASSERT_TRUE(!g_shares.accepted);
    ASSERT_TRUE(g_shares.stale);
    ASSERT_STREQ(g_shares.reason, "Stale share");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED); // a reject never ends the session
}

TEST(stale_in_the_text_is_a_stale_share)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"js(,"result":null,"error":[23,"Job not found (=STALE)",null]})js");
    ASSERT_TRUE(g_shares.stale);
}

TEST(low_difficulty_is_rejected_but_not_stale)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[23,"Low difficulty share",null]})");

    ASSERT_TRUE(!g_shares.accepted);
    ASSERT_TRUE(!g_shares.stale);
    ASSERT_STREQ(g_shares.reason, "Low difficulty share");
}

TEST(result_false_is_a_reject_without_a_reason)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":false,"error":null})");

    ASSERT_TRUE(!g_shares.accepted);
    ASSERT_TRUE(!g_shares.stale);
    ASSERT_STREQ(g_shares.reason, "(null)");
}

TEST(accepted_share)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":true,"error":null})");

    ASSERT_EQ(g_shares.calls, 1);
    ASSERT_TRUE(g_shares.accepted);
}

/// Logged in with a suggested difficulty: mining.suggest_difficulty went out as id 4.
void loggedInWithSuggest(StratumClient &client)
{
    linkUp(client, 1024U);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":true,"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
    const std::string sent(reinterpret_cast<const char *>(pm_test_transport_sent()),
                           pm_test_transport_sent_len());
    ASSERT_TRUE(sent.find(R"("id":4,"method":"mining.suggest_difficulty","params":[1024])") !=
                std::string::npos);
}

TEST(authorize_sends_the_configured_suggested_difficulty)
{
    StratumClient client;
    loggedInWithSuggest(client);
}

TEST(a_refused_suggested_difficulty_is_not_a_share_reject)
{
    StratumClient client;
    loggedInWithSuggest(client);
    feed(client, R"({"id":4,"result":null,"error":[20,"Not supported",null]})");

    PoolStats stats = {};
    ASSERT_TRUE(client.getStatistics(&stats) == ESP_OK);
    ASSERT_EQ(g_shares.calls, 0);
    ASSERT_EQ(stats.shares_rejected, 0U);
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
}

TEST(an_acknowledged_suggested_difficulty_is_not_a_share)
{
    StratumClient client;
    loggedInWithSuggest(client);
    feed(client, R"({"id":4,"result":true,"error":null})");

    PoolStats stats = {};
    ASSERT_TRUE(client.getStatistics(&stats) == ESP_OK);
    ASSERT_EQ(g_shares.calls, 0);
    ASSERT_EQ(stats.shares_accepted, 0U);
    ASSERT_EQ(stats.shares_rejected, 0U);

    // The next reply is a share again.
    feedReply(client, submitOne(client), R"(,"result":true,"error":null})");
    ASSERT_EQ(g_shares.calls, 1);
    ASSERT_TRUE(g_shares.accepted);
}

PMAsic::MiningWork g_notified_work = {};

void onWork(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx)
{
    (void)clean_jobs;
    (void)ctx;
    g_notified_work = work;
}

TEST(notify_and_generate_next_work_roll_one_extranonce2_counter)
{
    StratumClient client;
    loggedIn(client); // extranonce2 size 4
    client.setWorkCallback(onWork, nullptr);
    g_notified_work = PMAsic::MiningWork{};
    feed(client, R"({"id":null,"method":"mining.notify","params":["a1",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})");
    ASSERT_EQ(g_notified_work.extranonce2_len, 4U);
    const uint8_t first[4] = {0U, 0U, 0U, 0U};
    ASSERT_TRUE(std::memcmp(g_notified_work.extranonce2, first, 4U) == 0);

    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    const uint8_t second[4] = {0U, 0U, 0U, 1U};
    ASSERT_TRUE(std::memcmp(work.extranonce2, second, 4U) == 0);
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    const uint8_t third[4] = {0U, 0U, 0U, 2U};
    ASSERT_TRUE(std::memcmp(work.extranonce2, third, 4U) == 0);
}

TEST(configure_asks_for_the_bip320_mask)
{
    StratumClient client;
    linkUp(client);
    const std::string sent(reinterpret_cast<const char *>(pm_test_transport_sent()),
                           pm_test_transport_sent_len());
    ASSERT_TRUE(sent.find(R"({"id":1,"method":"mining.configure",)"
                          R"("params":[["version-rolling","subscribe-extranonce"],)"
                          R"({"version-rolling.mask":"1fffe000","version-rolling.min-bit-count":2}]})") !=
                std::string::npos);
}

TEST(a_previous_sessions_login_id_is_not_this_sessions)
{
    StratumClient client;
    loggedIn(client);
    client.onLinkDown(PoolLinkDownReason::PEER_CLOSED);
    (void)client.disconnect();

    // New session: configure (id 4) and subscribe (id 5) are outstanding. An error
    // for the old authorize id 3 is neither a refused login nor a share.
    linkUp(client);
    feed(client, R"({"id":3,"result":null,"error":[24,"Unauthorized worker",null]})");
    ASSERT_EQ(g_shares.calls, 0);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
    ASSERT_TRUE(client.getState() == PoolState::SUBSCRIBING);
}

TEST(a_new_session_forgets_the_previous_pools_job_mask_and_difficulty)
{
    StratumClient client;
    loggedIn(client); // pool A: version rolling 1fffe000, extranonce1 08000002
    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[4096]})");
    feed(client, R"({"id":null,"method":"mining.notify","params":["a1",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})");
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_EQ(telemetry.version_mask, 0x1fffe000U);

    client.onLinkDown(PoolLinkDownReason::PEER_CLOSED);
    (void)client.disconnect();

    // Pool B refuses mining.configure (id 5; A's session ended on its
    // mining.extranonce.subscribe, id 4) and subscribes (id 6) with its own extranonce1.
    linkUp(client);
    feed(client, R"({"id":5,"result":null,"error":[20,"Unsupported method",null]})");
    feed(client, R"({"id":6,"result":[[["mining.notify","b7"]],"0a0b0c0d",4],"error":null})");

    // Until B's first notify there is no job, and A's mask is gone.
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_ERR_NOT_FOUND);
    telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_EQ(telemetry.version_mask, 0U);

    // B's first job is mined at the session default, not A's 4096.
    feed(client, R"({"id":null,"method":"mining.notify","params":["b1",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})");
    work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_TRUE(work.pool_difficulty == 1.0);
}

double g_applied_difficulty = 0.0;

void onDifficulty(double difficulty, void *ctx)
{
    (void)ctx;
    g_applied_difficulty = difficulty;
}

const char *const kNotifyA1 = R"({"id":null,"method":"mining.notify","params":["a1",)"
                              R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                              R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})";

/* A job notified before the pool's first set_difficulty must not be mined at the session default of 1
 * until the next notify, or its shares come back "Difficulty too low". The first difficulty of a
 * session applies at once. */
TEST(the_sessions_first_difficulty_applies_to_a_job_already_notified)
{
    StratumClient client;
    loggedIn(client);
    g_applied_difficulty = 0.0;
    client.setDifficultyCallback(onDifficulty, nullptr);
    feed(client, kNotifyA1);
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_TRUE(work.pool_difficulty == 1.0);

    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[2048]})");
    ASSERT_TRUE(g_applied_difficulty == 2048.0);
    work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_TRUE(work.pool_difficulty == 2048.0);
}

/* Later changes keep Stratum's rule: they apply to the next job, and a second change
 * before that notify replaces the first. */
TEST(a_later_difficulty_waits_for_the_next_notify)
{
    StratumClient client;
    loggedIn(client);
    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[100000]})");
    feed(client, kNotifyA1);
    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[4096]})");
    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[2048]})");
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_TRUE(work.pool_difficulty == 100000.0);

    feed(client, kNotifyA1);
    work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_TRUE(work.pool_difficulty == 2048.0);
}

/* The rolled bits are placed with the mask of the work the hit came from. A
 * mining.set_version_mask that arrives after that work was built must not move them. */
TEST(a_share_is_packed_with_its_works_version_mask)
{
    StratumClient client;
    loggedIn(client); // session mask 1fffe000
    feed(client, R"({"id":null,"method":"mining.set_version_mask","params":["1ffe0000"]})");

    PMAsic::MiningResult result = {};
    (void)std::snprintf(result.job_id_str, sizeof(result.job_id_str), "a1");
    result.extranonce2_len = 4U;
    result.version_bits = 1U;
    result.version_mask = 0x1fffe000U; // the work's mask: bit 0 lands on bit 13
    pm_test_transport_reset();
    ASSERT_TRUE(client.submitShare(result) == ESP_OK);

    const std::string sent(reinterpret_cast<const char *>(pm_test_transport_sent()),
                           pm_test_transport_sent_len());
    ASSERT_TRUE(sent.find(R"("00002000"]})") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Pipelined handshake and reply routing
// ---------------------------------------------------------------------------

/* Older ckpool builds and some proxies never answer mining.configure. If subscribe waited for
 * that reply, such a pool would hit the handshake deadline, reconnect and do the same again,
 * forever. */
TEST(configure_and_subscribe_go_out_together_so_a_silent_pool_still_logs_in)
{
    StratumClient client;
    linkUp(client);
    const std::string sent = sentText();
    ASSERT_TRUE(sent.find(R"({"id":1,"method":"mining.configure")") != std::string::npos);
    ASSERT_TRUE(sent.find(R"({"id":2,"method":"mining.subscribe")") != std::string::npos);
    ASSERT_TRUE(client.getState() == PoolState::SUBSCRIBING);

    // No configure reply at all: the subscribe reply alone leads to authorize.
    feed(client, R"({"id":2,"result":[[["mining.notify","ae68"]],"08000002",4],"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZING);
    feed(client, R"({"id":3,"result":true,"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

TEST(a_late_configure_reply_sets_the_mask_without_a_second_subscribe)
{
    StratumClient client;
    linkUp(client);
    feed(client, R"({"id":2,"result":[[["mining.notify","ae68"]],"08000002",4],"error":null})");
    feed(client, R"({"id":3,"result":true,"error":null})");
    feed(
        client,
        R"({"id":1,"result":{"version-rolling":true,"version-rolling.mask":"1fffe000"},"error":null})");

    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_EQ(telemetry.version_mask, 0x1fffe000U);
    const std::string sent = sentText();
    ASSERT_EQ(sent.find("mining.subscribe"), sent.rfind("mining.subscribe"));
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

/* A pool answering something the client never sent must not move the share counters. */
TEST(a_reply_to_an_unknown_id_is_not_a_share)
{
    StratumClient client;
    loggedIn(client);
    feed(client, R"({"id":77,"result":true,"error":null})");
    feed(client, R"({"id":78,"result":null,"error":[23,"Low difficulty share",null]})");

    PoolStats stats = {};
    ASSERT_TRUE(client.getStatistics(&stats) == ESP_OK);
    ASSERT_EQ(g_shares.calls, 0);
    ASSERT_EQ(stats.shares_accepted, 0U);
    ASSERT_EQ(stats.shares_rejected, 0U);
}

TEST(a_share_reply_counts_once)
{
    StratumClient client;
    loggedIn(client);
    const int id = submitOne(client);
    feedReply(client, id, R"(,"result":true,"error":null})");
    feedReply(client, id, R"(,"result":true,"error":null})");
    ASSERT_EQ(g_shares.calls, 1);
}

TEST(a_previous_sessions_share_reply_is_not_counted)
{
    StratumClient client;
    loggedIn(client);
    const int id = submitOne(client);
    client.onLinkDown(PoolLinkDownReason::PEER_CLOSED);
    (void)client.disconnect();

    linkUp(client);
    feedReply(client, id, R"(,"result":true,"error":null})");
    ASSERT_EQ(g_shares.calls, 0);
}

// ---------------------------------------------------------------------------
// Reject codes
// ---------------------------------------------------------------------------

TEST(a_reject_without_text_gets_the_codes_reason)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[22,null,null]})");
    ASSERT_STREQ(g_shares.reason, "duplicate share");
    ASSERT_TRUE(!g_shares.stale);
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

TEST(unauthorized_share_reject_ends_the_session)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[24,"Unauthorized worker",null]})");

    ASSERT_EQ(g_shares.calls, 1);
    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "Unauthorized worker");
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(invalid_username_share_reject_ends_the_session)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[29,null,null]})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    ASSERT_STREQ(client.lastFailure().detail, "invalid username");
}

TEST(not_subscribed_share_reject_reconnects)
{
    StratumClient client;
    loggedIn(client);
    feedReply(client, submitOne(client), R"(,"result":null,"error":[25,"Not subscribed",null]})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

// ---------------------------------------------------------------------------
// Version mask negotiation
// ---------------------------------------------------------------------------

uint32_t grantedMask(const char *configure_reply)
{
    StratumClient client;
    linkUp(client);
    feed(client, configure_reply);
    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    return telemetry.version_mask;
}

TEST(a_grant_wider_than_bip320_is_trimmed_to_it)
{
    ASSERT_EQ(grantedMask(R"({"id":1,"result":{"version-rolling":true,)"
                          R"("version-rolling.mask":"ffffffff"},"error":null})"),
              0x1fffe000U);
}

TEST(a_narrow_grant_is_kept)
{
    ASSERT_EQ(grantedMask(R"({"id":1,"result":{"version-rolling":true,)"
                          R"("version-rolling.mask":"18000000"},"error":null})"),
              0x18000000U);
}

TEST(a_grant_below_two_bits_turns_rolling_off)
{
    ASSERT_EQ(grantedMask(R"({"id":1,"result":{"version-rolling":true,)"
                          R"("version-rolling.mask":"00002000"},"error":null})"),
              0U);
    ASSERT_EQ(grantedMask(R"({"id":1,"result":{"version-rolling":true,)"
                          R"("version-rolling.mask":"00000000"},"error":null})"),
              0U);
}

TEST(set_version_mask_is_trimmed_to_bip320)
{
    StratumClient client;
    loggedIn(client);
    feed(client, R"({"id":null,"method":"mining.set_version_mask","params":["e0006000"]})");
    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_EQ(telemetry.version_mask, 0x00006000U);
}

// ---------------------------------------------------------------------------
// Work before login
// ---------------------------------------------------------------------------

int g_work_calls = 0;
bool g_work_clean = false;

void countWork(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx)
{
    (void)work;
    (void)ctx;
    g_work_calls++;
    g_work_clean = clean_jobs;
}

TEST(a_job_notified_during_login_is_held_until_authorized)
{
    StratumClient client;
    linkUp(client);
    client.setWorkCallback(countWork, nullptr);
    g_work_calls = 0;

    // Some pools notify before the subscribe reply, when extranonce2 size is unknown.
    feed(client, R"({"id":null,"method":"mining.notify","params":["a1",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",false]})");
    throughSubscribe(client);
    ASSERT_EQ(g_work_calls, 0);

    feed(client, R"({"id":3,"result":true,"error":null})");
    ASSERT_EQ(g_work_calls, 1);
    ASSERT_TRUE(g_work_clean);
}

TEST(a_refused_login_never_dispatches_work)
{
    StratumClient client;
    linkUp(client);
    client.setWorkCallback(countWork, nullptr);
    g_work_calls = 0;
    throughSubscribe(client);
    feed(client, R"({"id":null,"method":"mining.notify","params":["a1",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})");
    feed(client, R"({"id":3,"result":false,"error":null})");
    ASSERT_EQ(g_work_calls, 0);
}

// ---------------------------------------------------------------------------
// Suggested and minimum difficulty
// ---------------------------------------------------------------------------

TEST(a_configured_difficulty_is_also_asked_for_as_the_minimum)
{
    StratumClient client;
    linkUp(client, 2048U);
    ASSERT_TRUE(sentText().find(R"([["version-rolling","subscribe-extranonce","minimum-difficulty"],)"
                                R"({"version-rolling.mask":"1fffe000","version-rolling.min-bit-count":2,)"
                                R"("minimum-difficulty.value":2048}])") != std::string::npos);
}

TEST(without_a_configured_difficulty_the_hashrate_sizes_the_suggestion)
{
    StratumClient client;
    client.reportHashrate(1000000000000ULL); // 1 TH/s: 6,984 at one share per 30 s
    loggedIn(client);
    const std::string sent = sentText();
    ASSERT_TRUE(sent.find(R"("method":"mining.suggest_difficulty","params":[4096])") !=
                std::string::npos);
    ASSERT_TRUE(sent.find("minimum-difficulty") == std::string::npos);
}

TEST(without_a_configured_difficulty_or_a_hashrate_nothing_is_suggested)
{
    StratumClient client;
    loggedIn(client);
    ASSERT_TRUE(sentText().find("mining.suggest_difficulty") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Extranonce subscription
// ---------------------------------------------------------------------------

TEST(authorize_is_followed_by_mining_extranonce_subscribe)
{
    StratumClient client;
    loggedIn(client); // no suggested difficulty: extranonce.subscribe is id 4
    ASSERT_TRUE(sentText().find(R"({"id":4,"method":"mining.extranonce.subscribe","params":[]})") !=
                std::string::npos);
}

TEST(any_extranonce_subscribe_reply_leaves_the_session_alone)
{
    const char *const replies[] = {
        R"({"id":4,"result":true,"error":null})",
        R"({"id":4,"result":false,"error":null})",
        R"({"id":4,"result":null,"error":[20,"Method not found",null]})",
    };
    for (const char *reply : replies)
    {
        StratumClient client;
        loggedIn(client);
        feed(client, reply);
        PoolStats stats = {};
        ASSERT_TRUE(client.getStatistics(&stats) == ESP_OK);
        ASSERT_EQ(g_shares.calls, 0);
        ASSERT_EQ(stats.shares_rejected, 0U);
        ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
        ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
    }
}

TEST(set_extranonce_waits_for_the_next_job_and_starts_it_clean)
{
    StratumClient client;
    loggedIn(client);
    client.setWorkCallback(countWork, nullptr);
    feed(client, kNotifyA1);
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);

    feed(client, R"({"id":null,"method":"mining.set_extranonce","params":["a1b2c3d4e5",6]})");
    // No work on the old job, and its shares are not sent.
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_ERR_NOT_FOUND);
    pm_test_transport_reset();
    PMAsic::MiningResult result = {};
    (void)std::snprintf(result.job_id_str, sizeof(result.job_id_str), "a1");
    result.extranonce2_len = 4U;
    ASSERT_TRUE(client.submitShare(result) == ESP_ERR_INVALID_STATE);
    ASSERT_EQ(pm_test_transport_sent_len(), 0U);

    // The pool's next job (clean_jobs false) replaces everything and uses the new values.
    g_work_calls = 0;
    feed(client, R"({"id":null,"method":"mining.notify","params":["a2",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",false]})");
    ASSERT_EQ(g_work_calls, 1);
    ASSERT_TRUE(g_work_clean);
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_EQ(work.extranonce2_len, 6U);
    const uint8_t prefix[9] = {0x01, 0x00, 0x00, 0x00, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5};
    ASSERT_TRUE(std::memcmp(work.coinbase_prefix, prefix, sizeof(prefix)) == 0);
    ASSERT_TRUE(client.submitShare(result) == ESP_OK);

    // Later jobs keep the pool's clean flag.
    feed(client, R"({"id":null,"method":"mining.notify","params":["a3",)"
                 R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                 R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",false]})");
    ASSERT_FALSE(g_work_clean);
}

TEST(set_extranonce_sends_the_suggested_difficulty_again)
{
    StratumClient client;
    loggedInWithSuggest(client);
    pm_test_transport_reset();
    feed(client, R"({"id":null,"method":"mining.set_extranonce","params":["0a0b",4]})");
    ASSERT_TRUE(sentText().find(R"("method":"mining.suggest_difficulty","params":[1024])") !=
                std::string::npos);
}

// ---------------------------------------------------------------------------
// Requests from the pool
// ---------------------------------------------------------------------------

TEST(subscribe_sends_the_firmware_user_agent)
{
    StratumClient client;
    linkUp(client);
    ASSERT_TRUE(sentText().find(R"({"id":2,"method":"mining.subscribe","params":["PM-Miner/v0.0.0-test"]})") !=
                std::string::npos);
}

TEST(get_version_is_answered_with_the_user_agent)
{
    StratumClient client;
    loggedIn(client);
    pm_test_transport_reset();
    feed(client, R"({"id":901,"method":"client.get_version","params":[]})");
    ASSERT_STREQ(sentText().c_str(),
                 "{\"id\":901,\"result\":\"PM-Miner/v0.0.0-test\",\"error\":null}\n");
}

TEST(ping_is_answered_with_pong_and_a_string_id_is_echoed)
{
    StratumClient client;
    loggedIn(client);
    pm_test_transport_reset();
    feed(client, R"({"id":"p-7","method":"mining.ping","params":[]})");
    ASSERT_STREQ(sentText().c_str(), "{\"id\":\"p-7\",\"result\":\"pong\",\"error\":null}\n");
}

TEST(an_unknown_request_gets_method_not_found)
{
    StratumClient client;
    loggedIn(client);
    pm_test_transport_reset();
    feed(client, R"({"id":12,"method":"mining.probe_something","params":[]})");
    ASSERT_STREQ(sentText().c_str(),
                 "{\"id\":12,\"result\":null,\"error\":[-32601,\"Method not found\",null]}\n");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

TEST(notifications_and_pong_get_no_reply)
{
    StratumClient client;
    loggedIn(client);
    pm_test_transport_reset();
    feed(client, R"({"id":null,"method":"mining.probe_something","params":[]})");
    feed(client, R"({"method":"client.show_message","params":["hello"]})");
    feed(client, R"({"id":5,"method":"mining.pong","params":[]})");
    ASSERT_EQ(pm_test_transport_sent_len(), 0U);
}

TEST(show_message_is_acknowledged_and_kept_for_telemetry)
{
    StratumClient client;
    loggedIn(client);
    pm_test_transport_reset();
    feed(client, R"({"id":31,"method":"client.show_message","params":["Maintenance at 14:00 UTC"]})");
    ASSERT_STREQ(sentText().c_str(), "{\"id\":31,\"result\":true,\"error\":null}\n");

    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_TRUE(telemetry.has_message);
    ASSERT_STREQ(telemetry.message, "Maintenance at 14:00 UTC");

    // Kept across a reconnect to the same pool.
    client.onLinkDown(PoolLinkDownReason::PEER_CLOSED);
    (void)client.disconnect();
    linkUp(client);
    telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_TRUE(telemetry.has_message);
}

TEST(a_long_pool_message_is_cut_not_dropped)
{
    StratumClient client;
    loggedIn(client);
    const std::string text(400U, 'm');
    const std::string line = R"({"id":null,"method":"client.show_message","params":[")" + text + R"("]})";
    feed(client, line.c_str());
    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_TRUE(telemetry.has_message);
    ASSERT_EQ(std::strlen(telemetry.message), kMaxPoolMessageLength - 1U);
}

TEST(another_pools_message_is_not_shown)
{
    StratumClient client;
    loggedIn(client); // pool.example.com
    feed(client, R"({"id":null,"method":"client.show_message","params":["from A"]})");
    (void)client.disconnect();

    pm_test_transport_reset();
    PoolConfig config = {};
    (void)std::snprintf(config.hostname, sizeof(config.hostname), "other.example.net");
    config.port = 3333U;
    (void)std::snprintf(config.worker, sizeof(config.worker), "w");
    ASSERT_TRUE(client.connect(config) == ESP_OK);
    PoolTelemetry telemetry = {};
    ASSERT_TRUE(client.getTelemetry(&telemetry) == ESP_OK);
    ASSERT_FALSE(telemetry.has_message);
}

// ---------------------------------------------------------------------------
// Long lines (OCEAN, P2Pool)
// ---------------------------------------------------------------------------

/* The transport throws away the buffered start of a line longer than its buffer and calls
 * onFramingOverflow(). The rest of that line must not be parsed as a line of its own when its
 * newline arrives. */
TEST(the_tail_of_an_over_long_line_is_not_read_as_a_line)
{
    StratumClient client;
    loggedIn(client);
    g_applied_difficulty = 0.0;
    client.setDifficultyCallback(onDifficulty, nullptr);

    client.onFramingOverflow();
    // The tail arrives in two reads; it happens to parse as JSON.
    std::string part1 = "ffff\",[],\"20000000\"";
    std::vector<uint8_t> bytes1(part1.begin(), part1.end());
    ASSERT_EQ(client.onBytesReceived(bytes1.data(), bytes1.size()), bytes1.size());
    feed(client, R"(]}{"id":null,"method":"mining.set_difficulty","params":[99]})");
    ASSERT_TRUE(g_applied_difficulty == 0.0);

    // The next line is read as usual.
    feed(client, R"({"id":null,"method":"mining.set_difficulty","params":[2048]})");
    ASSERT_TRUE(g_applied_difficulty == 2048.0);
}

TEST(the_line_buffer_holds_a_64_kb_notify)
{
    ASSERT_TRUE(kRecvBufferSize >= 65536U);
    ASSERT_TRUE(kMaxCoinbase2Size >= 32768U);
}

TEST(a_notify_with_a_30_kb_coinb2_is_mined)
{
    StratumClient client;
    loggedIn(client);
    client.setWorkCallback(onWork, nullptr);
    g_notified_work = PMAsic::MiningWork{};

    std::string coinb2(60000U, 'a'); // 30,000 bytes of 0xaa
    std::string line = R"({"id":null,"method":"mining.notify","params":["oc1",)"
                       R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                       R"("01000000",")" +
                       coinb2 + R"(",[],"20000000","1d00ffff","504e86b9",true]})";
    ASSERT_TRUE(line.size() > 4096U);
    feed(client, line.c_str());

    ASSERT_STREQ(g_notified_work.job_id_str, "oc1");
    ASSERT_FALSE(g_notified_work.rebuild_context_valid);

    // Two more jobs alternate the coinb2 slots; each still builds.
    feed(client, kNotifyA1);
    ASSERT_STREQ(g_notified_work.job_id_str, "a1");
    ASSERT_TRUE(g_notified_work.rebuild_context_valid);
    feed(client, line.c_str());
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_OK);
    ASSERT_STREQ(work.job_id_str, "oc1");
}

TEST(a_coinb2_over_32_kb_is_refused)
{
    StratumClient client;
    loggedIn(client);
    client.setWorkCallback(onWork, nullptr);
    g_notified_work = PMAsic::MiningWork{};

    std::string coinb2((kMaxCoinbase2Size + 1U) * 2U, 'b');
    std::string line = R"({"id":null,"method":"mining.notify","params":["big",)"
                       R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                       R"("01000000",")" +
                       coinb2 + R"(",[],"20000000","1d00ffff","504e86b9",true]})";
    feed(client, line.c_str());
    ASSERT_STREQ(g_notified_work.job_id_str, "");
    PMAsic::MiningWork work = {};
    ASSERT_TRUE(client.generateNextWork(&work) == ESP_ERR_NOT_FOUND);
}

// ---------------------------------------------------------------------------
// Link loss, redirects and attempts
// ---------------------------------------------------------------------------

TEST(pool_requested_reconnect_is_recorded_not_slept)
{
    StratumClient client;
    loggedIn(client);
    feed(client,
         R"({"id":null,"method":"client.reconnect","params":["pool2.example.com",3334,5]})");

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    const PoolFailureInfo failure = client.lastFailure();
    ASSERT_TRUE(failure.kind == PoolFailure::REDIRECT);
    ASSERT_STREQ(failure.detail, "pool2.example.com:3334");
    ASSERT_EQ(failure.retry_after_s, 5U);
    ASSERT_STREQ(pm_test_transport_redirect_host(), "pool2.example.com");
    ASSERT_EQ(pm_test_transport_redirect_port(), 3334U);
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(a_redirect_outside_the_pools_domain_is_refused)
{
    StratumClient client;
    loggedIn(client); // pool.example.com
    feed(client, R"({"id":null,"method":"client.reconnect","params":["stratum.evil.net",3333,0]})");

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(client.lastFailure().detail, "redirect to stratum.evil.net refused");
    ASSERT_STREQ(pm_test_transport_redirect_host(), ""); // the next connect is the configured URL
    ASSERT_EQ(pm_test_transport_drop_count(), 1U);
}

TEST(a_redirect_before_login_is_refused)
{
    StratumClient client;
    linkUp(client);
    feed(client, R"({"id":null,"method":"client.reconnect","params":["",3334,0]})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::PROTOCOL);
    ASSERT_STREQ(pm_test_transport_redirect_host(), "");
}

TEST(a_redirect_to_the_same_host_keeps_the_pool)
{
    StratumClient client;
    loggedIn(client);
    feed(client, R"({"id":null,"method":"client.reconnect","params":["",3334,2]})");

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::REDIRECT);
    ASSERT_STREQ(pm_test_transport_redirect_host(), "");  // the transport keeps its own host
    ASSERT_EQ(pm_test_transport_redirect_port(), 3334U);
}

TEST(peer_close_is_a_lost_link)
{
    StratumClient client;
    loggedIn(client);
    client.onLinkDown(PoolLinkDownReason::PEER_CLOSED);

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::LINK_LOST);
    ASSERT_STREQ(client.lastFailure().detail, "connection closed by the pool");
}

TEST(the_first_reason_survives_the_drop_that_follows)
{
    StratumClient client;
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":null,"error":[24,"Unauthorized worker",null]})");
    client.onLinkDown(PoolLinkDownReason::TRANSPORT_ERROR);

    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
}

TEST(local_disconnect_is_not_a_failure)
{
    StratumClient client;
    loggedIn(client);
    client.onLinkDown(PoolLinkDownReason::LOCAL_REQUEST);

    ASSERT_TRUE(client.getState() == PoolState::DISCONNECTED);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
}

TEST(connect_clears_the_previous_reason)
{
    StratumClient client;
    linkUp(client);
    throughSubscribe(client);
    feed(client, R"({"id":3,"result":false,"error":null})");
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::AUTH_REJECTED);
    (void)client.disconnect();

    linkUp(client);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::NONE);
}

TEST(failed_open_reports_the_transport_reason)
{
    StratumClient client;
    pm_test_transport_reset();
    pm_test_transport_fail_open(ESP_ERR_NOT_FOUND,
                                makePoolFailure(PoolFailure::DNS, "pool.example.com"));

    PoolConfig config = {};
    (void)std::snprintf(config.hostname, sizeof(config.hostname), "pool.example.com");
    config.port = 3333U;
    (void)std::snprintf(config.worker, sizeof(config.worker), "w");
    ASSERT_TRUE(client.connect(config) == ESP_ERR_NOT_FOUND);

    ASSERT_TRUE(client.getState() == PoolState::ERROR);
    ASSERT_TRUE(client.lastFailure().kind == PoolFailure::DNS);
    ASSERT_STREQ(client.lastFailure().detail, "pool.example.com");
    pm_test_transport_reset();
}

PM_HOST_TEST_MAIN()
