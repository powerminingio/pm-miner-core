// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_controller.cpp
 * @brief The pool runtime: connects, supervises and wires the active pool client
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/pool_controller.h"

#include <cstdio>
#include <cstring>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "core/config_manager.h"
#include "core/fault_actions.h"
#include "core/fault_registry.h"
#include "core/input_validation.h"
#include "helpers/memory/heap_caps_helper.h"
#include "pool/pool_nvs_keys.h"

static const char *TAG = "PoolController";

// 7168: mbedTLS runs its handshakes on this task, and a pool reconnect can run while the setup
// hotspot is up. Must stay internal: the supervisor resolves pool settings from NVS.
static constexpr uint32_t kStratumControlTaskStackBytes = 7168U;
static constexpr UBaseType_t kStratumControlTaskPriority = 5U;
/* Static task stack (one controller per device); the TCB is a member. */
static INTERNAL_STACK_BSS_ATTR StackType_t
    s_stratum_control_task_stack[kStratumControlTaskStackBytes] = {};

namespace PMPool
{

namespace
{

uint64_t poolNowMs()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

size_t poolTargetIndex(PoolTarget target)
{
    return (target == PoolTarget::PRIMARY) ? 0U : 1U;
}

const char *poolTargetName(PoolTarget target)
{
    return (target == PoolTarget::PRIMARY) ? "primary" : "fallback";
}

/**
 * @brief Resolve pool credentials from NVS with board_config fallback
 *
 * @param nvs_url_key    NVS key for URL
 * @param nvs_user_key   NVS key for username
 * @param nvs_pass_key   NVS key for password
 * @param default_server Board-config defaults (may be null)
 * @param out_url        Output URL buffer
 * @param out_user       Output username buffer
 * @param out_pass       Output password buffer
 * @return true if a valid URL was resolved
 */
bool resolvePoolCredentials(const char *nvs_url_key, const char *nvs_user_key,
                            const char *nvs_pass_key,
                            const BoardConfig::PoolServerConfig *default_server, char *out_url,
                            size_t url_sz, char *out_user, size_t user_sz, char *out_pass,
                            size_t pass_sz)
{
    if (nvs_url_key == nullptr || nvs_user_key == nullptr || nvs_pass_key == nullptr ||
        out_url == nullptr || url_sz == 0U || out_user == nullptr || user_sz == 0U ||
        out_pass == nullptr || pass_sz == 0U)
    {
        return false;
    }

    auto &cfg = PMCore::ConfigManager::instance();

    const char *def_url = (default_server && default_server->url) ? default_server->url : "";
    const char *def_user =
        (default_server && default_server->username) ? default_server->username : "";
    const char *def_pass =
        (default_server && default_server->password) ? default_server->password : "x";

    size_t ulen = url_sz, uslen = user_sz, plen = pass_sz;
    cfg.getString(nvs_url_key, out_url, &ulen, def_url);
    cfg.getString(nvs_user_key, out_user, &uslen, def_user);
    cfg.getString(nvs_pass_key, out_pass, &plen, def_pass);

    char parsed_host[kMaxHostnameLength] = {};
    uint16_t parsed_port = 0U;
    bool parsed_tls = false;
    if (!PMCore::parseAndValidateStratumUrl(out_url, parsed_host, sizeof(parsed_host), &parsed_port,
                                            &parsed_tls))
    {
        if (PMCore::parseAndValidateStratumUrl(def_url, parsed_host, sizeof(parsed_host),
                                               &parsed_port, &parsed_tls))
        {
            std::snprintf(out_url, url_sz, "%s", def_url);
            ESP_LOGW(TAG, "Invalid '%s' in NVS, using board default", nvs_url_key);
        }
        else
        {
            out_url[0] = '\0';
            ESP_LOGW(TAG, "Invalid '%s' in NVS and no valid default available", nvs_url_key);
        }
    }

    if (!PMCore::isValidPoolUsername(out_user))
    {
        if (PMCore::isValidPoolUsername(def_user))
        {
            std::snprintf(out_user, user_sz, "%s", def_user);
            ESP_LOGW(TAG, "Invalid '%s' in NVS, using board default", nvs_user_key);
        }
        else
        {
            out_user[0] = '\0';
            ESP_LOGW(TAG, "Invalid '%s' in NVS and no valid default available", nvs_user_key);
        }
    }

    if (out_url[0] != '\0' && PMCore::doesPoolRequireAddressUsername(out_url) &&
        !PMCore::isValidAddressWorkerUsername(out_user))
    {
        if (PMCore::isValidAddressWorkerUsername(def_user))
        {
            std::snprintf(out_user, user_sz, "%s", def_user);
            ESP_LOGW(TAG, "Pool requires address.worker format, using default '%s'", nvs_user_key);
        }
        else
        {
            out_user[0] = '\0';
            ESP_LOGW(TAG, "Pool requires address.worker format and '%s' is invalid", nvs_user_key);
        }
    }

    if (!PMCore::isValidPoolPassword(out_pass))
    {
        if (PMCore::isValidPoolPassword(def_pass))
        {
            std::snprintf(out_pass, pass_sz, "%s", def_pass);
            ESP_LOGW(TAG, "Invalid '%s' in NVS, using board default", nvs_pass_key);
        }
        else
        {
            out_pass[0] = '\0';
            ESP_LOGW(TAG, "Invalid '%s' in NVS and no valid default available", nvs_pass_key);
        }
    }

    return (out_url[0] != '\0' && out_user[0] != '\0');
}

} // namespace

// ============================================================================
// Lifecycle
// ============================================================================

PoolController::PoolController(ExtState &ext) : ext_(ext)
{
    ext_.supervisor.setJitterSource(esp_random);
}

esp_err_t PoolController::start()
{
    if (task_ != nullptr)
    {
        return ESP_OK;
    }

    task_ = xTaskCreateStatic(taskEntry, "stratum_ctl", kStratumControlTaskStackBytes, this,
                              kStratumControlTaskPriority, s_stratum_control_task_stack,
                              &task_storage_);
    if (task_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create stratum control task");
        return ESP_ERR_NO_MEM;
    }

    PoolTransport::instance().setLinkDownHook(onLinkDown, this);
    (void)PMCore::registerFaultActionHandler(PMCore::FaultAction::RETRY_POOL, onRetryAction, this);

    if (network_listener_ == 0U)
    {
        network_listener_ =
            PMCore::ConnectivityNotifier::instance().subscribeNetwork(onNetworkChange, this);
        if (network_listener_ == 0U)
        {
            ESP_LOGE(TAG, "Failed to subscribe pool pipeline to network connectivity");
            return ESP_FAIL;
        }
    }

    return ESP_OK;
}

void PoolController::bind(const Deps &deps)
{
    work_queue_.store(deps.work_queue);
    mining_.store(deps.mining);
}

PoolRuntime &PoolController::runtime()
{
    return runtime_;
}

void PoolController::taskEntry(void *arg)
{
    auto *self = static_cast<PoolController *>(arg);

    while (true)
    {
        uint32_t events = 0U;
        (void)xTaskNotifyWait(0U, 0xFFFFFFFFU, &events, pdMS_TO_TICKS(kSupervisorTickMs));
        self->step(events);
    }
}

// ============================================================================
// Event sources (any task): they only wake stratum_ctl
// ============================================================================

bool PoolController::signal(uint32_t events)
{
    if (task_ == nullptr)
    {
        return false;
    }
    (void)xTaskNotify(task_, events, eSetBits);
    return true;
}

void PoolController::requestReconnect(void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    if (self != nullptr)
    {
        (void)self->signal(kEventConfig);
    }
}

/// The control task reads the current state itself; this only wakes it.
void PoolController::onNetworkChange(PMCore::NetworkConnectivityState state, void *ctx)
{
    (void)state;
    auto *self = static_cast<PoolController *>(ctx);
    if (self != nullptr)
    {
        (void)self->signal(kEventNetwork);
    }
}

/// Transport hook, on stratum_recv: a link dropped, so look now rather than next tick.
void PoolController::onLinkDown(void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    if (self != nullptr)
    {
        (void)self->signal(kEventLinkDown);
    }
}

/// "Retry pool" (web banner, /api/actions). Runs on httpd: it only signals.
esp_err_t PoolController::onRetryAction(void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    if (self == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return self->signal(kEventRetry) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

// ============================================================================
// Pool client callbacks (stratum_recv)
// ============================================================================

void PoolController::onWork(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    if (self == nullptr)
    {
        return;
    }
    self->job_seq_.fetch_add(1U, std::memory_order_relaxed);

    IPoolMiningPort *mining = self->mining_.load();
    if (mining == nullptr)
    {
        return;
    }

    WorkQueue *queue = self->work_queue_.load();
    if (clean_jobs && queue != nullptr)
    {
        ESP_LOGD(TAG, "Clean jobs requested, flushing work queue");
        queue->flush();
    }
    mining->onNewWork(work, clean_jobs);

    IPoolClient *client = self->client_;
    if (client != nullptr)
    {
        // Stratum V2 declares a nominal hashrate to steer the pool's vardiff; the
        // client rate-limits how often it actually sends an UpdateChannel.
        client->reportHashrate(mining->totalHashrate());
    }

    if ((client != nullptr) && (queue != nullptr) && mining->wantsHostWorkQueue())
    {
        for (uint32_t i = 0U; i < 2U; i++)
        {
            PMAsic::MiningWork prefill = {};
            if (client->generateNextWork(&prefill) == ESP_OK)
            {
                (void)queue->pushWork(prefill);
            }
            else
            {
                break;
            }
        }
        ESP_LOGD(TAG, "Queue pre-filled (depth: %lu)",
                 static_cast<unsigned long>(queue->getQueueDepth()));
    }
}

void PoolController::onDifficulty(double difficulty, void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    IPoolMiningPort *mining = (self != nullptr) ? self->mining_.load() : nullptr;
    if (mining != nullptr)
    {
        mining->onDifficultyChange(difficulty);
    }
}

void PoolController::onShareResponse(const ShareResponse &response, void *ctx)
{
    auto *self = static_cast<PoolController *>(ctx);
    if (self == nullptr)
    {
        return;
    }
    IPoolMiningPort *mining = self->mining_.load();
    if (mining != nullptr)
    {
        mining->onShareResult(response.accepted, response.stale);
    }

    // Runs on stratum_recv: copy only, no formatting, inside the lock.
    taskENTER_CRITICAL(&self->reject_mux_);
    self->reject_window_.record(response.accepted);
    if (!response.accepted && (response.reason != nullptr))
    {
        std::strncpy(self->reject_last_reason_, response.reason,
                     sizeof(self->reject_last_reason_) - 1U);
        self->reject_last_reason_[sizeof(self->reject_last_reason_) - 1U] = '\0';
    }
    taskEXIT_CRITICAL(&self->reject_mux_);
}

// ============================================================================
// Connect (stratum_ctl)
// ============================================================================

/**
 * @brief Map a validated pool URL scheme onto one of the two clients
 *
 * Only one client is attached to the shared transport at a time, so this just
 * picks which one to drive.
 *
 * @param scheme Scheme reported by PMCore::parseAndValidatePoolUrl()
 * @param out_protocol Receives the wire protocol for the selected client
 * @return The client, or nullptr when the scheme is unsupported
 */
IPoolClient *PoolController::selectClient(PMCore::PoolUrlScheme scheme, PoolProtocol *out_protocol)
{
    switch (scheme)
    {
    case PMCore::PoolUrlScheme::STRATUM_V1_TCP:
    case PMCore::PoolUrlScheme::STRATUM_V1_TLS:
        *out_protocol = PoolProtocol::STRATUM_V1;
        return &v1_client_;

    case PMCore::PoolUrlScheme::STRATUM_V2_TCP:
    case PMCore::PoolUrlScheme::STRATUM_V2_NOISE:
        *out_protocol = PoolProtocol::STRATUM_V2;
        return &ext_.sv2_client;

    default:
        return nullptr;
    }
}

/**
 * @brief Wire the client for a pool URL and connect it
 *
 * Blocking; runs on stratum_ctl only.
 *
 * @param pool_url Pool URL (scheme selects the protocol)
 * @param pool_user Worker login
 * @param pool_pass Worker password
 * @param force_tls Board default asks for TLS (ignored for Stratum V2)
 * @param skip_cert_verify TLS verification disabled
 * @param suggest_difficulty Suggested share difficulty (0 = none)
 * @param host_override Pool-requested host, or nullptr
 * @param port_override Pool-requested port, or 0
 * @param out_failure Why it failed (kind NONE on success)
 * @return ESP_OK once the link is up and the handshake was sent
 */
esp_err_t PoolController::connectToPool(const char *pool_url, const char *pool_user,
                                        const char *pool_pass, bool force_tls,
                                        bool skip_cert_verify, uint32_t suggest_difficulty,
                                        const char *host_override, uint16_t port_override,
                                        PoolFailureInfo *out_failure)
{
    char hostname[kMaxHostnameLength];
    uint16_t port = 0;
    bool use_tls = false;
    PMCore::PoolUrlScheme scheme = PMCore::PoolUrlScheme::STRATUM_V1_TCP;
    char authority_key[kMaxAuthorityKeyLength] = {};

    *out_failure = PoolFailureInfo{};

    if (!PMCore::parseAndValidatePoolUrl(pool_url, hostname, sizeof(hostname), &port, &use_tls,
                                         &scheme, authority_key, sizeof(authority_key)))
    {
        ESP_LOGE(TAG, "Failed to parse pool URL: %s", pool_url);
        *out_failure = makePoolFailure(PoolFailure::CONFIG, "pool URL not usable");
        return ESP_ERR_INVALID_ARG;
    }

    if (!PMCore::isValidPoolUsername(pool_user))
    {
        ESP_LOGE(TAG, "Invalid pool username, refusing connection");
        *out_failure = makePoolFailure(PoolFailure::CONFIG, "worker name not usable");
        return ESP_ERR_INVALID_ARG;
    }

    if (PMCore::doesPoolRequireAddressUsername(pool_url) &&
        !PMCore::isValidAddressWorkerUsername(pool_user))
    {
        ESP_LOGE(TAG, "Pool requires <bitcoin_address>.<worker> username format");
        *out_failure = makePoolFailure(PoolFailure::CONFIG, "pool needs address.worker");
        return ESP_ERR_INVALID_ARG;
    }

    if (!PMCore::isValidPoolPassword(pool_pass))
    {
        ESP_LOGE(TAG, "Invalid pool password, refusing connection");
        *out_failure = makePoolFailure(PoolFailure::CONFIG, "password not usable");
        return ESP_ERR_INVALID_ARG;
    }

    if ((host_override != nullptr) && (host_override[0] != '\0'))
    {
        (void)std::snprintf(hostname, sizeof(hostname), "%s", host_override);
    }
    if (port_override != 0U)
    {
        port = port_override;
    }

    // Stratum V2 has no TLS mode, so a board default asking for TLS must not
    // silently wrap a V2 connection in it.
    const bool is_stratum_v2 = (scheme == PMCore::PoolUrlScheme::STRATUM_V2_TCP) ||
                               (scheme == PMCore::PoolUrlScheme::STRATUM_V2_NOISE);
    if (force_tls && !is_stratum_v2)
    {
        use_tls = true;
    }

    ESP_LOGI(TAG, "Connecting to pool: %s:%u (%s, TLS=%s, user=%s, suggest_diff=%lu)", hostname,
             port, is_stratum_v2 ? "Stratum V2" : "Stratum V1", use_tls ? "yes" : "no", pool_user,
             static_cast<unsigned long>(suggest_difficulty));

    IPoolMiningPort *mining = mining_.load();
    if (mining == nullptr)
    {
        ESP_LOGE(TAG, "MiningCoordinator not created yet");
        *out_failure = makePoolFailure(PoolFailure::CONNECT, "mining not ready");
        return ESP_ERR_NOT_FOUND;
    }

    // Align ASIC hit filter with configured pool suggested difficulty.
    mining->setHitDifficulty(suggest_difficulty);

    PoolProtocol protocol = PoolProtocol::STRATUM_V1;
    IPoolClient *selected = selectClient(scheme, &protocol);
    if (selected == nullptr)
    {
        *out_failure = makePoolFailure(PoolFailure::CONFIG, "unsupported pool protocol");
        return ESP_ERR_NOT_SUPPORTED;
    }

    // Detach the existing client if reconnecting.
    if (client_ != nullptr)
    {
        mining->routeSharesTo(nullptr);
        client_->disconnect();
        runtime_.setActiveClient(nullptr);
        client_ = nullptr;
    }

    // Flush stale work from queue on reconnect
    WorkQueue *queue = work_queue_.load();
    if (queue != nullptr)
    {
        queue->flush();
    }

    client_ = selected;
    runtime_.setActiveClient(client_);

    // Wire callbacks: Pool -> mining.
    client_->setWorkCallback(onWork, this);
    client_->setDifficultyCallback(onDifficulty, this);
    client_->setShareResponseCallback(onShareResponse, this);

    // Wire callbacks: mining -> Pool.
    mining->routeSharesTo(client_);

    // Build PoolConfig
    PoolConfig stratum_cfg = {};
    strncpy(stratum_cfg.hostname, hostname, sizeof(stratum_cfg.hostname) - 1);
    stratum_cfg.port = port;
    stratum_cfg.use_tls = use_tls;
    stratum_cfg.skip_cert_verify = skip_cert_verify;
    strncpy(stratum_cfg.worker, pool_user, sizeof(stratum_cfg.worker) - 1);
    strncpy(stratum_cfg.password, pool_pass, sizeof(stratum_cfg.password) - 1);
    stratum_cfg.suggest_difficulty = suggest_difficulty;
    stratum_cfg.protocol = protocol;
    // stratum2+tcp with an authority key is encrypted too (the SRI convention); only a
    // keyless stratum2+tcp URL (a local test pool) runs in the clear.
    stratum_cfg.use_noise = (scheme == PMCore::PoolUrlScheme::STRATUM_V2_NOISE) ||
                            ((scheme == PMCore::PoolUrlScheme::STRATUM_V2_TCP) &&
                             (authority_key[0] != '\0'));
    strncpy(stratum_cfg.authority_key, authority_key, sizeof(stratum_cfg.authority_key) - 1);

    const esp_err_t err = client_->connect(stratum_cfg);
    if (err != ESP_OK)
    {
        *out_failure = client_->lastFailure();
    }
    return err;
}

// ============================================================================
// Supervisor step (stratum_ctl)
// ============================================================================

/**
 * @brief Read one pool's settings (NVS over board defaults) into ext_.targets
 *
 * @param target Which pool
 */
void PoolController::resolveTarget(PoolTarget target)
{
    const bool primary = (target == PoolTarget::PRIMARY);
    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    const BoardConfig::PoolServerConfig *server = nullptr;
    if (pool_cfg != nullptr)
    {
        server = primary ? &pool_cfg->primary : &pool_cfg->fallback;
    }

    const PoolEndpointKeys &keys = primary ? POOL_PRIMARY_KEYS : POOL_FALLBACK_KEYS;
    PoolTargetSettings &out = ext_.targets[poolTargetIndex(target)];
    out = PoolTargetSettings{};
    out.valid = resolvePoolCredentials(keys.url, keys.user, keys.pass, server, out.url,
                                       sizeof(out.url), out.user, sizeof(out.user), out.pass,
                                       sizeof(out.pass));

    auto &cfg = PMCore::ConfigManager::instance();
    const uint32_t default_diff = (server != nullptr) ? server->suggest_difficulty : 0U;
    cfg.getUint32(keys.suggest_difficulty, &out.suggest_difficulty, default_diff);
    cfg.getBool(keys.skip_cert_verify, &out.skip_cert_verify, false);
    out.force_tls = (server != nullptr) && server->use_tls;
}

void PoolController::resetRejectWindow()
{
    taskENTER_CRITICAL(&reject_mux_);
    reject_window_.reset();
    reject_last_reason_[0] = '\0';
    taskEXIT_CRITICAL(&reject_mux_);
}

/**
 * @brief Re-read both pools and restart the supervisor from the primary
 *
 * @param now_ms Current time
 */
void PoolController::resolveTargets(uint64_t now_ms)
{
    resolveTarget(PoolTarget::PRIMARY);
    resolveTarget(PoolTarget::FALLBACK);
    ext_.redirect.valid = false;

    const bool have_primary = ext_.targets[0].valid;
    const bool have_fallback = ext_.targets[1].valid;
    if (!have_primary && !have_fallback)
    {
        ESP_LOGW(TAG, "No pool configuration found (primary or fallback)");
    }

    resetRejectWindow();

    ext_.supervisor.setTargets(have_primary, have_fallback, now_ms);
}

/**
 * @brief What the active client and the transport report right now
 * @return Observation for the supervisor
 */
PoolSessionObservation PoolController::observeSession() const
{
    PoolSessionObservation obs = {};
    obs.state = PoolState::DISCONNECTED;
    obs.job_seq = job_seq_.load(std::memory_order_relaxed);

    PoolTransport &transport = PoolTransport::instance();
    obs.link_up = transport.isLinkUp();
    PoolTransportStats stats = {};
    if (transport.getStats(&stats) == ESP_OK)
    {
        // Only equality matters: any change means bytes arrived.
        obs.rx_seq = static_cast<uint32_t>(stats.bytes_received);
    }

    if (client_ != nullptr)
    {
        obs.state = client_->getState();
        obs.failure = client_->lastFailure();
    }
    return obs;
}

void PoolController::logAttemptEnd() const
{
    const PoolFailureInfo &reason = ext_.supervisor.lastEndReason();
    const PoolSupervisorStatus status = ext_.supervisor.status(poolNowMs());
    ESP_LOGW(TAG, "Pool: %s (%s); next attempt on the %s pool in %lu s",
             poolFailureName(reason.kind), reason.detail, poolTargetName(status.target),
             static_cast<unsigned long>(status.next_retry_s));
}

void PoolController::executeConnect(const PoolCommand &command)
{
    const PoolTargetSettings &settings = ext_.targets[poolTargetIndex(command.target)];
    PoolRedirectOverride &redirect = ext_.redirect;

    const char *host_override = nullptr;
    uint16_t port_override = 0U;
    if (command.use_redirect && redirect.valid && (redirect.target == command.target))
    {
        host_override = redirect.host;
        port_override = redirect.port;
        ESP_LOGI(TAG, "Pool: reconnecting to %s:%u as the pool asked", redirect.host,
                 static_cast<unsigned int>(redirect.port));
    }

    ESP_LOGI(TAG, "Pool: connecting to the %s pool", poolTargetName(command.target));

    const PoolSessionObservation baseline = observeSession();
    PoolFailureInfo failure = {};
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (settings.valid)
    {
        err = connectToPool(settings.url, settings.user, settings.pass, settings.force_tls,
                            settings.skip_cert_verify, settings.suggest_difficulty, host_override,
                            port_override, &failure);
    }
    else
    {
        failure = makePoolFailure(PoolFailure::CONFIG, "pool settings missing");
    }

    // A redirect is good for the one reconnect it asked for.
    redirect.valid = false;

    ext_.supervisor.onConnectResult(err == ESP_OK, failure, baseline, poolNowMs());
    if (err != ESP_OK)
    {
        logAttemptEnd();
    }
}

void PoolController::executeDisconnect()
{
    if (client_ != nullptr)
    {
        (void)client_->disconnect();
    }
}

void PoolController::executeProbe()
{
    const PoolTargetSettings &primary = ext_.targets[0];
    bool reachable = false;

    char hostname[kMaxHostnameLength] = {};
    uint16_t port = 0U;
    bool use_tls = false;
    PMCore::PoolUrlScheme scheme = PMCore::PoolUrlScheme::STRATUM_V1_TCP;
    char authority_key[kMaxAuthorityKeyLength] = {};
    if (primary.valid &&
        PMCore::parseAndValidatePoolUrl(primary.url, hostname, sizeof(hostname), &port, &use_tls,
                                        &scheme, authority_key, sizeof(authority_key)))
    {
        PoolFailureInfo failure = {};
        reachable =
            (PoolTransport::probeEndpoint(hostname, port, kConnectTimeoutMs, &failure) == ESP_OK);
        if (reachable)
        {
            ESP_LOGI(TAG, "Pool: primary %s:%u reachable", hostname,
                     static_cast<unsigned int>(port));
        }
        else
        {
            ESP_LOGI(TAG, "Pool: primary still unreachable (%s: %s)", poolFailureName(failure.kind),
                     failure.detail);
        }
    }

    ext_.supervisor.onProbeResult(reachable, poolNowMs());
}

/**
 * @brief Publish the supervisor's faults, the reject rate and the no-work pause
 */
void PoolController::applyFaults()
{
    static constexpr PMCore::FaultCode kConnectionCodes[] = {
        PMCore::FaultCode::POOL_DNS_FAILED,        PMCore::FaultCode::POOL_CONNECT_FAILED,
        PMCore::FaultCode::POOL_TLS_FAILED,        PMCore::FaultCode::POOL_AUTH_REJECTED,
        PMCore::FaultCode::POOL_HANDSHAKE_TIMEOUT, PMCore::FaultCode::POOL_PROTOCOL_ERROR,
    };

    PMCore::FaultRegistry &faults = PMCore::FaultRegistry::instance();
    const PoolSupervisorFaults &state = ext_.supervisor.faults();

    // At most one connection code: the latest reason no pool can be used.
    const PMCore::FaultCode active_code = poolFailureFaultCode(state.connection);
    for (const PMCore::FaultCode code : kConnectionCodes)
    {
        faults.set(code, code == active_code, state.connection_detail);
    }
    faults.set(PMCore::FaultCode::POOL_ON_FALLBACK, state.on_fallback, state.on_fallback_detail);
    faults.set(PMCore::FaultCode::POOL_STALE_JOB, state.stale_job);
    faults.set(PMCore::FaultCode::POOL_NOT_CONFIGURED, state.not_configured);

    bool reject_rate_high = false;
    uint32_t rejects = 0U;
    uint32_t samples = 0U;
    char reason[kPoolFailureDetailLength] = {};
    taskENTER_CRITICAL(&reject_mux_);
    reject_rate_high = reject_window_.active();
    rejects = reject_window_.rejects();
    samples = reject_window_.samples();
    std::memcpy(reason, reject_last_reason_, sizeof(reason));
    taskEXIT_CRITICAL(&reject_mux_);

    char detail[PMCore::kFaultDetailMaxChars] = {};
    if (reject_rate_high)
    {
        (void)std::snprintf(detail, sizeof(detail),
                            "%lu/%lu rejected: ", static_cast<unsigned long>(rejects),
                            static_cast<unsigned long>(samples));
        appendPoolDetail(detail, sizeof(detail), (reason[0] != '\0') ? reason : "no reason given");
    }
    faults.set(PMCore::FaultCode::POOL_HIGH_REJECT_RATE, reject_rate_high, detail);

    const IPoolMiningPort *mining = mining_.load();
    faults.set(PMCore::FaultCode::POOL_NO_WORK_HASH_PAUSED,
               (mining != nullptr) && mining->isHashGatedForNoWork());
}

/**
 * @brief Publish which pool is in use for the API and the displays
 *
 * @param now_ms Current time
 */
void PoolController::publishStatus(uint64_t now_ms)
{
    PoolRuntimeStatus status = {};
    status.supervisor = ext_.supervisor.status(now_ms);

    // Idle: show the configured primary, so the pool page never goes blank.
    const PoolTarget shown =
        status.supervisor.active ? status.supervisor.target : PoolTarget::PRIMARY;
    const PoolTargetSettings &settings = ext_.targets[poolTargetIndex(shown)];
    if (settings.valid)
    {
        (void)std::snprintf(status.url, sizeof(status.url), "%s", settings.url);
        (void)std::snprintf(status.username, sizeof(status.username), "%s", settings.user);
    }
    runtime_.publishStatus(status);

    PMCore::ConnectivityNotifier::instance().setPoolFallbackActive(
        status.supervisor.active && (status.supervisor.target == PoolTarget::FALLBACK));

    // A different pool judges shares differently: start its reject rate afresh.
    if (status.supervisor.active && (status.supervisor.target != reject_window_target_))
    {
        reject_window_target_ = status.supervisor.target;
        resetRejectWindow();
    }
}

void PoolController::step(uint32_t events)
{
    const bool network_up = (PMCore::ConnectivityNotifier::instance().getNetworkState() ==
                             PMCore::NetworkConnectivityState::UP);
    bool resolved = false;
    PoolSupervisor &supervisor = ext_.supervisor;

    if (network_up != network_up_)
    {
        network_up_ = network_up;
        if (network_up)
        {
            // Re-read the settings: an offline or BLE save may have changed them.
            ESP_LOGI(TAG, "Network is up, starting pool connection...");
            resolveTargets(poolNowMs());
            resolved = true;
        }
        else
        {
            ESP_LOGI(TAG, "Network lost, disconnecting stratum...");
        }
        supervisor.onNetwork(network_up, poolNowMs());
    }

    if (((events & kEventConfig) != 0U) && !resolved)
    {
        ESP_LOGI(TAG, "Pool settings changed, reconnecting");
        resolveTargets(poolNowMs());
    }

    if ((events & kEventRetry) != 0U)
    {
        ESP_LOGI(TAG, "Pool: retry requested");
        ext_.redirect.valid = false;
        supervisor.onRetryRequested(poolNowMs());
    }

    if (supervisor.inSession())
    {
        const PoolSessionObservation obs = observeSession();
        if (obs.failure.kind == PoolFailure::REDIRECT)
        {
            PoolRedirectOverride redirect = {};
            redirect.target = supervisor.status(poolNowMs()).target;
            redirect.valid = PoolTransport::instance().takeRedirect(
                redirect.host, sizeof(redirect.host), &redirect.port);
            if (redirect.valid)
            {
                ext_.redirect = redirect;
            }
        }
        supervisor.observeSession(obs, poolNowMs());
        if (!supervisor.inSession())
        {
            logAttemptEnd();
        }
    }

    for (uint32_t i = 0U; i < kCommandsPerStep; i++)
    {
        const PoolCommand command = supervisor.nextCommand(poolNowMs());
        if (command.kind == PoolCommandKind::NONE)
        {
            break;
        }

        switch (command.kind)
        {
        case PoolCommandKind::CONNECT:
            executeConnect(command);
            break;

        case PoolCommandKind::DISCONNECT:
            executeDisconnect();
            break;

        case PoolCommandKind::PROBE_PRIMARY:
            executeProbe();
            break;

        default:
            break;
        }
    }

    applyFaults();
    publishStatus(poolNowMs());
}

} // namespace PMPool
