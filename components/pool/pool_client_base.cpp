// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_client_base.cpp
 * @brief Session lifecycle shared by the Stratum V1 and V2 clients
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/pool_client_base.h"
#include "core/connectivity_notifier.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <cstdio>
#include <cstring>

namespace PMPool
{

// ============================================================================
// Construction / Destruction
// ============================================================================

PoolClientBase::PoolClientBase(const char *log_tag)
    : state_(PoolState::DISCONNECTED), stats_{}, mutex_(nullptr), work_callback_(nullptr),
      work_callback_ctx_(nullptr), difficulty_callback_(nullptr),
      difficulty_callback_ctx_(nullptr), share_response_callback_(nullptr),
      share_response_callback_ctx_(nullptr), connect_time_ms_(0U), failure_{}, log_tag_(log_tag)
{
    std::memset(&config_, 0, sizeof(config_));

    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(log_tag_, "Failed to create mutex");
    }
}

PoolClientBase::~PoolClientBase()
{
    // The derived client has already disconnected: its destructor runs first, while
    // resetSessionLocked() can still reach it.
    if (mutex_ != nullptr)
    {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

// ============================================================================
// Connection Management
// ============================================================================

esp_err_t PoolClientBase::connect(const PoolConfig &config)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(log_tag_, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::DISCONNECTED && state_ != PoolState::ERROR)
    {
        ESP_LOGW(log_tag_, "Already connected or connecting");
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    // Store configuration
    std::memcpy(&config_, &config, sizeof(PoolConfig));
    failure_ = PoolFailureInfo{};
    resetSessionLocked();

    PoolTransportConfig transport_cfg = {};
    std::snprintf(transport_cfg.hostname, sizeof(transport_cfg.hostname), "%s", config_.hostname);
    transport_cfg.port = config_.port;
    prepareConnectLocked(&transport_cfg);

    setStateLocked(PoolState::CONNECTING);

    xSemaphoreGive(mutex_);

    PoolTransport &transport = PoolTransport::instance();

    esp_err_t err = transport.attach(this, transport_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to attach transport: %s", esp_err_to_name(err));
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            recordFailureLocked(makePoolFailure(PoolFailure::CONNECT, esp_err_to_name(err)));
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
        return err;
    }

    // Opens the link, wakes the receive task, then runs onLinkUp() on this task.
    err = transport.open();
    if (err != ESP_OK)
    {
        const PoolFailureInfo open_failure = transport.lastOpenFailure();
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            recordFailureLocked(open_failure);
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
        transport.detach(this);
    }

    return err;
}

esp_err_t PoolClientBase::disconnect()
{
    PoolTransport &transport = PoolTransport::instance();

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(log_tag_, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    if (state_ == PoolState::DISCONNECTED && transport.isParked())
    {
        xSemaphoreGive(mutex_);
        transport.detach(this);
        return ESP_OK;
    }

    setStateLocked(PoolState::DISCONNECTED);
    xSemaphoreGive(mutex_);

    (void)transport.close(PoolLinkDownReason::LOCAL_REQUEST);
    transport.detach(this);

    ESP_LOGI(log_tag_, "Disconnected from pool");

    return ESP_OK;
}

bool PoolClientBase::isConnected() const
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return false;
    }
    const bool connected = (state_ == PoolState::AUTHORIZED);
    xSemaphoreGive(mutex_);
    return connected;
}

PoolState PoolClientBase::getState() const
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return PoolState::ERROR;
    }
    const PoolState s = state_;
    xSemaphoreGive(mutex_);
    return s;
}

PoolFailureInfo PoolClientBase::lastFailure() const
{
    PoolFailureInfo failure = {};
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        failure = failure_;
        xSemaphoreGive(mutex_);
    }
    return failure;
}

void PoolClientBase::recordFailureLocked(const PoolFailureInfo &failure)
{
    // The first cause is the one worth reporting: a refused login or setup is
    // followed by the link it drops, and that drop must not overwrite the reason.
    if (failure_.kind == PoolFailure::NONE)
    {
        failure_ = failure;
    }
}

void PoolClientBase::endSession(const PoolFailureInfo &failure)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        recordFailureLocked(failure);
        setStateLocked(PoolState::ERROR);
        xSemaphoreGive(mutex_);
    }

    // Runs on the receive task: drop rather than park. The supervisor sees ERROR
    // and decides whether to retry this pool or move to the other one.
    PoolTransport::instance().dropLink();
}

void PoolClientBase::setStateLocked(PoolState new_state)
{
    const bool was_connected = (state_ == PoolState::AUTHORIZED);
    const bool now_connected = (new_state == PoolState::AUTHORIZED);

    if (state_ == new_state)
    {
        return;
    }

    state_ = new_state;

    if (was_connected != now_connected)
    {
        PMCore::ConnectivityNotifier::instance().publishPoolState(
            now_connected ? PMCore::PoolConnectivityState::CONNECTED
                          : PMCore::PoolConnectivityState::DISCONNECTED);
    }
}

// ============================================================================
// Transport sink (IPoolProtocolSink)
// ============================================================================

void PoolClientBase::onLinkDown(PoolLinkDownReason reason)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }

    resetSessionLocked();

    if (reason == PoolLinkDownReason::LOCAL_REQUEST)
    {
        setStateLocked(PoolState::DISCONNECTED);
    }
    else
    {
        recordFailureLocked(makePoolFailure(PoolFailure::LINK_LOST,
                                            (reason == PoolLinkDownReason::PEER_CLOSED)
                                                ? "connection closed by the pool"
                                                : "connection lost"));
        setStateLocked(PoolState::ERROR);
    }

    xSemaphoreGive(mutex_);
}

// ============================================================================
// Callbacks
// ============================================================================

void PoolClientBase::setWorkCallback(WorkCallback callback, void *ctx)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        work_callback_ = callback;
        work_callback_ctx_ = ctx;
        xSemaphoreGive(mutex_);
    }
}

void PoolClientBase::setDifficultyCallback(DifficultyCallback callback, void *ctx)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        difficulty_callback_ = callback;
        difficulty_callback_ctx_ = ctx;
        xSemaphoreGive(mutex_);
    }
}

void PoolClientBase::setShareResponseCallback(ShareResponseCallback callback, void *ctx)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        share_response_callback_ = callback;
        share_response_callback_ctx_ = ctx;
        xSemaphoreGive(mutex_);
    }
}

// ============================================================================
// Status & Monitoring
// ============================================================================

esp_err_t PoolClientBase::getStatistics(PoolStats *stats) const
{
    if (stats == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    *stats = stats_;

    // Calculate uptime if currently connected
    if (state_ == PoolState::AUTHORIZED && connect_time_ms_ > 0U)
    {
        const uint64_t now_ms = esp_timer_get_time() / 1000;
        stats->uptime_ms = now_ms - connect_time_ms_;
    }

    xSemaphoreGive(mutex_);

    /* Transport counters are owned by PoolTransport. Merge them after releasing our
     * own mutex: the two locks must never nest. */
    PoolTransportStats transport_stats = {};
    if (PoolTransport::instance().getStats(&transport_stats) == ESP_OK)
    {
        stats->connection_count = transport_stats.connection_count;
        stats->disconnect_count = transport_stats.disconnect_count;
        stats->transport_error_count = transport_stats.transport_error_count;
        stats->bytes_sent = transport_stats.bytes_sent;
        stats->bytes_received = transport_stats.bytes_received;
    }

    return ESP_OK;
}

} // namespace PMPool
