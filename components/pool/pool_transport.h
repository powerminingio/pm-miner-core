// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_transport.h
 * @brief Shared byte transport and receive task for all pool protocols
 *
 * Owns the single TCP/TLS connection to the pool, the single static receive
 * task, the transmit mutex and the receive accumulation buffer. Exactly one
 * IPoolProtocolSink may be attached at a time, so adding a second protocol
 * implementation costs no additional internal DRAM.
 *
 * Framing-agnostic: the transport moves bytes and never scans for newlines or
 * length prefixes. Framing belongs to the attached protocol, which reports how
 * many leading bytes it consumed.
 *
 * Task ownership: the receive task is created once at boot by prepareReceiveTask() and parks on
 * xTaskNotifyWait() until a link opens. It is never deleted. It is named "stratum_recv" but serves
 * every pool protocol.
 *
 * The transport never reconnects on its own. When a link drops, the receive
 * task tells the protocol, fires the link-down hook and parks; the pool
 * supervisor decides when, and to which pool, to connect again.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "helpers/memory/stack_watch.h"
#include "esp_err.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "core/generated/component_manifest.h"
#include "pool/i_pool_client.h"

namespace PMPool
{

/// Receive accumulation buffer size
static constexpr size_t kRecvBufferSize = GeneratedConfig::Pool::kRecvBufferSize;

/// Transmit staging buffer size (one outgoing message, before any encryption)
static constexpr size_t kTxStagingBufferSize = 1024U;

/// Socket receive timeout in milliseconds (a timeout is not an error; it just loops)
static constexpr uint32_t kSocketRecvTimeoutMs = 30000;

/// TCP connect timeout; for TLS it bounds connect plus handshake
static constexpr uint32_t kConnectTimeoutMs = 10000;

/// TCP keepalive: idle seconds before the first probe
static constexpr int kKeepAliveIdleSec = 30;

/// TCP keepalive: seconds between probes
static constexpr int kKeepAliveIntervalSec = 10;

/// TCP keepalive: unanswered probes before the link is declared dead
static constexpr int kKeepAliveProbeCount = 3;

/**
 * @brief Called on the receive task after a link drops
 *
 * Must not block: it only wakes whoever decides what happens next.
 *
 * @param ctx Caller-supplied context
 */
using PoolLinkDownHook = void (*)(void *ctx);

/**
 * @brief Transport-level connection parameters
 *
 * Derived from PoolConfig by the protocol. The transport is deliberately
 * unaware of worker names, difficulty and protocol version.
 */
struct PoolTransportConfig
{
    char hostname[kMaxHostnameLength]; ///< Pool hostname or IP
    uint16_t port;                     ///< Pool port
    bool use_tls;                      ///< Wrap the socket in ESP-TLS
    bool skip_cert_verify;             ///< Skip TLS certificate verification (insecure)
};

/**
 * @brief Scatter-gather element for atomic multi-part sends
 */
struct PoolIoVec
{
    const void *data; ///< Payload pointer
    size_t len;       ///< Payload length in bytes
};

/**
 * @brief Transport byte and error counters, owned by the transport
 */
struct PoolTransportStats
{
    uint64_t bytes_sent;            ///< Total bytes written to the link
    uint64_t bytes_received;        ///< Total bytes read from the link
    uint32_t connection_count;      ///< Successful opens
    uint32_t disconnect_count;      ///< Closes after the link had been up
    uint32_t transport_error_count; ///< Fatal socket/TLS failures
};

/**
 * @brief Shared pool byte transport (single instance)
 */
class PoolTransport
{
  public:
    /**
     * @brief Get the process-wide transport instance
     * @return Reference to the single PoolTransport
     */
    static PoolTransport &instance();

    // Delete copy/move constructors and assignment
    PoolTransport(const PoolTransport &) = delete;
    PoolTransport &operator=(const PoolTransport &) = delete;
    PoolTransport(PoolTransport &&) = delete;
    PoolTransport &operator=(PoolTransport &&) = delete;

    /**
     * @brief Create the static receive task once (parked until a link opens)
     *
     * Call during system init so stack/link failures surface before the first
     * pool connect. Idempotent.
     *
     * @return ESP_OK on success, ESP_ERR_NO_MEM when task creation fails
     */
    esp_err_t prepareReceiveTask();

    /**
     * @brief Bind a protocol to the transport
     *
     * Resets the transport counters so a protocol switch cannot produce a
     * bogus delta in gateway metrics.
     *
     * @param sink Protocol hooks; must outlive the attachment
     * @param config Transport parameters
     * @return ESP_OK, ESP_ERR_INVALID_ARG when sink is null or its frame size
     *         exceeds the receive buffer, ESP_ERR_INVALID_STATE when another
     *         sink is still attached
     */
    esp_err_t attach(IPoolProtocolSink *sink, const PoolTransportConfig &config);

    /**
     * @brief Unbind the protocol after the link has been closed
     *
     * @param sink The sink previously passed to attach()
     */
    void detach(IPoolProtocolSink *sink);

    /**
     * @brief Open the link, wake the receive task, run the protocol handshake
     *
     * Blocking. Runs DNS, TCP connect and the optional TLS handshake on the
     * calling task, wakes the receive task so replies are read, then invokes
     * IPoolProtocolSink::onLinkUp() and propagates its result. The wake must
     * precede onLinkUp(): the protocol handshake is asynchronous and its reply
     * arrives on the receive task. On failure lastOpenFailure() says why.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t open();

    /**
     * @brief Why the last open() failed
     * @return DNS, CONNECT or TLS with the error as detail; PROTOCOL when the
     *         link came up but the handshake could not be sent; NONE after a
     *         successful open
     */
    PoolFailureInfo lastOpenFailure() const;

    /**
     * @brief Close the link and wait for the receive task to park
     *
     * Only the receive task may free the socket or TLS context while it could
     * be reading from it: this shuts the socket down to wake the reader, waits
     * for it to park and only then frees the link. Freeing the TLS context under
     * a blocked esp_tls_conn_read() corrupted the heap.
     *
     * Never touches transport_error_count: an orderly close is not an error.
     *
     * @param reason Propagated to IPoolProtocolSink::onLinkDown()
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t close(PoolLinkDownReason reason);

    /**
     * @brief Check whether the byte link is currently established
     * @return true when a socket or TLS session is open
     */
    bool isLinkUp() const;

    /**
     * @brief Tear the link down without waiting for the receive task to park
     *
     * For protocols ending a session from inside onBytesReceived(), where
     * waiting for the receive task would deadlock because that task is the
     * caller. The receive loop notices the closed link, fires the link-down
     * hook and parks. The protocol records why before calling this.
     *
     * Meant for the receive task. From any other task it only shuts the socket
     * down; the receive task then frees the link on its error path.
     */
    void dropLink();

    /**
     * @brief Register the hook fired on the receive task after a link drops
     *
     * Not fired for close(): whoever closes the link already knows.
     *
     * @param hook Non-blocking callback, or nullptr to remove it
     * @param ctx Context passed back to the hook
     */
    void setLinkDownHook(PoolLinkDownHook hook, void *ctx);

    /**
     * @brief Check whether the receive task is parked
     * @return true when the receive task is waiting for a wake notification
     */
    bool isParked() const;

    /**
     * @brief Check whether the transmit staging lock exists
     * @return true when acquireTxStaging() can succeed
     */
    bool txStagingReady() const;

    /**
     * @brief Lock the shared transmit staging buffer
     *
     * Only one protocol is attached at a time, so every client composes its outgoing
     * message in this one kTxStagingBufferSize-byte PSRAM buffer. Release it with
     * releaseTxStaging() once the message has been sent.
     *
     * @param timeout_ms How long to wait for the lock
     * @return The buffer, or nullptr when the lock was not taken
     */
    void *acquireTxStaging(uint32_t timeout_ms);

    /**
     * @brief Unlock the transmit staging buffer taken by acquireTxStaging()
     */
    void releaseTxStaging();

    /**
     * @brief Send one contiguous buffer
     *
     * @param data Payload pointer
     * @param len Payload length in bytes
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t send(const void *data, size_t len);

    /**
     * @brief Send several buffers as one logical unit under a single lock
     *
     * Lets a newline-delimited protocol append its terminator, and a
     * length-prefixed protocol emit header and payload, without another task
     * interleaving a write in between.
     *
     * @param vecs Array of payload descriptors
     * @param count Number of descriptors
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendv(const PoolIoVec *vecs, size_t count);

    /**
     * @brief Record a pool-requested endpoint for the next connect
     *
     * Supports pool-initiated redirection (Stratum V1 client.reconnect,
     * Stratum V2 Reconnect). The transport only stores it; the supervisor
     * collects it with takeRedirect() and connects there.
     *
     * @param hostname New hostname, or nullptr to keep the current value
     * @param port New port, or 0 to keep the current value
     */
    void redirect(const char *hostname, uint16_t port);

    /**
     * @brief Collect and clear the endpoint recorded by redirect()
     *
     * Missing parts are filled from the current session's endpoint.
     *
     * @param out_hostname Output hostname buffer
     * @param hostname_len Output buffer size
     * @param out_port Output port
     * @return true when a redirect was pending
     */
    bool takeRedirect(char *out_hostname, size_t hostname_len, uint16_t *out_port);

    /**
     * @brief Check that a pool endpoint is reachable, without a session
     *
     * Resolves the host and opens, then closes, a TCP connection on its own
     * socket. Never touches the session link. Blocking for up to timeout_ms
     * plus DNS time.
     *
     * @param hostname Pool host name or IP
     * @param port Pool port
     * @param timeout_ms TCP connect timeout
     * @param out_failure Optional: why the probe failed
     * @return ESP_OK when the endpoint accepted a TCP connection
     */
    static esp_err_t probeEndpoint(const char *hostname, uint16_t port, uint32_t timeout_ms,
                                   PoolFailureInfo *out_failure);

    /**
     * @brief Snapshot transport byte and error counters
     *
     * @param out Output counters structure
     * @return ESP_OK on success, ESP_ERR_INVALID_ARG on null output
     */
    esp_err_t getStats(PoolTransportStats *out) const;

#if defined(PM_HOST_TEST)
    friend struct PoolTransportTestAccess;
#endif

  private:
    PoolTransport();
    ~PoolTransport() = default;

    /**
     * @brief Establish the socket or TLS session (no protocol handshake)
     * @param out_failure Why it failed (untouched on success)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t openLink(PoolFailureInfo *out_failure);

    /**
     * @brief Tear down the socket or TLS session
     *
     * Frees the TLS context and closes the socket: call it only from the
     * receive task or once that task has parked.
     */
    void closeLink();

    /**
     * @brief Shut the socket down so a blocked read returns, freeing nothing
     */
    void interruptLink();

    /**
     * @brief Read from the TLS session without ever blocking inside mbedTLS
     *
     * mbedTLS contexts are not thread-safe and sendv() writes from other tasks,
     * so every call on the TLS context runs under io_mutex_ on a non-blocking
     * socket. The wait for data is a select() outside the lock.
     *
     * @return bytes read, 0 when the peer closed, ESP_TLS_ERR_SSL_WANT_READ when
     *         there is nothing yet (or the link is stopping), another negative
     *         value on error
     */
    int readTls(uint8_t *dst, size_t space);

    /**
     * @brief Wait until the TLS socket can make progress for a pending write
     * @param want_read true when mbedTLS asked to read (WANT_READ), else write
     * @param deadline_ticks Absolute tick count at which to give up
     * @return true when the socket is ready, false on timeout or error
     */
    bool waitTlsSocket(bool want_read, TickType_t deadline_ticks) const;

    /**
     * @brief Wait until the receive task has parked
     * @param timeout_ms Upper bound on the wait
     * @return true once parked, false on timeout
     */
    bool waitForReceiverParked(uint32_t timeout_ms) const;

    /**
     * @brief Stop the receive task and free the link from another task
     *
     * stop_requested_ is set, the socket is shut down to wake the reader, and
     * the link is freed only after the reader has parked. If it never parks the
     * link is abandoned rather than freed under it.
     */
    void stopReceiverAndCloseLink();

    /**
     * @brief True when the caller is the shared receive task
     */
    bool onReceiveTask() const;

    /**
     * @brief Record a fatal transport failure
     */
    void recordTransportError();

    /**
     * @brief Create the static receive task once and park until a link wakes it
     * @return ESP_OK on success, ESP_ERR_NO_MEM when task creation fails
     */
    esp_err_t ensureRecvTaskStarted();

    /**
     * @brief Receive task entry point
     * @param arg Pointer to the PoolTransport instance
     */
    static void receiveTask(void *arg);

    /**
     * @brief Read and dispatch to the sink until stopped or the link drops
     */
    void receiveLoop();

    /**
     * @brief Tell the protocol and the supervisor that the link dropped
     * @param reason Passed to IPoolProtocolSink::onLinkDown()
     */
    void reportLinkLost(PoolLinkDownReason reason);

    /**
     * @brief Fire the link-down hook, if one is registered
     */
    void fireLinkDownHook();

    /**
     * @brief Write all bytes of one buffer; caller holds io_mutex_
     *
     * @param data Payload pointer
     * @param len Payload length in bytes
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendAllLocked(const void *data, size_t len);

    PoolTransportConfig config_;            ///< Active transport configuration
    std::atomic<IPoolProtocolSink *> sink_; ///< Attached protocol (null when idle)
    int socket_fd_;                         ///< TCP socket descriptor (plain TCP)
    esp_tls_t *tls_handle_;                 ///< ESP-TLS handle (null when plain)
    std::atomic<bool> stop_requested_;      ///< Signal the receive task to park
    std::atomic<bool> recv_parked_;         ///< Receive task waits for a wake notification
    PMHelpers::StackWatch recv_stack_watch_; ///< Receive task stack low-water mark
    size_t rx_len_;                         ///< Unconsumed bytes in the receive buffer

    PoolTransportStats stats_; ///< Transport byte/error counters

    PoolFailureInfo open_failure_; ///< Why the last open() failed; under io_mutex_

    char redirect_host_[kMaxHostnameLength]; ///< Pool-requested host; under io_mutex_
    uint16_t redirect_port_;                 ///< Pool-requested port; under io_mutex_
    bool redirect_pending_;                  ///< redirect() ran since takeRedirect()

    std::atomic<PoolLinkDownHook> link_down_hook_; ///< Fired after a link drops
    std::atomic<void *> link_down_hook_ctx_;       ///< Context for link_down_hook_

    StaticSemaphore_t io_mutex_storage_ = {}; ///< Static storage for io_mutex_
    SemaphoreHandle_t io_mutex_;              ///< Serializes link state and writes
    StaticSemaphore_t tx_mutex_storage_ = {}; ///< Static storage for tx_mutex_
    SemaphoreHandle_t tx_mutex_;              ///< Guards the transmit staging buffer
    TaskHandle_t recv_task_;                  ///< Shared receive task handle
};

} // namespace PMPool
