// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_client.h
 * @brief Stratum V2 mining client
 *
 * Speaks the Stratum V2 Mining protocol over the shared PoolTransport. The
 * device opens an extended channel by default, because an extended channel
 * carries coinbase_tx_prefix / coinbase_tx_suffix / merkle_path — the same shape
 * Stratum V1 work construction already uses — and grants local extranonce space
 * so the miner can refresh work itself when the nonce range is exhausted. If the
 * server refuses an extended channel the client falls back to a standard
 * channel, where the pool precomputes the merkle root and the device rolls only
 * nonce, version and nTime.
 *
 * Encryption is optional. A `stratum2+tcp://` URL speaks plaintext, which is
 * what a translator or proxy on a trusted LAN expects; `stratum2+noise://`
 * runs the Noise_NX handshake first and then encrypts every frame, which is what
 * the specification requires for a remote pool.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "asic/asic_interface.h"
#include "pool/i_pool_client.h"
#include "pool/pool_client_base.h"
#include "pool/pool_transport.h"
#include "pool/sv2/sv2_codec.h"
#include "pool/sv2/sv2_noise.h"

namespace PMPool
{

/// Number of jobs retained so a future job survives until its SetNewPrevHash
static constexpr size_t kSv2JobCacheSize = 4U;

/// Default nominal hashrate declared before the ASICs report a measurement
static constexpr float kSv2DefaultNominalHashrate = 5.0e11F;

/// Minimum interval between UpdateChannel hashrate refreshes
static constexpr uint64_t kSv2HashrateUpdateIntervalMs = 300000ULL;

/// A hashrate this far from the declared one (percent) is reported sooner
static constexpr uint32_t kSv2HashrateDriftPercent = 10U;

/// Soonest a drifted hashrate is reported after the previous UpdateChannel
static constexpr uint64_t kSv2HashrateDriftMinIntervalMs = 60000ULL;

/**
 * @brief One mining job retained by the client
 *
 * Holds either an extended job (coinbase parts plus merkle path) or a standard
 * job (precomputed merkle root), tagged by `extended`.
 */
struct Sv2Job
{
    uint32_t job_id;              ///< Server's job identifier
    bool valid;                   ///< Slot holds a job
    bool extended;                ///< Extended job, not a standard one
    bool version_rolling_allowed; ///< BIP320 bits may be rolled
    bool has_min_ntime;           ///< False while the job is a future job
    uint32_t min_ntime;           ///< Smallest usable nTime once activated
    uint32_t version;             ///< Block header version

    /// Extended job payload
    uint8_t coinbase_prefix[Sv2::kMaxCoinbasePrefix];
    uint16_t coinbase_prefix_len;
    uint8_t coinbase_suffix[Sv2::kMaxCoinbaseSuffix];
    uint16_t coinbase_suffix_len;
    uint8_t merkle_path[Sv2::kMaxMerklePath][Sv2::kU256Bytes];
    uint8_t merkle_path_count;

    /// Standard job payload
    uint8_t merkle_root[Sv2::kU256Bytes];
};

/**
 * @brief Stratum V2 mining client
 *
 * Thread-safe: all public methods are mutex-protected. Protocol callbacks run
 * on the shared receive task.
 */
class Sv2Client final : public PoolClientBase
{
  public:
    Sv2Client();
    ~Sv2Client() override;

    // Delete copy/move constructors and assignment
    Sv2Client(const Sv2Client &) = delete;
    Sv2Client &operator=(const Sv2Client &) = delete;
    Sv2Client(Sv2Client &&) = delete;
    Sv2Client &operator=(Sv2Client &&) = delete;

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

    /// Forget the previous session's protocol state; mutex_ held
    void resetSessionLocked() override;

    /// Per-protocol connect state and transport security; mutex_ held
    void prepareConnectLocked(PoolTransportConfig *transport_cfg) override;

    // ===== Outbound messages =====

    /// @brief Send SetupConnection and move to SUBSCRIBING
    esp_err_t sendSetupConnection();

    /**
     * @brief Send OpenExtendedMiningChannel or OpenStandardMiningChannel
     * @param extended true to request an extended channel
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendOpenChannel(bool extended);

    /**
     * @brief Send an encoded frame over the shared transport
     *
     * Encrypts the frame first when the session is protected by Noise. Callers
     * must already hold the transmit mutex, so frames reach the wire in the same
     * order their AEAD nonces were consumed.
     *
     * @param frame Frame bytes
     * @param len Frame length
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t sendFrame(const uint8_t *frame, size_t len);

    /**
     * @brief Start the Noise handshake by sending act 1
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t startNoiseHandshake();

    /**
     * @brief Feed received bytes into the Noise handshake
     *
     * @param data Received bytes
     * @param len Number of bytes available
     * @return Number of leading bytes consumed
     */
    size_t consumeNoiseHandshake(const uint8_t *data, size_t len);

    /**
     * @brief Decrypt and dispatch as many complete encrypted frames as possible
     *
     * @param data Received bytes
     * @param len Number of bytes available
     * @return Number of leading bytes consumed
     */
    size_t consumeEncryptedFrames(const uint8_t *data, size_t len);

    /**
     * @brief Dispatch as many complete plaintext frames as possible
     *
     * @param data Received bytes, mutable so framing needs no copy
     * @param len Number of bytes available
     * @return Number of leading bytes consumed
     */
    size_t consumePlainFrames(uint8_t *data, size_t len);

    // ===== Inbound messages =====

    /**
     * @brief Dispatch one decoded frame
     * @param header Frame header
     * @param payload Payload bytes
     * @param payload_len Payload length
     */
    void handleFrame(const Sv2::FrameHeader &header, const uint8_t *payload, size_t payload_len);

    void handleSetupConnectionSuccess(const uint8_t *payload, size_t len);
    void handleSetupConnectionError(const uint8_t *payload, size_t len);
    void handleOpenChannelSuccess(const uint8_t *payload, size_t len, bool extended);
    void handleOpenChannelError(const uint8_t *payload, size_t len);
    void handleSetExtranoncePrefix(const uint8_t *payload, size_t len);
    void handleNewMiningJob(const uint8_t *payload, size_t len);
    void handleNewExtendedMiningJob(const uint8_t *payload, size_t len);
    void handleSetNewPrevHash(const uint8_t *payload, size_t len);
    void handleSetTarget(const uint8_t *payload, size_t len);
    void handleSubmitSharesSuccess(const uint8_t *payload, size_t len);
    void handleSubmitSharesError(const uint8_t *payload, size_t len);
    void handleReconnect(const uint8_t *payload, size_t len);

    // ===== Job handling =====

    /**
     * @brief Find a cached job by identifier
     * @param job_id Job identifier to look for
     * @return Pointer into the cache, or nullptr when absent
     */
    Sv2Job *findJobLocked(uint32_t job_id);

    /**
     * @brief Get a cache slot for a new job, evicting the oldest if needed
     * @return Slot to overwrite
     */
    Sv2Job *acquireJobSlotLocked();

    /**
     * @brief Turn a cached job into MiningWork and hand it to the coordinator
     *
     * Looks the job up under the lock rather than taking it by value: an
     * Sv2Job is over a kilobyte, too large to copy onto a task stack.
     *
     * @param job_id Identifier of the cached job to activate
     * @param clean_jobs true when previous work must be discarded
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t activateJob(uint32_t job_id, bool clean_jobs);

    /**
     * @brief Build MiningWork for a job using the current session state
     *
     * Caller must hold mutex_.
     *
     * @param job Job to build from
     * @param extranonce Rolled extranonce bytes (extended channels only)
     * @param out_work Output MiningWork structure
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t buildWorkLocked(const Sv2Job &job, const uint8_t *extranonce,
                              PMAsic::MiningWork *out_work) const;

    /**
     * @brief Advance the rolled extranonce counter
     *
     * Caller must hold mutex_.
     *
     * @param out_snapshot Receives the value to use before the increment
     */
    void nextExtranonceLocked(uint8_t *out_snapshot);

    /**
     * @brief The largest target the device accepts, big-endian; mutex_ held
     *
     * From the configured suggested difficulty (difficulty 1 without one), or all
     * ones after the pool refused that with max-target-out-of-range.
     */
    void deviceMaxTargetLocked(uint8_t out_be[Sv2::kU256Bytes]) const;

    /// Whether a channel id names this session's channel (or its group); mutex_ held
    bool isOurChannelLocked(uint32_t channel_id) const;

    /// CloseChannel / ChannelEndpointChanged / UpdateChannel.Error
    void handleCloseChannel(const uint8_t *payload, size_t len);
    void handleChannelEndpointChanged(const uint8_t *payload, size_t len);
    void handleUpdateChannelError(const uint8_t *payload, size_t len);

    // ===== Member Variables =====

    /// Channel state
    bool have_channel_;            ///< Channel is open
    bool channel_extended_;        ///< Channel is an extended channel
    bool standard_fallback_tried_; ///< Standard retry already attempted
    bool server_requires_extended_; ///< Server refuses standard channels
    bool server_fixed_version_;     ///< Server set REQUIRES_FIXED_VERSION: no version rolling
    bool open_unbounded_target_;    ///< Retrying after max-target-out-of-range: accept any target
    uint32_t channel_id_;                                      ///< Assigned channel identifier
    uint32_t group_channel_id_;                                ///< Group the channel belongs to
    uint32_t open_request_id_;                                 ///< Outstanding open request
    uint8_t extranonce_prefix_[Sv2::kMaxExtranoncePrefix];     ///< Pool-assigned prefix
    uint8_t extranonce_prefix_len_;                            ///< Valid prefix bytes
    uint16_t extranonce_size_;                                 ///< Locally rollable bytes
    uint8_t extranonce_counter_[Sv2::kMaxExtranonceSize];      ///< Rolling extranonce

    /// Target and difficulty
    uint8_t target_[Sv2::kU256Bytes]; ///< Share target, big-endian
    double difficulty_;               ///< Scalar difficulty derived from target_
    uint32_t version_mask_;           ///< Version-rolling mask in force

    /// Previous block state
    bool have_prevhash_;                            ///< SetNewPrevHash received
    uint8_t prev_hash_[Sv2::kU256Bytes];            ///< Previous block hash, header order
    uint32_t prevhash_nbits_;                       ///< Network target in compact form
    uint32_t prevhash_min_ntime_;                   ///< Smallest usable nTime

    /// Job cache
    Sv2Job jobs_[kSv2JobCacheSize]; ///< Active and future jobs
    size_t job_slot_cursor_;        ///< Round-robin eviction cursor
    bool has_active_job_;           ///< active_job_ holds a usable job
    Sv2Job active_job_;             ///< Job currently being mined

    /// Share submission
    uint32_t sequence_number_; ///< Next SubmitShares sequence number

    /// Frame reassembly
    size_t skip_remaining_; ///< Bytes of an oversized frame still to discard

    /// Noise encryption
    Sv2::NoiseHandshake noise_; ///< Handshake and session cipher states
    bool noise_enabled_;        ///< URL asked for an encrypted session
    bool noise_ready_;          ///< Handshake finished; frames are encrypted
    /* Decrypting the header consumes an AEAD nonce, which cannot be undone, so a
     * frame split across reads keeps its decrypted header here until the payload
     * arrives. */
    bool have_pending_header_;       ///< pending_header_ is awaiting its payload
    Sv2::FrameHeader pending_header_; ///< Header of the frame being reassembled

    /// Hashrate reporting
    float nominal_hashrate_;          ///< Latest measured (or default) hashrate
    float declared_hashrate_;         ///< Value last sent in UpdateChannel
    uint64_t last_hashrate_update_ms_; ///< Timestamp of the last UpdateChannel
};

} // namespace PMPool
