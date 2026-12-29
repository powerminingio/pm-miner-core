// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_client_base.h
 * @brief Session lifecycle shared by the Stratum V1 and V2 clients
 *
 * Both pool clients run one session at a time over the shared PoolTransport and
 * keep the same session bookkeeping: the pool configuration, the connection
 * state and its connectivity notification, the first failure cause, the
 * protocol statistics, the three coordinator callbacks and the connect time,
 * all behind one mutex. This base holds that state and the IPoolClient /
 * IPoolProtocolSink members that do not depend on the protocol (connect,
 * disconnect, state queries, callbacks, statistics, link down). The clients
 * keep framing, message codecs and their handshakes.
 *
 * Hooks the clients provide:
 * - resetSessionLocked(): forget the previous session's protocol state.
 * - prepareConnectLocked(): per-protocol connect state and transport security.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pool/i_pool_client.h"
#include "pool/pool_transport.h"

namespace PMPool
{

/**
 * @brief Common half of StratumClient and Sv2Client (see file comment)
 *
 * Thread-safe: public methods take mutex_. `...Locked` members expect the
 * caller to hold it. The mutex is never held across a transport call.
 */
class PoolClientBase : public IPoolClient, public IPoolProtocolSink
{
  public:
    ~PoolClientBase() override;

    PoolClientBase(const PoolClientBase &) = delete;
    PoolClientBase &operator=(const PoolClientBase &) = delete;
    PoolClientBase(PoolClientBase &&) = delete;
    PoolClientBase &operator=(PoolClientBase &&) = delete;

    // ===== IPoolClient: Connection Management =====

    esp_err_t connect(const PoolConfig &config) final;
    esp_err_t disconnect() final;
    bool isConnected() const final;
    PoolState getState() const final;
    PoolFailureInfo lastFailure() const final;

    // ===== IPoolClient: Callbacks =====

    void setWorkCallback(WorkCallback callback, void *ctx) final;
    void setDifficultyCallback(DifficultyCallback callback, void *ctx) final;
    void setShareResponseCallback(ShareResponseCallback callback, void *ctx) final;

    // ===== IPoolClient: Status & Monitoring =====

    esp_err_t getStatistics(PoolStats *stats) const final;

    // ===== IPoolProtocolSink =====

    void onLinkDown(PoolLinkDownReason reason) final;

  protected:
    /**
     * @brief Create the mutex
     * @param log_tag Log tag of the derived client; must outlive the object
     */
    explicit PoolClientBase(const char *log_tag);

    /**
     * @brief Forget the previous session's protocol state; mutex_ held
     *
     * Runs on connect, link up and link down.
     */
    virtual void resetSessionLocked() = 0;

    /**
     * @brief Per-protocol connect step; mutex_ held
     *
     * Runs in connect() after resetSessionLocked() and before the state moves
     * to CONNECTING. Sets the protocol's own connect state and the transport's
     * TLS fields (hostname and port are already filled).
     *
     * @param transport_cfg Transport configuration for this session
     */
    virtual void prepareConnectLocked(PoolTransportConfig *transport_cfg) = 0;

    /**
     * @brief Set state and emit pool connectivity notifications on transitions
     *
     * Must be called with mutex_ held.
     */
    void setStateLocked(PoolState new_state);

    /**
     * @brief Record why the session failed (first cause wins); mutex_ held
     *
     * @param failure The failure to keep
     */
    void recordFailureLocked(const PoolFailureInfo &failure);

    /**
     * @brief End the session from the receive task: record why, go to ERROR,
     *        drop the link
     *
     * @param failure Why the session ends
     */
    void endSession(const PoolFailureInfo &failure);

    PoolConfig config_; ///< Pool configuration
    PoolState state_;   ///< Current connection state

    /// Statistics owned by this protocol (transport counters live in PoolTransport)
    PoolStats stats_;

    /// FreeRTOS primitives
    StaticSemaphore_t mutex_storage_ = {};
    SemaphoreHandle_t mutex_; ///< Mutex for thread safety

    /// Callbacks
    WorkCallback work_callback_;
    void *work_callback_ctx_;
    DifficultyCallback difficulty_callback_;
    void *difficulty_callback_ctx_;
    ShareResponseCallback share_response_callback_;
    void *share_response_callback_ctx_;

    /// Connection timing
    uint64_t connect_time_ms_; ///< Timestamp of last connection

    /// Why the last attempt or session ended; protected by mutex_
    PoolFailureInfo failure_;

  private:
    const char *log_tag_; ///< Derived client's log tag
};

} // namespace PMPool
