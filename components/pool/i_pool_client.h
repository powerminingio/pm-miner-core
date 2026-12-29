// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i_pool_client.h
 * @brief Protocol-agnostic mining pool client interface
 *
 * Defines the contract shared by every pool protocol implementation
 * (Stratum V1, Stratum V2). The device gateway depends only on this header;
 * only the composition root (system_init) knows the concrete clients.
 *
 * Two interfaces live here:
 * - IPoolClient       : north-bound API used by system_init / device gateway
 * - IPoolProtocolSink : south-bound API called by PoolTransport
 *
 * A concrete client implements both. Exactly one client may be attached to
 * the shared transport at a time.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "asic/asic_interface.h"
#include "pool/coinbase_info.h"

namespace PMPool
{

/// Maximum hostname length
static constexpr size_t kMaxHostnameLength = 128;

/// Maximum worker name length
static constexpr size_t kMaxWorkerLength = 128;

/// Maximum password length
static constexpr size_t kMaxPasswordLength = 64;

/// Maximum extranonce hex string exposed through telemetry (32 bytes + NUL)
static constexpr size_t kMaxTelemetryExtranonceHexLength = 65;

/// Maximum pool authority public key length (base58-check, Stratum V2 Noise)
static constexpr size_t kMaxAuthorityKeyLength = 64;

/// Maximum job identifier length exposed through telemetry
static constexpr size_t kMaxTelemetryJobIdLength = PMAsic::kMaxJobIdStringLength;

/// Longest pool text message kept (client.show_message), terminator included
static constexpr size_t kMaxPoolMessageLength = 128;

/**
 * @brief Wire protocol spoken to the pool
 */
enum class PoolProtocol : uint8_t
{
    STRATUM_V1 = 0, ///< JSON-RPC, newline-delimited text
    STRATUM_V2 = 1  ///< Binary, length-prefixed framing
};

/**
 * @brief Protocol-agnostic pool connection state
 *
 * Enumerator names are inherited verbatim from the original Stratum V1 state
 * machine so the gateway's JSON state strings stay stable. Stratum V2 maps
 * SetupConnection sent -> SUBSCRIBING, .Success -> SUBSCRIBED,
 * OpenMiningChannel sent -> AUTHORIZING, .Success -> AUTHORIZED.
 */
enum class PoolState : uint8_t
{
    DISCONNECTED, ///< Not connected to pool
    CONNECTING,   ///< Transport connection in progress
    CONNECTED,    ///< Transport up, handshake not started
    SUBSCRIBING,  ///< Session setup request sent, awaiting response
    SUBSCRIBED,   ///< Session established, worker not yet authorized
    AUTHORIZING,  ///< Worker authorization sent, awaiting response
    AUTHORIZED,   ///< Fully connected, authorized, receiving work
    ERROR         ///< Session ended; lastFailure() says why. The pool supervisor reconnects.
};

/**
 * @brief Why a connect attempt or a session ended
 *
 * Shared by the transport, both protocol clients and the pool supervisor, which
 * maps each kind onto a fault code. The protocol reports the kinds it can see;
 * HANDSHAKE_TIMEOUT and STALE_JOB are decided by the supervisor's deadlines.
 */
enum class PoolFailure : uint8_t
{
    NONE = 0,          ///< Nothing recorded
    DNS,               ///< The host name did not resolve
    CONNECT,           ///< TCP connect refused, unreachable or timed out
    TLS,               ///< TLS handshake or certificate check failed
    LINK_LOST,         ///< An established link dropped, or went silent
    HANDSHAKE_TIMEOUT, ///< The pool took the link but did not finish the login in time
    AUTH_REJECTED,     ///< The pool refused the worker login or the mining channel
    PROTOCOL,          ///< The pool refused the session or sent something unusable
    STALE_JOB,         ///< The session stayed up but sent no new job for too long
    REDIRECT,          ///< The pool asked for a reconnect; not a failure
    CONFIG             ///< The pool settings cannot be used (URL, user or password)
};

/// Failure detail length including the terminator (matches the fault registry)
static constexpr size_t kPoolFailureDetailLength = 48U;

/**
 * @brief A failure kind plus the server's text or the error that caused it
 */
struct PoolFailureInfo
{
    PoolFailure kind;                      ///< What went wrong
    char detail[kPoolFailureDetailLength]; ///< Reject text, errno or error name
    uint32_t retry_after_s;                ///< REDIRECT only: the pool's requested wait
};

/**
 * @brief Append text to a detail buffer, truncating to fit
 *
 * Truncation is intended (details are short labels), so this copies by hand
 * rather than through snprintf("%s"), which the firmware build rejects as
 * possible truncation.
 *
 * @param detail Terminated buffer to append to
 * @param detail_size Size of the buffer
 * @param text Text to append, or nullptr
 */
inline void appendPoolDetail(char *detail, size_t detail_size, const char *text)
{
    if ((detail == nullptr) || (detail_size == 0U) || (text == nullptr))
    {
        return;
    }

    size_t used = 0U;
    while ((used < (detail_size - 1U)) && (detail[used] != '\0'))
    {
        used++;
    }
    for (size_t i = 0U; (text[i] != '\0') && ((used + 1U) < detail_size); i++)
    {
        detail[used] = text[i];
        used++;
    }
    detail[used] = '\0';
}

/**
 * @brief Build a PoolFailureInfo
 *
 * @param kind Failure kind
 * @param detail Detail text, truncated to fit, or nullptr
 * @return The filled record (retry_after_s zero)
 */
inline PoolFailureInfo makePoolFailure(PoolFailure kind, const char *detail)
{
    PoolFailureInfo info = {};
    info.kind = kind;
    appendPoolDetail(info.detail, sizeof(info.detail), detail);
    return info;
}

/**
 * @brief Pool connection configuration (protocol-agnostic)
 */
struct PoolConfig
{
    char hostname[kMaxHostnameLength]; ///< Pool hostname or IP
    uint16_t port;                     ///< Pool port
    char worker[kMaxWorkerLength];     ///< Worker name (e.g., "user.worker1")
    char password[kMaxPasswordLength]; ///< Worker password (often "x")
    uint32_t suggest_difficulty;       ///< Suggested share difficulty (0 = disabled)
    bool use_tls;                      ///< Enable TLS encryption (Stratum V1 only)
    bool skip_cert_verify;             ///< Skip TLS certificate verification (insecure)
    bool use_noise;                    ///< Enable Noise encryption (Stratum V2 only)
    PoolProtocol protocol;             ///< Wire protocol selected from the URL scheme
    char authority_key[kMaxAuthorityKeyLength]; ///< Pool authority pubkey (V2 Noise)
};

/**
 * @brief Pool client statistics (protocol-agnostic)
 */
struct PoolStats
{
    uint32_t shares_submitted;      ///< Total shares submitted
    uint32_t shares_accepted;       ///< Shares accepted by pool
    uint32_t shares_rejected;       ///< Shares rejected by pool
    uint32_t connection_count;      ///< Number of connections made
    uint32_t disconnect_count;      ///< Number of disconnections
    uint32_t transport_error_count; ///< Fatal pool transport failures
    uint64_t bytes_sent;            ///< Total bytes sent
    uint64_t bytes_received;        ///< Total bytes received
    uint64_t uptime_ms;             ///< Time connected in ms
};

/**
 * @brief Protocol-specific telemetry snapshot
 *
 * Flat POD so the gateway can render pool detail without knowing which
 * protocol is active. Fields a protocol cannot supply stay zeroed and their
 * has_* flag stays false.
 */
struct PoolTelemetry
{
    PoolProtocol protocol;    ///< Active wire protocol
    PoolState state;          ///< Current connection state
    bool link_encrypted;      ///< Transport is encrypted (TLS or Noise)
    bool cert_verify_skipped; ///< Peer verification explicitly disabled

    bool has_version_mask; ///< version_mask is valid
    uint32_t version_mask; ///< Version-rolling mask granted by pool

    bool has_extranonce; ///< extranonce1 / extranonce2_size are valid
    /// Extranonce1 (V1) or extranonce prefix (V2) as hex. Sized for the full
    /// 32-byte Stratum V2 prefix, which is wider than a V1 extranonce1.
    char extranonce1[kMaxTelemetryExtranonceHexLength];
    int extranonce2_size; ///< Rollable extranonce size in bytes

    bool has_job;                          ///< job_id / job_ntime are valid
    char job_id[kMaxTelemetryJobIdLength]; ///< Current job identifier
    uint32_t job_ntime;                    ///< Current job timestamp

    bool has_channel;    ///< channel_id is valid (Stratum V2 only)
    uint32_t channel_id; ///< Mining channel id (Stratum V2 only)

    bool has_message;                     ///< message / message_age_s are valid
    char message[kMaxPoolMessageLength];  ///< Last text the pool sent (client.show_message)
    uint32_t message_age_s;               ///< Seconds since it arrived
};

/**
 * @brief Callback for new mining work from pool
 *
 * @param work Pointer to the new mining work
 * @param clean_jobs If true, discard all previous work
 * @param ctx Caller-supplied context
 */
using WorkCallback = void (*)(const PMAsic::MiningWork &work, bool clean_jobs, void *ctx);

/**
 * @brief Callback for difficulty changes from pool
 *
 * @param difficulty New pool difficulty
 * @param ctx Caller-supplied context
 */
using DifficultyCallback = void (*)(double difficulty, void *ctx);

/**
 * @brief The pool's answer to one submitted share
 */
struct ShareResponse
{
    bool accepted;      ///< true when the pool credited the share
    bool stale;         ///< Rejected because the job was already replaced
    const char *reason; ///< Pool's reject text (valid during the callback only), or nullptr
};

/**
 * @brief Callback for share submission responses from pool
 *
 * @param response Accepted/rejected, and why a share was rejected
 * @param ctx Caller-supplied context
 */
using ShareResponseCallback = void (*)(const ShareResponse &response, void *ctx);

/**
 * @brief Protocol-agnostic mining pool client
 *
 * Implementations own protocol state and message encoding only. Byte
 * transport and the shared receive task belong to PoolTransport; deciding
 * when and where to reconnect belongs to the pool supervisor.
 */
class IPoolClient
{
  public:
    virtual ~IPoolClient() = default;

    // ===== Connection Management =====

    /**
     * @brief Connect to mining pool and start the protocol handshake
     *
     * Blocking, and runs on the caller's task. ESP_OK only means the link is up
     * and the first handshake message was sent; the login completes later, on
     * the receive task. On failure lastFailure() says why.
     *
     * @param config Pool connection configuration
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t connect(const PoolConfig &config) = 0;

    /**
     * @brief Disconnect from mining pool and release the shared transport
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t disconnect() = 0;

    /**
     * @brief Check if connected and authorized
     * @return true when state is AUTHORIZED
     */
    virtual bool isConnected() const = 0;

    /**
     * @brief Get current connection state
     * @return Current PoolState
     */
    virtual PoolState getState() const = 0;

    /**
     * @brief Get the wire protocol this client implements
     * @return PoolProtocol value
     */
    virtual PoolProtocol protocol() const = 0;

    /**
     * @brief Why the last connect attempt or session ended
     *
     * Cleared by connect(); kept through disconnect() so the supervisor can
     * read it after tearing the session down.
     *
     * @return The failure kind and its detail (kind NONE when nothing failed)
     */
    virtual PoolFailureInfo lastFailure() const = 0;

    // ===== Mining =====

    /**
     * @brief Submit a share to the pool
     *
     * @param result Mining result containing the nonce and job info
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t submitShare(const PMAsic::MiningResult &result) = 0;

    /**
     * @brief Generate next work unit with a fresh rollable extranonce
     *
     * @param out_work Output MiningWork structure
     * @return ESP_OK on success, ESP_ERR_NOT_FOUND if no job is stored,
     *         ESP_ERR_NOT_SUPPORTED when the session has no extranonce space
     */
    virtual esp_err_t generateNextWork(PMAsic::MiningWork *out_work) = 0;

    /**
     * @brief Report the measured aggregate hashrate to the pool
     *
     * Stratum V2 declares a nominal hashrate when a channel opens and refreshes
     * it with UpdateChannel so the pool's vardiff tracks the device. Protocols
     * that have no equivalent ignore this.
     *
     * @param hashrate_hps Measured hashrate in hashes per second
     */
    virtual void reportHashrate(uint64_t hashrate_hps) = 0;

    // ===== Callbacks =====

    /**
     * @brief Set callback for new mining work
     *
     * @param callback Function to call when new work arrives
     * @param ctx Context passed back to the callback
     */
    virtual void setWorkCallback(WorkCallback callback, void *ctx) = 0;

    /**
     * @brief Set callback for difficulty changes
     *
     * @param callback Function to call when difficulty changes
     * @param ctx Context passed back to the callback
     */
    virtual void setDifficultyCallback(DifficultyCallback callback, void *ctx) = 0;

    /**
     * @brief Set callback for share submission responses
     *
     * @param callback Function to call when the pool responds to a share
     * @param ctx Context passed back to the callback
     */
    virtual void setShareResponseCallback(ShareResponseCallback callback, void *ctx) = 0;

    // ===== Status & Monitoring =====

    /**
     * @brief Get client statistics
     *
     * @param stats Output statistics structure
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t getStatistics(PoolStats *stats) const = 0;

    /**
     * @brief Get protocol-specific telemetry snapshot
     *
     * @param out Output telemetry structure, zeroed by the callee on entry
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t getTelemetry(PoolTelemetry *out) const = 0;

    /**
     * @brief The block the current job builds on, for the status screens
     *
     * Small on purpose: it is read on every display frame, from the UI tasks' stacks.
     *
     * @param out Summary, zeroed by the callee on entry
     * @return ESP_OK with a job; ESP_ERR_NOT_FOUND without one; ESP_ERR_NOT_SUPPORTED
     *         when the protocol carries no coinbase (the default)
     */
    virtual esp_err_t getJobSummary(PoolJobSummary *out) const
    {
        if (out != nullptr)
        {
            *out = PoolJobSummary{};
        }
        return ESP_ERR_NOT_SUPPORTED;
    }
};

/**
 * @brief Reason a pool link was torn down
 */
enum class PoolLinkDownReason : uint8_t
{
    LOCAL_REQUEST,  ///< disconnect() was called by the application
    PEER_CLOSED,    ///< Pool closed the connection
    TRANSPORT_ERROR ///< Socket or TLS read/write failure
};

/**
 * @brief South-bound hooks PoolTransport invokes on the active protocol
 *
 * onLinkUp() runs on the task that called connect(). onBytesReceived() and
 * onLinkDown() for a dropped link run on the shared receive task.
 * Implementations must never hold their own mutex across a
 * PoolTransport::send() call.
 */
class IPoolProtocolSink
{
  public:
    virtual ~IPoolProtocolSink() = default;

    /**
     * @brief Transport is up; start the protocol handshake
     *
     * Called synchronously after every successful open, and only after the
     * receive task has been woken so replies are read.
     * Returning non-ESP_OK makes the transport tear the link down.
     *
     * @return ESP_OK when the handshake was sent successfully
     */
    virtual esp_err_t onLinkUp() = 0;

    /**
     * @brief Consume received bytes and report how many were framed off
     *
     * The transport never inspects the byte stream. Return the count of
     * leading bytes fully consumed; the remainder is retained and re-offered
     * with the next chunk. Returning 0 means "need more bytes".
     *
     * The buffer is mutable: a protocol may terminate strings in place while
     * consuming them.
     *
     * @param data Pointer to accumulated, unconsumed bytes
     * @param len Number of bytes available
     * @return Number of leading bytes consumed
     */
    virtual size_t onBytesReceived(uint8_t *data, size_t len) = 0;

    /**
     * @brief Largest single frame this protocol can ever need to buffer
     *
     * Checked against the transport's receive buffer at attach time so a
     * protocol can never wedge on a frame that cannot fit.
     *
     * @return Maximum frame size in bytes
     */
    virtual size_t maxFrameBytes() const = 0;

    /**
     * @brief Accumulation buffer filled without a complete frame
     *
     * The protocol must reset any partial framing state; the transport
     * discards the buffer contents after this returns.
     */
    virtual void onFramingOverflow() = 0;

    /**
     * @brief Transport went down; reset protocol session state
     *
     * @param reason Why the link was torn down
     */
    virtual void onLinkDown(PoolLinkDownReason reason) = 0;
};

} // namespace PMPool
