// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_client.h
 * @brief Stratum V1 Client for mining pool communication
 *
 * Implements the Stratum V1 protocol (JSON-RPC over TCP) for communicating
 * with Bitcoin mining pools. Handles subscription, authorization, work
 * notification, difficulty changes, and share submission.
 *
 * Protocol overview:
 * - Client sends: mining.configure (first; BIP 310 version rolling),
 *   mining.subscribe, mining.authorize, mining.suggest_difficulty,
 *   mining.submit
 * - Server sends: mining.notify (new work), mining.set_difficulty,
 *   mining.set_extranonce, mining.set_version_mask, client.reconnect
 * - Messages are JSON-RPC 1.0, newline-delimited
 * - Format: {"id": N, "method": "...", "params": [...]}
 *
 * Byte transport and the shared receive task live in PoolTransport, and the
 * pool supervisor decides when to reconnect; this class owns protocol state and
 * message encoding only. A session the pool refuses or breaks is ended here
 * (state ERROR, link dropped) with the reason in lastFailure().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "asic/asic_interface.h"
#include "helpers/json/json_view.h"
#include "pool/i_pool_client.h"
#include "pool/pool_client_base.h"
#include "pool/pool_transport.h"
#include "pool/stratum_work.h"

namespace PMPool
{

/// Maximum extranonce1 hex string length held by the Stratum V1 session
static constexpr size_t kMaxExtranonce1Length = 32;

/// mining.submit replies the session can still match to their request
static constexpr size_t kMaxPendingSubmits = 16U;

/**
 * @brief Stratum V1 Client
 *
 * Manages the Stratum V1 session over the shared PoolTransport. Incoming
 * bytes are framed on newlines inside onBytesReceived().
 *
 * Thread-safe: all public methods are mutex-protected.
 *
 * Usage:
 * @code
 *   PMPool::StratumClient client;
 *   PMPool::PoolConfig config = {};
 *   strncpy(config.hostname, "pool.example.com", sizeof(config.hostname));
 *   config.port = 3333;
 *   strncpy(config.worker, "user.worker1", sizeof(config.worker));
 *   strncpy(config.password, "x", sizeof(config.password));
 *
 *   client.connect(config);
 * @endcode
 */
class StratumClient final : public PoolClientBase
{
  public:
    StratumClient();
    ~StratumClient() override;

    // Delete copy/move constructors and assignment
    StratumClient(const StratumClient &) = delete;
    StratumClient &operator=(const StratumClient &) = delete;
    StratumClient(StratumClient &&) = delete;
    StratumClient &operator=(StratumClient &&) = delete;

    // Session lifecycle, state, callbacks and statistics: PoolClientBase.

    // ===== IPoolClient: protocol-specific =====

    PoolProtocol protocol() const override;
    esp_err_t submitShare(const PMAsic::MiningResult &result) override;
    esp_err_t generateNextWork(PMAsic::MiningWork *out_work) override;
    void reportHashrate(uint64_t hashrate_hps) override;
    esp_err_t getTelemetry(PoolTelemetry *out) const override;
    esp_err_t getJobSummary(PoolJobSummary *out) const override;

    // ===== IPoolProtocolSink =====

    esp_err_t onLinkUp() override;
    size_t onBytesReceived(uint8_t *data, size_t len) override;
    size_t maxFrameBytes() const override;
    void onFramingOverflow() override;

  private:
    // ===== PoolClientBase hooks =====

    /**
     * @brief Forget the previous session's job, extranonce, version mask and
     *        difficulty; mutex_ held
     *
     * The one client serves every V1 pool, so after a failover nothing of the
     * old pool may reach work built for the new one.
     */
    void resetSessionLocked() override;

    /// Per-protocol connect state and transport security; mutex_ held
    void prepareConnectLocked(PoolTransportConfig *transport_cfg) override;

    // ===== Stratum V1 handshake (sent only by the client itself) =====

    /**
     * @brief Send mining.configure message (BIP 310)
     *
     * Negotiates protocol extensions (version-rolling) with the pool.
     * Sent together with subscribe. If the pool refuses or ignores it,
     * mining proceeds without extensions.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t configure();

    /**
     * @brief Send mining.subscribe message
     *
     * Subscribes to mining notifications from the pool. Called automatically
     * after TCP connection is established.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t subscribe();

    /**
     * @brief Send mining.authorize message
     *
     * Authorizes the worker with the pool. Called automatically after
     * successful subscription.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t authorize();

    /**
     * @brief Suggest share difficulty to pool
     *
     * Sends mining.suggest_difficulty after successful authorization.
     *
     * @param difficulty Suggested share difficulty (must be > 0)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t suggestDifficulty(uint32_t difficulty);

    /**
     * @brief Send mining.extranonce.subscribe (NiceHash form) after authorize
     *
     * Asks the pool to re-key the session with mining.set_extranonce instead of
     * dropping the connection. Any reply, or none, changes nothing.
     */
    void subscribeExtranonce();

    /**
     * @brief Difficulty to suggest to the pool; mutex_ held
     *
     * The configured value (also the ASIC hit floor), else one share per
     * kSuggestShareIntervalS at the last reported hashrate rounded down to a power
     * of two, else 0 (no suggestion yet).
     */
    uint32_t suggestedDifficultyLocked() const;

    // ===== Internal Methods =====

    /**
     * @brief Send a JSON-RPC message over the shared transport
     *
     * Emits the JSON body and the newline delimiter as a single transport
     * operation so concurrent senders cannot interleave.
     *
     * @param json_str Null-terminated JSON string (newline appended automatically)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendMessage(const char *json_str);

    /**
     * @brief Build and send a JSON-RPC request from preformatted params JSON
     *
     * @param method Stratum method name
     * @param params_json JSON array text
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendRequestRaw(const char *method, const char *params_json);

    /**
     * @brief Build and send a JSON-RPC request with caller-selected ID
     *
     * @param req_id JSON-RPC request ID
     * @param method Stratum method name
     * @param params_json JSON array text
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendRequestRawWithId(int req_id, const char *method, const char *params_json);

    /**
     * @brief Get next JSON-RPC request ID
     * @return Next unique request ID
     */
    int getNextRequestId();

    // ===== Message Handling =====

    /**
     * @brief Process a single received JSON-RPC message
     *
     * @param json_str Raw JSON string
     */
    void processMessage(const char *json_str);

    /**
     * @brief Handle mining.notify message
     *
     * @param view Parsed JSON view
     * @param params JSON array of parameters
     */
    void handleMiningNotify(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *params);

    /**
     * @brief Build work from the stored job and hand it to the work callback
     *
     * Work reaches the ASIC only once the worker is authorized: a job notified
     * earlier is held and dispatched here when authorize succeeds.
     *
     * @param clean_jobs Discard queued and in-flight work first
     */
    void dispatchCurrentJob(bool clean_jobs);

    /**
     * @brief Take the next extranonce2: snapshot the counter, then advance it
     *
     * Caller holds mutex_. Used by mining.notify and generateNextWork().
     *
     * @param out_snapshot Receives the 32-byte counter before the increment
     * @param out_size Receives extranonce2_size_ (also when it is unusable)
     * @return false when the size is not 1..32 (nothing advanced)
     */
    bool nextExtranonce2Locked(uint8_t out_snapshot[32], int *out_size);

    /**
     * @brief Log an unusable extranonce2 size; call after releasing mutex_
     *
     * @param what Caller name for the log line
     * @param en2_size The size nextExtranonce2Locked() refused
     */
    static void logUnusableExtranonce2Size(const char *what, int en2_size);

    /**
     * @brief Handle mining.set_difficulty message
     *
     * @param view Parsed JSON view
     * @param params JSON array of parameters
     */
    void handleSetDifficulty(const PMHelpers::JsonView &view,
                             const PMHelpers::JsonToken *params);

    /**
     * @brief Handle mining.set_extranonce message
     *
     * @param view Parsed JSON view
     * @param params JSON array of parameters
     */
    void handleSetExtranonce(const PMHelpers::JsonView &view,
                             const PMHelpers::JsonToken *params);

    /**
     * @brief Handle mining.set_version_mask message
     *
     * @param view Parsed JSON view
     * @param params JSON array of parameters
     */
    void handleSetVersionMask(const PMHelpers::JsonView &view,
                              const PMHelpers::JsonToken *params);

    /**
     * @brief Handle client.reconnect message
     *
     * @param view Parsed JSON view
     * @param params JSON array of parameters
     */
    void handleClientReconnect(const PMHelpers::JsonView &view,
                               const PMHelpers::JsonToken *params);

    /**
     * @brief Answer a request the pool sent (it carries an id); notifications get nothing
     *
     * @param view Parsed JSON view
     * @param id_item The request's id, echoed as sent (number or string)
     * @param result_json JSON for "result"
     * @param error_json JSON for "error"
     */
    void sendReply(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *id_item,
                   const char *result_json, const char *error_json);

    /// client.show_message: keep the text for telemetry and log it
    void handleShowMessage(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *params);

    /**
     * @brief Handle JSON-RPC response (result to our request)
     *
     * @param id Request ID
     * @param view Parsed JSON view
     * @param result JSON result token
     * @param error JSON error token (may be null)
     */
    void handleResponse(int id, const PMHelpers::JsonView &view,
                        const PMHelpers::JsonToken *result,
                        const PMHelpers::JsonToken *error);

    /// Ids of this session's handshake and control requests
    struct RequestIds
    {
        int subscribe;          ///< mining.subscribe
        int authorize;          ///< mining.authorize
        int configure;          ///< mining.configure
        int suggest_difficulty;   ///< mining.suggest_difficulty
        int extranonce_subscribe; ///< mining.extranonce.subscribe
    };

    /**
     * @brief Read the outstanding request ids under one mutex take
     * @return The ids, all kNoRequestId if the mutex timed out
     */
    RequestIds snapshotRequestIds() const;

    /**
     * @brief Error reply: a refused handshake step ends the session, anything
     *        else is a rejected share
     */
    void handleErrorResponse(int id, const RequestIds &ids, const PMHelpers::JsonView &view,
                             const PMHelpers::JsonToken *error);

    /// mining.configure result: the version-rolling grant
    void handleConfigureResult(const PMHelpers::JsonView &view,
                               const PMHelpers::JsonToken *result);

    /// Log the granted version-rolling mask and how wide it is
    void logVersionRollingGrant(uint32_t mask);

    /// mining.subscribe result: extranonce1 and extranonce2 size, then authorize
    void handleSubscribeResult(const PMHelpers::JsonView &view,
                               const PMHelpers::JsonToken *result);

    /// Store extranonce1 from a subscribe result
    void storeSubscribeExtranonce1(const PMHelpers::JsonView &view,
                                   const PMHelpers::JsonToken *result);

    /**
     * @brief Store extranonce2 size from a subscribe result
     * @return false when the size is unusable and the session was ended
     */
    bool storeSubscribeExtranonce2Size(const PMHelpers::JsonView &view,
                                       const PMHelpers::JsonToken *result);

    /// mining.authorize result: AUTHORIZED and the suggested difficulty, or a refused login
    void handleAuthorizeResult(const PMHelpers::JsonView &view,
                               const PMHelpers::JsonToken *result);

    /// mining.submit result: count it and report it
    void handleShareResult(int id, const PMHelpers::JsonView &view,
                           const PMHelpers::JsonToken *result);

    /**
     * @brief mining.submit error: count and report the reject, and end the
     *        session on the codes that mean the login or subscription is gone
     *
     * @param error_code Stratum error code (0 when the pool sent none)
     * @param error_text Pool's text, may be empty
     */
    void handleShareError(int error_code, const char *error_text);

    /// Record an outstanding mining.submit id; mutex_ held
    void rememberSubmitLocked(int id);

    /**
     * @brief Match a reply to an outstanding mining.submit and forget it
     * @return true when id belongs to a share this session submitted
     */
    bool takeSubmitId(int id);

    /**
     * @brief Report one share result to the share-response callback
     *
     * @param response The pool's answer
     */
    void reportShareResponse(const ShareResponse &response);

    // ===== Member Variables =====

    std::atomic<int>
        next_request_id_; ///< Next JSON-RPC request ID (atomic — sendRequest called outside mutex)
    double difficulty_;   ///< Current pool difficulty (may be fractional)
    double pending_difficulty_;   ///< Pending pool difficulty (applies on next notify)
    bool has_pending_difficulty_; ///< True when pending_difficulty_ is queued
    bool difficulty_received_;    ///< The pool sent a difficulty this session
    uint32_t version_mask_;       ///< Version rolling mask
    char extranonce1_[kMaxExtranonce1Length];        ///< Extranonce1 hex string
    int extranonce2_size_;                           ///< Extranonce2 size in bytes
    uint8_t extranonce2_counter_[32];                ///< Auto-incrementing extranonce2 (big-endian)

    /// Pending request IDs for tracking handshake/control responses
    int subscribe_request_id_;
    int authorize_request_id_;
    int configure_request_id_;
    int suggest_difficulty_request_id_;
    int extranonce_subscribe_request_id_;

    /// Outstanding mining.submit ids (kNoRequestId = free); a reply to any other
    /// id is not a share
    int pending_submit_ids_[kMaxPendingSubmits];
    size_t pending_submit_next_; ///< Slot the next submit overwrites

    /// The receive task is skipping the tail of an over-long line (receive task only)
    bool discarding_line_;

    /// Stored job for extranonce2 regeneration
    StratumJob current_job_; ///< Last parsed mining.notify job
    uint8_t coinb2_slot_;    ///< Coinbase-part-2 store slot current_job_ points into
    bool has_job_;           ///< True after first mining.notify
    /// mining.set_extranonce arrived: shares are dropped and the next notify starts clean
    bool extranonce_changed_;
    uint64_t reported_hashrate_hps_; ///< Last reportHashrate() value (survives reconnects)
};

} // namespace PMPool
