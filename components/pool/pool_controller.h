// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_controller.h
 * @brief The pool runtime: connects, supervises and wires the active pool client
 *
 * One task (stratum_ctl) decides every pool connect, retry, failover and
 * switch-back. The policy lives in PoolSupervisor (host-tested); PoolController
 * feeds it events, executes its commands, and publishes its faults and status.
 * Nothing else connects to a pool: the transport never reconnects on its own,
 * and the network, settings-save and Retry paths only set event bits.
 *
 * It owns both pool clients (only one is attached to the shared transport at a
 * time), the resolved pool settings, a pool-requested redirect, the share
 * reject window and the PoolRuntime the gateway reads. The mining side is
 * reached through IPoolMiningPort, so the pool component does not depend on the
 * mining component.
 *
 * The composition root owns one instance: start() at boot, bind() once the
 * mining coordinator exists, runtime() for the gateway, and requestReconnect()
 * as the gateway's pool-settings-saved hook.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "asic/asic_interface.h"
#include "core/connectivity_notifier.h"
#include "core/generated/board_config.h"
#include "core/input_validation.h"
#include "pool/i_pool_client.h"
#include "pool/pool_supervisor.h"
#include "pool/pool_transport.h"
#include "pool/stratum_client.h"
#include "pool/stratum_runtime.h"
#include "pool/sv2/sv2_client.h"
#include "pool/work_queue.h"

namespace PMPool
{

/**
 * @brief What the pool runtime needs from the mining side
 *
 * Implemented by the composition root over the mining coordinator. Work,
 * difficulty and share-result calls run on stratum_recv; the rest on stratum_ctl.
 */
class IPoolMiningPort
{
  public:
    virtual ~IPoolMiningPort() = default;

    /**
     * @brief Align the ASIC hit filter with the pool's suggested difficulty
     * @param difficulty Suggested share difficulty (0 = none)
     */
    virtual void setHitDifficulty(uint32_t difficulty) = 0;

    /**
     * @brief Send shares and work refreshes to @p client, or stop sending them
     * @param client Active client, or nullptr to detach
     */
    virtual void routeSharesTo(IPoolClient *client) = 0;

    /**
     * @brief A new job arrived from the pool
     * @param work Job
     * @param clean_jobs The pool asked for older jobs to be dropped
     */
    virtual void onNewWork(const PMAsic::MiningWork &work, bool clean_jobs) = 0;

    /**
     * @brief Current total hashrate, declared to Stratum V2 pools
     * @return Hashes per second
     */
    virtual uint64_t totalHashrate() const = 0;

    /**
     * @brief Whether the chips take work from the host work queue
     * @return true when the queue is pre-filled on a new job
     */
    virtual bool wantsHostWorkQueue() const = 0;

    /**
     * @brief The pool changed the share difficulty
     * @param difficulty New difficulty
     */
    virtual void onDifficultyChange(double difficulty) = 0;

    /**
     * @brief The pool answered a submitted share
     * @param accepted true when credited
     * @param stale Rejected because the job was already replaced
     */
    virtual void onShareResult(bool accepted, bool stale) = 0;

    /**
     * @brief Whether hashing is paused because no pool work arrived
     * @return true while the no-work gate holds the rail off
     */
    virtual bool isHashGatedForNoWork() const = 0;
};

/// One pool's settings, re-read on network-up and on every pool save
struct PoolTargetSettings
{
    bool valid;                  ///< URL and user are usable
    char url[128];               ///< Pool URL
    char user[128];              ///< Worker login
    char pass[64];               ///< Worker password
    uint32_t suggest_difficulty; ///< Suggested share difficulty (0 = none)
    bool skip_cert_verify;       ///< TLS verification disabled (insecure)
    bool force_tls;              ///< Board default asks for TLS
};

/// An endpoint the pool asked for, used for the next attempt on `target`
struct PoolRedirectOverride
{
    bool valid;                    ///< A redirect is pending
    PoolTarget target;             ///< Pool that asked
    char host[kMaxHostnameLength]; ///< Requested host
    uint16_t port;                 ///< Requested port
};

/**
 * @brief Pool runtime (see file comment)
 */
class PoolController
{
  public:
    /**
     * @brief The part of the controller's state that lives in PSRAM
     *
     * Placed by the composition root (EXT_RAM_BSS_ATTR): nothing on an ISR or
     * cache-disabled path reads it. The Stratum V2 client is over 5 KB of job cache.
     */
    struct ExtState
    {
        Sv2Client sv2_client;               ///< Stratum V2 client
        PoolSupervisor supervisor;          ///< Connection policy; stratum_ctl only
        PoolTargetSettings targets[2] = {}; ///< Primary, fallback; stratum_ctl only
        PoolRedirectOverride redirect = {}; ///< Pending redirect; stratum_ctl only
    };

    /// What bind() wires the controller to
    struct Deps
    {
        IPoolMiningPort *mining; ///< Mining side
        WorkQueue *work_queue;   ///< Host work queue (flushed on reconnect, pre-filled)
    };

    /* stratum_ctl event bits. Task notifications rather than a queue: bits never drop
     * and repeated events coalesce. The task also wakes every second to run the pool
     * supervisor's deadlines. */
    static constexpr uint32_t kEventNetwork = 1U << 0U;  ///< Network state changed
    static constexpr uint32_t kEventConfig = 1U << 1U;   ///< Pool settings saved
    static constexpr uint32_t kEventRetry = 1U << 2U;    ///< User asked to retry
    static constexpr uint32_t kEventLinkDown = 1U << 3U; ///< Transport link dropped
    static constexpr uint32_t kSupervisorTickMs = 1000U; ///< Wake period without events
    /// Commands executed per wake; a step needs at most disconnect, connect and probe.
    static constexpr uint32_t kCommandsPerStep = 4U;

    /**
     * @brief Construct over its PSRAM state
     * @param ext State placed in PSRAM by the owner; must outlive the controller
     */
    explicit PoolController(ExtState &ext);

    PoolController(const PoolController &) = delete;
    PoolController &operator=(const PoolController &) = delete;

    /**
     * @brief Start stratum_ctl and hook the transport, the Retry action and the network
     *
     * The task idles until the network comes up. Call once, before anything
     * can signal it.
     *
     * @return ESP_OK, ESP_ERR_NO_MEM when the task could not be created, or
     *         ESP_FAIL when the network subscription was refused
     */
    esp_err_t start();

    /**
     * @brief Wire the mining side; connects report "mining not ready" until then
     * @param deps Mining port and work queue
     */
    void bind(const Deps &deps);

    /**
     * @brief The pool state the gateway reads
     * @return Runtime owned by this controller
     */
    PoolRuntime &runtime();

    /**
     * @brief Gateway hook after a pool settings save (runs after the HTTP response)
     * @param ctx The PoolController
     */
    static void requestReconnect(void *ctx);

    /**
     * @brief One supervisor step: events, observation, commands, faults, status
     *
     * Runs on stratum_ctl; host tests call it directly.
     *
     * @param events kEvent* bits received since the last step
     */
    void step(uint32_t events);

  private:
    static void taskEntry(void *arg);
    static void onNetworkChange(PMCore::NetworkConnectivityState state, void *ctx);
    static void onLinkDown(void *ctx);
    static esp_err_t onRetryAction(void *ctx);
    static void onWork(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx);
    static void onDifficulty(double difficulty, void *ctx);
    static void onShareResponse(const ShareResponse &response, void *ctx);

    /**
     * @brief Wake stratum_ctl with event bits
     *
     * Safe from any task; never blocks and never drops an event.
     *
     * @param events kEvent* bits
     * @return false before the task exists
     */
    bool signal(uint32_t events);

    IPoolClient *selectClient(PMCore::PoolUrlScheme scheme, PoolProtocol *out_protocol);
    esp_err_t connectToPool(const char *pool_url, const char *pool_user, const char *pool_pass,
                            bool force_tls, bool skip_cert_verify, uint32_t suggest_difficulty,
                            const char *host_override, uint16_t port_override,
                            PoolFailureInfo *out_failure);
    void resolveTarget(PoolTarget target);
    void resolveTargets(uint64_t now_ms);
    PoolSessionObservation observeSession() const;
    void logAttemptEnd() const;
    void executeConnect(const PoolCommand &command);
    void executeDisconnect();
    void executeProbe();
    void applyFaults();
    void publishStatus(uint64_t now_ms);
    void resetRejectWindow();

    ExtState &ext_;                                  ///< PSRAM state
    StratumClient v1_client_;                        ///< Stratum V1 client
    IPoolClient *client_ = nullptr;                  ///< Client of the current session
    PoolRuntime runtime_;                            ///< What the gateway reads
    std::atomic<IPoolMiningPort *> mining_{nullptr}; ///< Set by bind()
    std::atomic<WorkQueue *> work_queue_{nullptr};   ///< Set by bind()
    bool network_up_ = false;                        ///< Last network state seen
    /// Jobs the pool has delivered; the supervisor's deadlines watch it change
    std::atomic<uint32_t> job_seq_{0U};

    /* Share results arrive on stratum_recv and are read on stratum_ctl. */
    portMUX_TYPE reject_mux_ = portMUX_INITIALIZER_UNLOCKED;
    ShareRejectWindow reject_window_;
    char reject_last_reason_[kPoolFailureDetailLength] = {};
    PoolTarget reject_window_target_ = PoolTarget::PRIMARY;

    PMCore::ConnectivityNotifier::ListenerId network_listener_ = 0U;
    StaticTask_t task_storage_ = {};
    TaskHandle_t task_ = nullptr;
};

} // namespace PMPool
