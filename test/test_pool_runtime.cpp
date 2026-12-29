// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pool_runtime.cpp
 * @brief Host tests for the pool runtime: PoolRuntime and PoolController
 *
 * PoolController owns one PoolRuntime, which system_init hands to the gateway
 * through GatewayDeps; the first tests pin what a reader sees before and after
 * the stratum control code writes it. The PoolController tests drive one
 * supervisor step at a time (stratum_ctl's loop body) against the real pool
 * clients, supervisor, NVS-backed settings and fault registry, with the
 * transport replaced by a recorder and the mining coordinator by a fake port.
 */

#include "pool/stratum_runtime.h"
#include "pool/pool_controller.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "core/config_manager.h"
#include "core/connectivity_notifier.h"
#include "core/fault_registry.h"
#include "esp_timer.h"
#include "host_test.h"
#include "nvs_flash.h"
#include "pool/pool_nvs_keys.h"
#include "pool/pool_transport_stub.h"

using namespace PMPool;

namespace
{

/// Never dereferenced: the runtime only stores and returns the pointer.
alignas(8) unsigned char g_client_a[8];
alignas(8) unsigned char g_client_b[8];

IPoolClient *clientA()
{
    return reinterpret_cast<IPoolClient *>(g_client_a);
}

IPoolClient *clientB()
{
    return reinterpret_cast<IPoolClient *>(g_client_b);
}

} // namespace

TEST(fresh_runtime_has_no_client_and_nothing_published)
{
    const PoolRuntime runtime;
    ASSERT_TRUE(runtime.activeClient() == nullptr);
    const PoolRuntimeStatus status = runtime.status();
    ASSERT_FALSE(status.published);
    ASSERT_FALSE(status.supervisor.active);
    ASSERT_EQ(status.url[0], '\0');
    ASSERT_EQ(status.username[0], '\0');
}

TEST(active_client_follows_the_last_set)
{
    PoolRuntime runtime;
    runtime.setActiveClient(clientA());
    ASSERT_TRUE(runtime.activeClient() == clientA());
    runtime.setActiveClient(clientB());
    ASSERT_TRUE(runtime.activeClient() == clientB());
    runtime.setActiveClient(nullptr);
    ASSERT_TRUE(runtime.activeClient() == nullptr);
}

TEST(publish_marks_published_and_copies_the_status)
{
    PoolRuntime runtime;
    PoolRuntimeStatus status = {};
    status.published = false; // the publisher never sets it; publishStatus does
    status.supervisor.active = true;
    status.supervisor.target = PoolTarget::FALLBACK;
    (void)std::snprintf(status.url, sizeof(status.url), "%s", "stratum+tcp://pool:3333");
    (void)std::snprintf(status.username, sizeof(status.username), "%s", "worker.1");
    runtime.publishStatus(status);

    // The caller's copy is not the stored one.
    (void)std::snprintf(status.url, sizeof(status.url), "%s", "changed");

    const PoolRuntimeStatus seen = runtime.status();
    ASSERT_TRUE(seen.published);
    ASSERT_TRUE(seen.supervisor.active);
    ASSERT_TRUE(seen.supervisor.target == PoolTarget::FALLBACK);
    ASSERT_STREQ(seen.url, "stratum+tcp://pool:3333");
    ASSERT_STREQ(seen.username, "worker.1");
}

TEST(two_runtimes_do_not_share_state)
{
    PoolRuntime first;
    PoolRuntime second;
    first.setActiveClient(clientA());
    PoolRuntimeStatus status = {};
    first.publishStatus(status);
    ASSERT_TRUE(second.activeClient() == nullptr);
    ASSERT_FALSE(second.status().published);
}

// ---------------------------------------------------------------------------
// PoolController
// ---------------------------------------------------------------------------

namespace
{

constexpr uint32_t kPrimaryDifficulty = 512U;
constexpr uint32_t kFallbackDifficulty = 2048U;

/// Board defaults the controller falls back to; tests set NVS over them.
BoardConfig::PoolConfig g_board_pools = {
    {"stratum+tcp://primary.example.com:3333", "worker1", "x", kPrimaryDifficulty, false},
    {"", "", "x", 0U, false},
};

/// MiningCoordinator stand-in: records what the pool runtime tells the mining side.
class FakeMiningPort final : public IPoolMiningPort
{
  public:
    void setHitDifficulty(uint32_t difficulty) override
    {
        hit_difficulty = difficulty;
        connects++;
    }
    void routeSharesTo(IPoolClient *client) override
    {
        routes.push_back(client);
    }
    void onNewWork(const PMAsic::MiningWork &work, bool clean_jobs) override
    {
        (void)work;
        (void)clean_jobs;
        new_work++;
    }
    uint64_t totalHashrate() const override
    {
        return 1000000000ULL;
    }
    bool wantsHostWorkQueue() const override
    {
        return false;
    }
    void onDifficultyChange(double difficulty) override
    {
        last_difficulty = difficulty;
    }
    void onShareResult(bool accepted, bool stale) override
    {
        (void)stale;
        if (accepted)
        {
            accepted_count++;
        }
        else
        {
            rejected_count++;
        }
    }
    bool isHashGatedForNoWork() const override
    {
        return gated;
    }

    uint32_t hit_difficulty = 0U;
    int connects = 0;
    std::vector<IPoolClient *> routes;
    int new_work = 0;
    double last_difficulty = 0.0;
    int accepted_count = 0;
    int rejected_count = 0;
    bool gated = false;
};

/// One controller over fresh NVS, faults, transport recorder and clock; network down.
struct Rig
{
    std::unique_ptr<PoolController::ExtState> ext;
    std::unique_ptr<PoolController> controller;
    FakeMiningPort port;

    Rig()
    {
        test_stubs::nvs::reset();
        if (PMCore::ConfigManager::instance().initialize("pm_miner") != ESP_OK)
        {
            throw 1;
        }
        PMCore::FaultRegistry::instance().resetForTest();
        pm_test_transport_reset();
        test_stubs::timer::setTimeUs(1000000LL);
        PMCore::ConnectivityNotifier::instance().publishNetworkState(
            PMCore::NetworkConnectivityState::DOWN);
        PMCore::ConnectivityNotifier::instance().setPoolFallbackActive(false);
        g_board_pools.fallback.url = "";
        g_board_pools.fallback.username = "";
        g_board_pools.fallback.suggest_difficulty = 0U;
        ext = std::make_unique<PoolController::ExtState>();
        controller = std::make_unique<PoolController>(*ext);
    }

    void bind()
    {
        controller->bind({&port, nullptr});
    }

    void networkUp()
    {
        PMCore::ConnectivityNotifier::instance().publishNetworkState(
            PMCore::NetworkConnectivityState::UP);
        controller->step(PoolController::kEventNetwork);
    }

    void advanceAndStep(uint32_t ms)
    {
        test_stubs::timer::advanceTimeUs(static_cast<int64_t>(ms) * 1000LL);
        controller->step(0U);
    }

    PoolRuntimeStatus status() const
    {
        return controller->runtime().status();
    }

    StratumClient *v1() const
    {
        return static_cast<StratumClient *>(controller->runtime().activeClient());
    }
};

void feed(IPoolProtocolSink &sink, const char *line)
{
    std::string text(line);
    text += "\n";
    std::vector<uint8_t> bytes(text.begin(), text.end());
    (void)sink.onBytesReceived(bytes.data(), bytes.size());
}

/// Log the V1 client in: configure, subscribe and authorize accepted.
void logIn(StratumClient &client)
{
    ASSERT_TRUE(client.onLinkUp() == ESP_OK);
    feed(client,
         R"({"id":1,"result":{"version-rolling":true,"version-rolling.mask":"1fffe000"},"error":null})");
    feed(client, R"({"id":2,"result":[[["mining.notify","ae68"]],"08000002",4],"error":null})");
    feed(client, R"({"id":3,"result":true,"error":null})");
    ASSERT_TRUE(client.getState() == PoolState::AUTHORIZED);
}

/// Submit one share and feed the pool's reply to it (rest follows the id).
void submitAndReply(StratumClient &client, const char *rest)
{
    PMAsic::MiningResult result = {};
    (void)std::snprintf(result.job_id_str, sizeof(result.job_id_str), "a1");
    result.extranonce2_len = 4U;
    const size_t before = pm_test_transport_sent_len();
    ASSERT_TRUE(client.submitShare(result) == ESP_OK);
    const std::string sent(reinterpret_cast<const char *>(pm_test_transport_sent()) + before,
                           pm_test_transport_sent_len() - before);
    const std::string prefix = "{\"id\":";
    ASSERT_TRUE(sent.compare(0U, prefix.size(), prefix) == 0);
    const std::string line = prefix + std::to_string(std::atoi(sent.c_str() + prefix.size())) + rest;
    feed(client, line.c_str());
}

} // namespace

namespace BoardConfig
{
const PoolConfig *getPoolConfig()
{
    return &g_board_pools;
}
} // namespace BoardConfig

TEST(controller_connect_waits_for_the_mining_side)
{
    Rig rig;
    rig.networkUp();

    // Not bound: the attempt fails as "mining not ready" and nothing is attached.
    ASSERT_TRUE(rig.controller->runtime().activeClient() == nullptr);
    const PoolRuntimeStatus status = rig.status();
    ASSERT_TRUE(status.published);
    ASSERT_EQ(status.supervisor.consecutive_failures, 1U);
    ASSERT_STREQ(status.url, "stratum+tcp://primary.example.com:3333");
}

TEST(controller_connects_the_primary_on_network_up_and_wires_the_mining_side)
{
    Rig rig;
    rig.bind();
    rig.networkUp();

    StratumClient *client = rig.v1();
    ASSERT_TRUE(client != nullptr);
    ASSERT_TRUE(static_cast<IPoolClient *>(client) != &rig.ext->sv2_client);
    ASSERT_EQ(rig.port.hit_difficulty, kPrimaryDifficulty);
    ASSERT_EQ(rig.port.routes.size(), 1U);
    ASSERT_TRUE(rig.port.routes[0] == client);

    const PoolRuntimeStatus status = rig.status();
    ASSERT_TRUE(status.supervisor.active);
    ASSERT_TRUE(status.supervisor.target == PoolTarget::PRIMARY);
    ASSERT_STREQ(status.url, "stratum+tcp://primary.example.com:3333");
    ASSERT_STREQ(status.username, "worker1");
}

TEST(controller_drives_the_v2_client_for_a_stratum2_url)
{
    Rig rig;
    ASSERT_EQ(PMCore::ConfigManager::instance().setString(NVS_KEY_POOL_URL,
                                                          "stratum2+tcp://v2.example.com:34254"),
              ESP_OK);
    rig.bind();
    rig.networkUp();

    ASSERT_TRUE(rig.controller->runtime().activeClient() == &rig.ext->sv2_client);
    ASSERT_TRUE(rig.port.routes.back() == &rig.ext->sv2_client);
}

TEST(controller_reconnect_detaches_the_previous_client_first)
{
    Rig rig;
    rig.bind();
    rig.networkUp();
    IPoolClient *first = rig.controller->runtime().activeClient();
    ASSERT_TRUE(first != nullptr);

    ASSERT_EQ(PMCore::ConfigManager::instance().setString(NVS_KEY_POOL_URL,
                                                          "stratum+tcp://other.example.com:3333"),
              ESP_OK);
    rig.controller->step(PoolController::kEventConfig);

    // Shares stop going to the old client before the new one is routed.
    ASSERT_EQ(rig.port.routes.size(), 3U);
    ASSERT_TRUE(rig.port.routes[1] == nullptr);
    ASSERT_TRUE(rig.port.routes[2] == rig.controller->runtime().activeClient());
    ASSERT_STREQ(rig.status().url, "stratum+tcp://other.example.com:3333");
}

TEST(controller_passes_jobs_difficulty_and_share_results_to_the_mining_side)
{
    Rig rig;
    rig.bind();
    rig.networkUp();
    StratumClient *client = rig.v1();
    ASSERT_TRUE(client != nullptr);
    logIn(*client);

    feed(*client, R"({"id":null,"method":"mining.set_difficulty","params":[4096]})");
    feed(*client, R"({"id":null,"method":"mining.notify","params":["a1",)"
                  R"("0000000000000000000000000000000000000000000000000000000000000000",)"
                  R"("01000000","ffffffff",[],"20000000","1d00ffff","504e86b9",true]})");
    ASSERT_EQ(rig.port.new_work, 1);
    ASSERT_TRUE(rig.port.last_difficulty == 4096.0);

    submitAndReply(*client, R"(,"result":true,"error":null})");
    submitAndReply(*client, R"(,"result":null,"error":[23,"Low difficulty share",null]})");
    ASSERT_EQ(rig.port.accepted_count, 1);
    ASSERT_EQ(rig.port.rejected_count, 1);
}

TEST(controller_raises_the_reject_rate_fault_with_the_pools_reason)
{
    Rig rig;
    rig.bind();
    rig.networkUp();
    StratumClient *client = rig.v1();
    ASSERT_TRUE(client != nullptr);
    logIn(*client);

    for (int i = 0; i < 16; i++)
    {
        submitAndReply(*client, R"(,"result":null,"error":[23,"Low difficulty share",null]})");
    }
    rig.controller->step(0U);

    PMCore::FaultRecord record = {};
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::POOL_HIGH_REJECT_RATE));
    ASSERT_TRUE(PMCore::FaultRegistry::instance().getRecord(PMCore::FaultCode::POOL_HIGH_REJECT_RATE,
                                                            &record));
    ASSERT_TRUE(std::strstr(record.detail, "16/16 rejected: Low difficulty share") != nullptr);

    // New settings start the reject window afresh.
    rig.controller->step(PoolController::kEventConfig);
    ASSERT_FALSE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::POOL_HIGH_REJECT_RATE));
}

TEST(controller_publishes_the_no_work_pause)
{
    Rig rig;
    rig.bind();
    rig.networkUp();
    ASSERT_FALSE(
        PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::POOL_NO_WORK_HASH_PAUSED));
    rig.port.gated = true;
    rig.controller->step(0U);
    ASSERT_TRUE(
        PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::POOL_NO_WORK_HASH_PAUSED));
}

TEST(controller_fails_over_to_the_fallback_after_three_primary_failures)
{
    Rig rig;
    g_board_pools.fallback.url = "stratum+tcp://fallback.example.com:3333";
    g_board_pools.fallback.username = "worker2";
    g_board_pools.fallback.suggest_difficulty = kFallbackDifficulty;
    pm_test_transport_fail_open(ESP_FAIL,
                                makePoolFailure(PoolFailure::CONNECT, "connection refused"));
    rig.bind();
    rig.networkUp();

    // Primary attempts fail; once the next attempt is on the fallback, let it through.
    for (int i = 0; (i < 120) && (rig.port.hit_difficulty != kFallbackDifficulty); i++)
    {
        if (rig.status().supervisor.target == PoolTarget::FALLBACK)
        {
            pm_test_transport_fail_open(ESP_OK, PoolFailureInfo{});
        }
        rig.advanceAndStep(1000U);
    }

    ASSERT_EQ(rig.port.connects, 4); // three on the primary, then the fallback
    ASSERT_EQ(rig.port.hit_difficulty, kFallbackDifficulty);
    const PoolRuntimeStatus status = rig.status();
    ASSERT_TRUE(status.supervisor.active);
    ASSERT_TRUE(status.supervisor.target == PoolTarget::FALLBACK);
    ASSERT_STREQ(status.url, "stratum+tcp://fallback.example.com:3333");
    ASSERT_STREQ(status.username, "worker2");
    ASSERT_TRUE(PMCore::ConnectivityNotifier::instance().isPoolFallbackActive());
}

TEST(controller_network_loss_ends_the_session)
{
    Rig rig;
    rig.bind();
    rig.networkUp();
    StratumClient *client = rig.v1();
    ASSERT_TRUE(client != nullptr);
    logIn(*client);

    PMCore::ConnectivityNotifier::instance().publishNetworkState(
        PMCore::NetworkConnectivityState::DOWN);
    rig.controller->step(PoolController::kEventNetwork);

    ASSERT_FALSE(rig.status().supervisor.active);
    ASSERT_TRUE(client->getState() == PoolState::DISCONNECTED);
}

PM_HOST_TEST_MAIN()
