// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_client.cpp
 * @brief Stratum V2 mining client implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/sv2/sv2_client.h"
#include "core/generated/board_config.h"
#include "core/generated/component_manifest.h"
#include "core/input_validation.h"
#include "helpers/memory/heap_caps_helper.h"
#include "pool/stratum_work.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <ctime>

#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char *TAG = "Sv2Client";

/// Largest frame this client will buffer; anything bigger is skipped, not buffered
static constexpr size_t kSv2MaxFrameBytes = GeneratedConfig::Pool::kSv2MaxFrameBytes;

/* Ciphertext staging (under the transport's transmit staging lock) and receive
 * plaintext (on the receive task). Both live in PSRAM because neither is touched
 * from an ISR. */
EXT_RAM_BSS_ATTR static uint8_t s_sv2_tx_cipher[PMPool::kTxStagingBufferSize + 64U] = {};
EXT_RAM_BSS_ATTR static uint8_t s_sv2_rx_plain[kSv2MaxFrameBytes] = {};

namespace PMPool
{

namespace
{

/// Convert a Stratum V2 little-endian U256 into the big-endian form MiningWork uses.
void u256ToBigEndian(const uint8_t in[Sv2::kU256Bytes], uint8_t out[Sv2::kU256Bytes])
{
    for (size_t i = 0U; i < Sv2::kU256Bytes; i++)
    {
        out[i] = in[Sv2::kU256Bytes - 1U - i];
    }
}

/// Convert a big-endian target into the little-endian U256 the wire expects.
void bigEndianToU256(const uint8_t in[Sv2::kU256Bytes], uint8_t out[Sv2::kU256Bytes])
{
    u256ToBigEndian(in, out);
}

} // namespace

// ============================================================================
// Construction / Destruction
// ============================================================================

Sv2Client::Sv2Client()
    : PoolClientBase(TAG), have_channel_(false), channel_extended_(false),
      standard_fallback_tried_(false), server_requires_extended_(false),
      server_fixed_version_(false), open_unbounded_target_(false), channel_id_(0U),
      group_channel_id_(0U), open_request_id_(0U),
      extranonce_prefix_{}, extranonce_prefix_len_(0U), extranonce_size_(0U),
      extranonce_counter_{}, target_{}, difficulty_(1.0), version_mask_(0U),
      have_prevhash_(false), prev_hash_{}, prevhash_nbits_(0U), prevhash_min_ntime_(0U), jobs_{},
      job_slot_cursor_(0U), has_active_job_(false), active_job_{}, sequence_number_(0U),
      skip_remaining_(0U), noise_(), noise_enabled_(false),
      noise_ready_(false), have_pending_header_(false), pending_header_{},
      nominal_hashrate_(kSv2DefaultNominalHashrate), declared_hashrate_(0.0F),
      last_hashrate_update_ms_(0U)
{
    std::memset(target_, 0xFF, sizeof(target_));
}

Sv2Client::~Sv2Client()
{
    // Here, not in the base: disconnect() can reach resetSessionLocked().
    (void)disconnect();
}

// ============================================================================
// Connection Management
// ============================================================================

PoolProtocol Sv2Client::protocol() const
{
    return PoolProtocol::STRATUM_V2;
}

void Sv2Client::prepareConnectLocked(PoolTransportConfig *transport_cfg)
{
    standard_fallback_tried_ = false;
    open_unbounded_target_ = false;
    noise_enabled_ = config_.use_noise;
    // Stratum V2 confidentiality is Noise, not TLS: the transport stays plain.
    transport_cfg->use_tls = false;
    transport_cfg->skip_cert_verify = false;
}

void Sv2Client::resetSessionLocked()
{
    have_channel_ = false;
    channel_extended_ = false;
    channel_id_ = 0U;
    server_requires_extended_ = false;
    server_fixed_version_ = false;
    group_channel_id_ = 0U;
    open_request_id_ = 0U;
    extranonce_prefix_len_ = 0U;
    extranonce_size_ = 0U;
    std::memset(extranonce_prefix_, 0, sizeof(extranonce_prefix_));
    std::memset(extranonce_counter_, 0, sizeof(extranonce_counter_));

    have_prevhash_ = false;
    std::memset(prev_hash_, 0, sizeof(prev_hash_));
    prevhash_nbits_ = 0U;
    prevhash_min_ntime_ = 0U;

    std::memset(jobs_, 0, sizeof(jobs_));
    job_slot_cursor_ = 0U;
    has_active_job_ = false;
    std::memset(&active_job_, 0, sizeof(active_job_));

    sequence_number_ = 0U;
    skip_remaining_ = 0U;
    noise_.reset();
    noise_ready_ = false;
    have_pending_header_ = false;
    pending_header_ = Sv2::FrameHeader{};
    version_mask_ = 0U;
    last_hashrate_update_ms_ = 0U;
    declared_hashrate_ = 0.0F;
}

// ============================================================================
// Transport sink (IPoolProtocolSink)
// ============================================================================

esp_err_t Sv2Client::onLinkUp()
{
    bool encrypted = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        resetSessionLocked();
        setStateLocked(PoolState::CONNECTED);
        connect_time_ms_ = esp_timer_get_time() / 1000;
        encrypted = noise_enabled_;
        xSemaphoreGive(mutex_);
    }

    if (encrypted)
    {
        // SetupConnection has to wait until the session is encrypted.
        return startNoiseHandshake();
    }

    return sendSetupConnection();
}

esp_err_t Sv2Client::startNoiseHandshake()
{
    uint8_t authority[Sv2::kAuthorityKeyBytes] = {};

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    const esp_err_t decode_err = Sv2::decodeAuthorityKey(config_.authority_key, authority);
    if (decode_err != ESP_OK)
    {
        recordFailureLocked(
            makePoolFailure(PoolFailure::PROTOCOL, "pool authority key missing or invalid"));
        setStateLocked(PoolState::ERROR);
        xSemaphoreGive(mutex_);
        ESP_LOGE(TAG,
                 "Pool authority key is missing or malformed; a stratum2+noise:// URL must carry "
                 "it as a trailing path segment");
        return decode_err;
    }

    noise_.setAuthorityKey(authority);
    xSemaphoreGive(mutex_);

    PoolTransport &transport = PoolTransport::instance();
    void *const staging = transport.acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t *const frame = static_cast<uint8_t *>(staging);

    size_t act1_len = 0U;
    esp_err_t err = noise_.writeAct1(frame, kTxStagingBufferSize, &act1_len);
    if (err == ESP_OK)
    {
        // Act 1 is plaintext by definition, so it bypasses sendFrame().
        const PoolIoVec vec = {frame, act1_len};
        err = transport.sendv(&vec, 1U);
    }
    transport.releaseTxStaging();

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send Noise act 1: %s", esp_err_to_name(err));
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
        return err;
    }

    ESP_LOGI(TAG, "Noise handshake started (act 1, %u bytes)",
             static_cast<unsigned int>(act1_len));

    return ESP_OK;
}

size_t Sv2Client::maxFrameBytes() const
{
    return kSv2MaxFrameBytes;
}

void Sv2Client::onFramingOverflow()
{
    // The frame loop below already skips anything too large to buffer, so this
    // only fires if the transport buffer filled with a frame we said we could
    // hold. Drop the partial frame and resynchronize on the next header.
    ESP_LOGW(TAG, "Frame reassembly overflow; dropping partial frame");
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        skip_remaining_ = 0U;
        xSemaphoreGive(mutex_);
    }
}

size_t Sv2Client::onBytesReceived(uint8_t *data, size_t len)
{
    if (data == nullptr || len == 0U)
    {
        return 0U;
    }

    if (noise_enabled_ && !noise_ready_)
    {
        return consumeNoiseHandshake(data, len);
    }

    if (noise_ready_)
    {
        return consumeEncryptedFrames(data, len);
    }

    return consumePlainFrames(data, len);
}

size_t Sv2Client::consumeNoiseHandshake(const uint8_t *data, size_t len)
{
    if (len < Sv2::kNoiseAct2Bytes)
    {
        // Act 2 is a fixed 234 bytes; wait for all of it.
        return 0U;
    }

    /* The certificate carries a validity window. Only enforce it once the clock
     * has actually been set, which SNTP may not have done this early in a boot;
     * readAct2() treats 0 as "time unknown". */
    const std::time_t now = std::time(nullptr);
    const uint32_t now_unix = (now > 1600000000) ? static_cast<uint32_t>(now) : 0U;

    const esp_err_t err = noise_.readAct2(data, Sv2::kNoiseAct2Bytes, now_unix);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Noise handshake failed: %s", esp_err_to_name(err));
        PoolFailureInfo failure = makePoolFailure(PoolFailure::PROTOCOL, nullptr);
        (void)std::snprintf(failure.detail, sizeof(failure.detail),
                            "encryption handshake failed (%s)", esp_err_to_name(err));
        endSession(failure);
        return len;
    }

    noise_ready_ = true;

    if (sendSetupConnection() != ESP_OK)
    {
        endSession(makePoolFailure(PoolFailure::PROTOCOL, "setup could not be sent"));
    }

    return Sv2::kNoiseAct2Bytes;
}

size_t Sv2Client::consumeEncryptedFrames(const uint8_t *data, size_t len)
{
    size_t consumed = 0U;

    while (true)
    {
        const size_t available = len - consumed;

        if (!have_pending_header_)
        {
            if (available < Sv2::kNoiseEncryptedHeaderBytes)
            {
                break;
            }

            uint8_t header_bytes[Sv2::kFrameHeaderBytes] = {};
            size_t header_len = 0U;
            const esp_err_t err = noise_.recvCipher().decrypt(
                nullptr, 0U, &data[consumed], Sv2::kNoiseEncryptedHeaderBytes, header_bytes,
                sizeof(header_bytes), &header_len);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to decrypt frame header: %s", esp_err_to_name(err));
                endSession(makePoolFailure(PoolFailure::PROTOCOL, "frame could not be decrypted"));
                return len;
            }

            if (!Sv2::decodeFrameHeader(header_bytes, header_len, &pending_header_))
            {
                endSession(makePoolFailure(PoolFailure::PROTOCOL, "malformed frame header"));
                return len;
            }

            /* Decrypting consumed an AEAD nonce that cannot be replayed, so the
             * header is retained across calls until its payload arrives. */
            have_pending_header_ = true;
            consumed += Sv2::kNoiseEncryptedHeaderBytes;
            continue;
        }

        const size_t cipher_payload_len = pending_header_.msg_length + Sv2::kNoiseMacBytes;

        /* An encrypted frame cannot be skipped the way a plaintext one can: the
         * receive nonce only advances on a successful decrypt, so discarding
         * bytes would desynchronize the session for good. */
        if (cipher_payload_len > sizeof(s_sv2_rx_plain))
        {
            ESP_LOGE(TAG, "Encrypted %s frame of %lu bytes exceeds the receive buffer",
                     Sv2::messageTypeName(pending_header_.msg_type),
                     static_cast<unsigned long>(pending_header_.msg_length));
            endSession(makePoolFailure(PoolFailure::PROTOCOL, "encrypted frame too large"));
            return len;
        }

        if (available < cipher_payload_len)
        {
            // Wait for the rest of the payload; the header stays pending.
            break;
        }

        size_t payload_len = 0U;
        const esp_err_t err =
            noise_.recvCipher().decrypt(nullptr, 0U, &data[consumed], cipher_payload_len,
                                        s_sv2_rx_plain, sizeof(s_sv2_rx_plain), &payload_len);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to decrypt frame payload: %s", esp_err_to_name(err));
            endSession(makePoolFailure(PoolFailure::PROTOCOL, "frame could not be decrypted"));
            return len;
        }

        const Sv2::FrameHeader header = pending_header_;
        have_pending_header_ = false;
        consumed += cipher_payload_len;

        handleFrame(header, s_sv2_rx_plain, payload_len);
    }

    return consumed;
}

size_t Sv2Client::consumePlainFrames(uint8_t *data, size_t len)
{
    size_t consumed = 0U;

    while (true)
    {
        const size_t available = len - consumed;

        // Discarding the tail of a frame that was too large to buffer. Skipping
        // keeps the session alive; resetting the framing would desynchronize it.
        if (skip_remaining_ > 0U)
        {
            const size_t drop = (available < skip_remaining_) ? available : skip_remaining_;
            skip_remaining_ -= drop;
            consumed += drop;
            if (skip_remaining_ > 0U)
            {
                break;
            }
            continue;
        }

        if (available < Sv2::kFrameHeaderBytes)
        {
            break;
        }

        Sv2::FrameHeader header = {};
        if (!Sv2::decodeFrameHeader(&data[consumed], available, &header))
        {
            break;
        }

        const size_t frame_len = Sv2::kFrameHeaderBytes + header.msg_length;

        if (frame_len > kSv2MaxFrameBytes)
        {
            ESP_LOGW(TAG, "Skipping oversized %s frame (%lu bytes)",
                     Sv2::messageTypeName(header.msg_type),
                     static_cast<unsigned long>(frame_len));
            skip_remaining_ = header.msg_length;
            consumed += Sv2::kFrameHeaderBytes;
            continue;
        }

        if (available < frame_len)
        {
            // Wait for the rest of the frame.
            break;
        }

        handleFrame(header, &data[consumed + Sv2::kFrameHeaderBytes], header.msg_length);
        consumed += frame_len;
    }

    return consumed;
}

// ============================================================================
// Outbound messages
// ============================================================================

esp_err_t Sv2Client::sendFrame(const uint8_t *frame, size_t len)
{
    if (frame == nullptr || len < Sv2::kFrameHeaderBytes)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (!noise_ready_)
    {
        const PoolIoVec vec = {frame, len};
        const esp_err_t err = PoolTransport::instance().sendv(&vec, 1U);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Send failed: %s", esp_err_to_name(err));
        }
        return err;
    }

    /* The specification encrypts the 6-byte header as its own AEAD message and
     * the payload as a second one, both with zero-length associated data. */
    const size_t payload_len = len - Sv2::kFrameHeaderBytes;
    if ((Sv2::kNoiseEncryptedHeaderBytes + payload_len + Sv2::kNoiseMacBytes) >
        sizeof(s_sv2_tx_cipher))
    {
        return ESP_ERR_NO_MEM;
    }

    size_t header_len = 0U;
    esp_err_t err = noise_.sendCipher().encrypt(nullptr, 0U, frame, Sv2::kFrameHeaderBytes,
                                                s_sv2_tx_cipher, sizeof(s_sv2_tx_cipher),
                                                &header_len);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to encrypt frame header: %s", esp_err_to_name(err));
        return err;
    }

    size_t body_len = 0U;
    err = noise_.sendCipher().encrypt(nullptr, 0U, frame + Sv2::kFrameHeaderBytes, payload_len,
                                      s_sv2_tx_cipher + header_len,
                                      sizeof(s_sv2_tx_cipher) - header_len, &body_len);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to encrypt frame payload: %s", esp_err_to_name(err));
        return err;
    }

    const PoolIoVec vec = {s_sv2_tx_cipher, header_len + body_len};
    err = PoolTransport::instance().sendv(&vec, 1U);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Send failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t Sv2Client::sendSetupConnection()
{
    if (!PoolTransport::instance().txStagingReady())
    {
        return ESP_ERR_NO_MEM;
    }

    Sv2::SetupConnection msg = {};
    msg.protocol = Sv2::kProtocolMining;
    msg.min_version = Sv2::kProtocolVersion;
    msg.max_version = Sv2::kProtocolVersion;
    /* REQUIRES_VERSION_ROLLING, so the server MUST NOT send jobs that forbid
     * rolling the BIP320 version bits. Without it a pool is entitled to clear
     * version_rolling_allowed on every job, and some do: with flags=0 they
     * answer SetupConnection.Success with REQUIRES_FIXED_VERSION and every
     * NewExtendedMiningJob carries version_rolling_allowed=false, so the ASIC
     * searches the nonce range alone. Setting this bit flips both.
     * Stratum V1 already negotiates the same 0x1fffe000 mask via
     * mining.configure, so this only brings V2 in line. The device still
     * handles a job with the flag clear; this stops a server choosing that
     * needlessly. */
    msg.flags = Sv2::kSetupFlagRequiresVersionRolling;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        std::snprintf(msg.endpoint_host, sizeof(msg.endpoint_host), "%s", config_.hostname);
        msg.endpoint_port = config_.port;
        std::snprintf(msg.device_id, sizeof(msg.device_id), "%s", config_.worker);
        setStateLocked(PoolState::SUBSCRIBING);
        xSemaphoreGive(mutex_);
    }

    std::snprintf(msg.vendor, sizeof(msg.vendor), "PowerMining.io");
    const BoardConfig::BoardInfo *board = BoardConfig::getBoardInfo();
    std::snprintf(msg.hardware_version, sizeof(msg.hardware_version), "%s",
                  (board != nullptr && board->ota_id != nullptr) ? board->ota_id : "pm-miner");
    std::snprintf(msg.firmware, sizeof(msg.firmware), "pm-miner");

    void *const staging = PoolTransport::instance().acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t *const frame = static_cast<uint8_t *>(staging);

    size_t frame_len = 0U;
    esp_err_t err = Sv2::encodeSetupConnection(msg, frame, kTxStagingBufferSize, &frame_len);
    if (err == ESP_OK)
    {
        err = sendFrame(frame, frame_len);
    }
    PoolTransport::instance().releaseTxStaging();

    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Sent SetupConnection (mining v%u)",
                 static_cast<unsigned int>(Sv2::kProtocolVersion));
    }
    else
    {
        ESP_LOGE(TAG, "Failed to send SetupConnection: %s", esp_err_to_name(err));
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
    }

    return err;
}

void Sv2Client::deviceMaxTargetLocked(uint8_t out_be[Sv2::kU256Bytes]) const
{
    if (open_unbounded_target_)
    {
        std::memset(out_be, 0xFF, Sv2::kU256Bytes);
        return;
    }
    // The largest hash the device is willing to be given. Derived from the
    // configured suggested difficulty when there is one, so the pool does not
    // open the channel at a difficulty that floods the queue.
    const double suggest = (config_.suggest_difficulty > 0U)
                               ? static_cast<double>(config_.suggest_difficulty)
                               : 1.0;
    difficultyToTarget(suggest, out_be);
}

bool Sv2Client::isOurChannelLocked(uint32_t channel_id) const
{
    // Before the channel opens nothing can be ruled out; jobs may also name the group.
    return !have_channel_ || (channel_id == channel_id_) ||
           ((group_channel_id_ != 0U) && (channel_id == group_channel_id_));
}

esp_err_t Sv2Client::sendOpenChannel(bool extended)
{
    if (!PoolTransport::instance().txStagingReady())
    {
        return ESP_ERR_NO_MEM;
    }

    Sv2::OpenMiningChannel msg = {};

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        open_request_id_++;
        msg.request_id = open_request_id_;
        std::snprintf(msg.user_identity, sizeof(msg.user_identity), "%s", config_.worker);
        msg.nominal_hash_rate = nominal_hashrate_;

        uint8_t max_target_be[Sv2::kU256Bytes] = {};
        deviceMaxTargetLocked(max_target_be);
        bigEndianToU256(max_target_be, msg.max_target);

        msg.min_extranonce_size = 4U;
        setStateLocked(PoolState::AUTHORIZING);
        xSemaphoreGive(mutex_);
    }

    void *const staging = PoolTransport::instance().acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t *const frame = static_cast<uint8_t *>(staging);

    size_t frame_len = 0U;
    esp_err_t err =
        Sv2::encodeOpenMiningChannel(msg, extended, frame, kTxStagingBufferSize, &frame_len);
    if (err == ESP_OK)
    {
        err = sendFrame(frame, frame_len);
    }
    PoolTransport::instance().releaseTxStaging();

    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Sent Open%sMiningChannel (request_id=%lu)",
                 extended ? "Extended" : "Standard",
                 static_cast<unsigned long>(msg.request_id));
    }

    return err;
}

// ============================================================================
// Inbound dispatch
// ============================================================================

void Sv2Client::handleFrame(const Sv2::FrameHeader &header, const uint8_t *payload,
                            size_t payload_len)
{
    if (header.extensionId() != 0U)
    {
        // Core specification messages only; extensions are negotiated, and we
        // negotiate none.
        ESP_LOGD(TAG, "Ignoring extension %u message 0x%02x",
                 static_cast<unsigned int>(header.extensionId()),
                 static_cast<unsigned int>(header.msg_type));
        return;
    }

    switch (header.msg_type)
    {
    case Sv2::kMsgSetupConnectionSuccess:
        handleSetupConnectionSuccess(payload, payload_len);
        break;
    case Sv2::kMsgSetupConnectionError:
        handleSetupConnectionError(payload, payload_len);
        break;
    case Sv2::kMsgOpenExtendedMiningChannelSuccess:
        handleOpenChannelSuccess(payload, payload_len, true);
        break;
    case Sv2::kMsgOpenStandardMiningChannelSuccess:
        handleOpenChannelSuccess(payload, payload_len, false);
        break;
    case Sv2::kMsgOpenMiningChannelError:
        handleOpenChannelError(payload, payload_len);
        break;
    case Sv2::kMsgSetExtranoncePrefix:
        handleSetExtranoncePrefix(payload, payload_len);
        break;
    case Sv2::kMsgNewMiningJob:
        handleNewMiningJob(payload, payload_len);
        break;
    case Sv2::kMsgNewExtendedMiningJob:
        handleNewExtendedMiningJob(payload, payload_len);
        break;
    case Sv2::kMsgSetNewPrevHash:
        handleSetNewPrevHash(payload, payload_len);
        break;
    case Sv2::kMsgSetTarget:
        handleSetTarget(payload, payload_len);
        break;
    case Sv2::kMsgSubmitSharesSuccess:
        handleSubmitSharesSuccess(payload, payload_len);
        break;
    case Sv2::kMsgSubmitSharesError:
        handleSubmitSharesError(payload, payload_len);
        break;
    case Sv2::kMsgReconnect:
        handleReconnect(payload, payload_len);
        break;
    case Sv2::kMsgCloseChannel:
        handleCloseChannel(payload, payload_len);
        break;
    case Sv2::kMsgChannelEndpointChanged:
        handleChannelEndpointChanged(payload, payload_len);
        break;
    case Sv2::kMsgUpdateChannelError:
        handleUpdateChannelError(payload, payload_len);
        break;
    default:
        // The specification requires a logging no-op for unknown messages.
        ESP_LOGD(TAG, "Unhandled message %s (0x%02x)", Sv2::messageTypeName(header.msg_type),
                 static_cast<unsigned int>(header.msg_type));
        break;
    }
}

void Sv2Client::handleSetupConnectionSuccess(const uint8_t *payload, size_t len)
{
    Sv2::SetupConnectionSuccess msg = {};
    if (Sv2::decodeSetupConnectionSuccess(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SetupConnection.Success");
        return;
    }

    ESP_LOGI(TAG, "SetupConnection.Success (version=%u flags=0x%08lx)",
             static_cast<unsigned int>(msg.used_version),
             static_cast<unsigned long>(msg.flags));

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        setStateLocked(PoolState::SUBSCRIBED);
        // Remember whether a standard fallback is even allowed, so a later
        // channel error does not retry something the server already ruled out.
        server_requires_extended_ =
            (msg.flags & Sv2::kSetupSuccessFlagRequiresExtendedChannels) != 0U;
        // Every job must then be mined at its own version: no rolled bits at all.
        server_fixed_version_ = (msg.flags & Sv2::kSetupSuccessFlagRequiresFixedVersion) != 0U;
        xSemaphoreGive(mutex_);
    }
    if ((msg.flags & Sv2::kSetupSuccessFlagRequiresFixedVersion) != 0U)
    {
        ESP_LOGW(TAG, "Pool requires a fixed version: version rolling off for this session");
    }

    // Extended channels carry coinbase parts and grant local extranonce space,
    // so they are always preferred.
    (void)sendOpenChannel(true);
}

void Sv2Client::handleSetupConnectionError(const uint8_t *payload, size_t len)
{
    Sv2::SetupConnectionError msg = {};
    if (Sv2::decodeSetupConnectionError(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SetupConnection.Error");
        return;
    }

    ESP_LOGE(TAG, "SetupConnection.Error: %s (flags=0x%08lx)", msg.error_code,
             static_cast<unsigned long>(msg.flags));

    /* These say this pool cannot serve this client at all (wrong protocol, version
     * or flags): a configuration problem, which moves to the fallback at once rather
     * than retrying the same refusal. */
    const bool config_problem = (std::strcmp(msg.error_code, "unsupported-feature-flags") == 0) ||
                                (std::strcmp(msg.error_code, "unsupported-protocol") == 0) ||
                                (std::strcmp(msg.error_code, "protocol-version-mismatch") == 0);
    PoolFailureInfo failure = makePoolFailure(
        config_problem ? PoolFailure::CONFIG : PoolFailure::PROTOCOL, "setup refused: ");
    appendPoolDetail(failure.detail, sizeof(failure.detail), msg.error_code);
    endSession(failure);
}

void Sv2Client::handleOpenChannelSuccess(const uint8_t *payload, size_t len, bool extended)
{
    Sv2::OpenMiningChannelSuccess msg = {};
    if (Sv2::decodeOpenMiningChannelSuccess(payload, len, extended, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed Open%sMiningChannel.Success", extended ? "Extended" : "Standard");
        return;
    }

    double difficulty = 1.0;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        have_channel_ = true;
        channel_extended_ = extended;
        channel_id_ = msg.channel_id;
        group_channel_id_ = msg.group_channel_id;
        extranonce_prefix_len_ = msg.extranonce_prefix_len;
        std::memcpy(extranonce_prefix_, msg.extranonce_prefix, sizeof(extranonce_prefix_));
        extranonce_size_ = extended ? msg.extranonce_size : 0U;
        std::memset(extranonce_counter_, 0, sizeof(extranonce_counter_));

        u256ToBigEndian(msg.target, target_);
        difficulty_ = static_cast<double>(targetToDifficulty(target_));
        if (difficulty_ <= 0.0)
        {
            difficulty_ = 1.0;
        }
        difficulty = difficulty_;

        setStateLocked(PoolState::AUTHORIZED);
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG,
             "Channel %lu open (%s, extranonce prefix=%u bytes, rollable=%u bytes, diff=%.0f)",
             static_cast<unsigned long>(msg.channel_id), extended ? "extended" : "standard",
             static_cast<unsigned int>(msg.extranonce_prefix_len),
             static_cast<unsigned int>(extended ? msg.extranonce_size : 0U), difficulty);

    DifficultyCallback cb = nullptr;
    void *cb_ctx = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        cb = difficulty_callback_;
        cb_ctx = difficulty_callback_ctx_;
        xSemaphoreGive(mutex_);
    }
    if (cb != nullptr)
    {
        cb(difficulty, cb_ctx);
    }
}

void Sv2Client::handleOpenChannelError(const uint8_t *payload, size_t len)
{
    Sv2::OpenMiningChannelError msg = {};
    if (Sv2::decodeOpenMiningChannelError(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed OpenMiningChannel.Error");
        return;
    }

    ESP_LOGW(TAG, "OpenMiningChannel.Error (request %lu): %s",
             static_cast<unsigned long>(msg.request_id), msg.error_code);

    const bool unknown_user = (std::strcmp(msg.error_code, "unknown-user") == 0);
    const bool target_out_of_range = (std::strcmp(msg.error_code, "max-target-out-of-range") == 0);
    bool ours = false;
    bool retry_target = false;
    bool retry_standard = false;
    bool retry_extended = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        ours = (msg.request_id == open_request_id_);
        if (ours && target_out_of_range && !open_unbounded_target_)
        {
            // Our difficulty floor is outside what the pool offers: accept any target
            // once (the ASIC hit filter still keeps the share rate down).
            open_unbounded_target_ = true;
            retry_target = true;
            retry_extended = !standard_fallback_tried_;
        }
        else if (ours && !unknown_user && !standard_fallback_tried_ && !server_requires_extended_)
        {
            standard_fallback_tried_ = true;
            retry_standard = true;
        }
        else
        {
            // Login refused, or nothing left to try.
        }
        xSemaphoreGive(mutex_);
    }

    if (!ours)
    {
        ESP_LOGW(TAG, "OpenMiningChannel.Error for another request ignored");
    }
    else if (retry_target)
    {
        ESP_LOGI(TAG, "Retrying the channel without a difficulty floor");
        (void)sendOpenChannel(retry_extended);
    }
    else if (retry_standard)
    {
        ESP_LOGI(TAG, "Retrying with a standard mining channel");
        (void)sendOpenChannel(false);
    }
    else
    {
        // The channel carries the worker identity, so this is the V2 login refusal.
        endSession(makePoolFailure(PoolFailure::AUTH_REJECTED, msg.error_code));
    }
}

void Sv2Client::handleSetExtranoncePrefix(const uint8_t *payload, size_t len)
{
    Sv2::SetExtranoncePrefix msg = {};
    if (Sv2::decodeSetExtranoncePrefix(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SetExtranoncePrefix");
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        if (msg.channel_id == channel_id_)
        {
            extranonce_prefix_len_ = msg.extranonce_prefix_len;
            std::memcpy(extranonce_prefix_, msg.extranonce_prefix, sizeof(extranonce_prefix_));
            // The prefix moved, so the rolled part restarts from zero.
            std::memset(extranonce_counter_, 0, sizeof(extranonce_counter_));
            ESP_LOGI(TAG, "Extranonce prefix updated (%u bytes)",
                     static_cast<unsigned int>(msg.extranonce_prefix_len));
        }
        xSemaphoreGive(mutex_);
    }
}

void Sv2Client::handleSetTarget(const uint8_t *payload, size_t len)
{
    Sv2::SetTarget msg = {};
    if (Sv2::decodeSetTarget(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SetTarget");
        return;
    }

    double difficulty = 0.0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        if (msg.channel_id == channel_id_ || !have_channel_)
        {
            u256ToBigEndian(msg.maximum_target, target_);
            difficulty_ = static_cast<double>(targetToDifficulty(target_));
            if (difficulty_ <= 0.0)
            {
                difficulty_ = 1.0;
            }
            difficulty = difficulty_;
        }
        xSemaphoreGive(mutex_);
    }

    if (difficulty <= 0.0)
    {
        return;
    }

    ESP_LOGI(TAG, "SetTarget: difficulty now %.0f", difficulty);

    DifficultyCallback cb = nullptr;
    void *cb_ctx = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        cb = difficulty_callback_;
        cb_ctx = difficulty_callback_ctx_;
        xSemaphoreGive(mutex_);
    }
    if (cb != nullptr)
    {
        cb(difficulty, cb_ctx);
    }
}

void Sv2Client::handleReconnect(const uint8_t *payload, size_t len)
{
    Sv2::Reconnect msg = {};
    if (Sv2::decodeReconnect(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed Reconnect");
        return;
    }

    ESP_LOGI(TAG, "Pool requested reconnect to %s:%u",
             (msg.new_host[0] != '\0') ? msg.new_host : "(same host)",
             static_cast<unsigned int>(msg.new_port));

    /* The authority key already rejects a foreign pool's certificate; the domain
     * rule (the same one V1 applies to client.reconnect) is defence in depth. */
    bool allowed = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        allowed = PMCore::isRedirectAllowed(config_.hostname, msg.new_host);
        xSemaphoreGive(mutex_);
    }
    if (!allowed)
    {
        ESP_LOGW(TAG, "Reconnect to %s refused: outside the configured pool's domain",
                 msg.new_host);
        PoolFailureInfo refused = makePoolFailure(PoolFailure::PROTOCOL, "redirect to ");
        appendPoolDetail(refused.detail, sizeof(refused.detail), msg.new_host);
        appendPoolDetail(refused.detail, sizeof(refused.detail), " refused");
        endSession(refused);
        return;
    }

    PoolFailureInfo redirect_info = makePoolFailure(
        PoolFailure::REDIRECT, (msg.new_host[0] != '\0') ? msg.new_host : "same host");
    if (msg.new_port != 0U)
    {
        const size_t used = std::strlen(redirect_info.detail);
        (void)std::snprintf(&redirect_info.detail[used], sizeof(redirect_info.detail) - used,
                            ":%u", static_cast<unsigned int>(msg.new_port));
    }

    // Runs on the receive task, so drop the link rather than waiting for that
    // task to park; the supervisor collects the redirect and reconnects.
    PoolTransport &transport = PoolTransport::instance();
    transport.redirect((msg.new_host[0] != '\0') ? msg.new_host : nullptr, msg.new_port);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        recordFailureLocked(redirect_info);
        setStateLocked(PoolState::ERROR);
        xSemaphoreGive(mutex_);
    }

    transport.dropLink();
}

// ============================================================================
// Job handling
// ============================================================================

Sv2Job *Sv2Client::findJobLocked(uint32_t job_id)
{
    for (size_t i = 0U; i < kSv2JobCacheSize; i++)
    {
        if (jobs_[i].valid && jobs_[i].job_id == job_id)
        {
            return &jobs_[i];
        }
    }
    return nullptr;
}

Sv2Job *Sv2Client::acquireJobSlotLocked()
{
    for (size_t i = 0U; i < kSv2JobCacheSize; i++)
    {
        if (!jobs_[i].valid)
        {
            return &jobs_[i];
        }
    }

    Sv2Job *slot = &jobs_[job_slot_cursor_];
    job_slot_cursor_ = (job_slot_cursor_ + 1U) % kSv2JobCacheSize;
    return slot;
}

void Sv2Client::handleNewExtendedMiningJob(const uint8_t *payload, size_t len)
{
    Sv2::NewExtendedMiningJob msg = {};
    if (Sv2::decodeNewExtendedMiningJob(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGW(TAG, "Rejecting NewExtendedMiningJob that does not fit the work pipeline");
        return;
    }

    bool activate = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }
    if (!isOurChannelLocked(msg.channel_id))
    {
        xSemaphoreGive(mutex_);
        ESP_LOGW(TAG, "NewExtendedMiningJob for channel %lu ignored",
                 static_cast<unsigned long>(msg.channel_id));
        return;
    }
    {
        Sv2Job *slot = acquireJobSlotLocked();
        std::memset(slot, 0, sizeof(*slot));
        slot->job_id = msg.job_id;
        slot->valid = true;
        slot->extended = true;
        slot->version_rolling_allowed = msg.version_rolling_allowed;
        slot->has_min_ntime = msg.has_min_ntime;
        slot->min_ntime = msg.min_ntime;
        slot->version = msg.version;
        std::memcpy(slot->coinbase_prefix, msg.coinbase_tx_prefix, msg.coinbase_tx_prefix_len);
        slot->coinbase_prefix_len = msg.coinbase_tx_prefix_len;
        std::memcpy(slot->coinbase_suffix, msg.coinbase_tx_suffix, msg.coinbase_tx_suffix_len);
        slot->coinbase_suffix_len = msg.coinbase_tx_suffix_len;
        for (uint8_t i = 0U; i < msg.merkle_path_count; i++)
        {
            std::memcpy(slot->merkle_path[i], msg.merkle_path[i], Sv2::kU256Bytes);
        }
        slot->merkle_path_count = msg.merkle_path_count;

        // A job with min_ntime set is live against the prevhash we already hold.
        activate = msg.has_min_ntime && have_prevhash_;
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "NewExtendedMiningJob %lu (%s, %u merkle, cb %u+%u)",
             static_cast<unsigned long>(msg.job_id), msg.has_min_ntime ? "active" : "future",
             static_cast<unsigned int>(msg.merkle_path_count),
             static_cast<unsigned int>(msg.coinbase_tx_prefix_len),
             static_cast<unsigned int>(msg.coinbase_tx_suffix_len));

    if (activate)
    {
        (void)activateJob(msg.job_id, false);
    }
}

void Sv2Client::handleNewMiningJob(const uint8_t *payload, size_t len)
{
    Sv2::NewMiningJob msg = {};
    if (Sv2::decodeNewMiningJob(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed NewMiningJob");
        return;
    }

    bool activate = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }
    if (!isOurChannelLocked(msg.channel_id))
    {
        xSemaphoreGive(mutex_);
        ESP_LOGW(TAG, "NewMiningJob for channel %lu ignored",
                 static_cast<unsigned long>(msg.channel_id));
        return;
    }
    {
        Sv2Job *slot = acquireJobSlotLocked();
        std::memset(slot, 0, sizeof(*slot));
        slot->job_id = msg.job_id;
        slot->valid = true;
        slot->extended = false;
        // Standard jobs carry no version-rolling permission field; the general
        // purpose BIP320 bits are rollable unless the server said otherwise.
        slot->version_rolling_allowed = true;
        slot->has_min_ntime = msg.has_min_ntime;
        slot->min_ntime = msg.min_ntime;
        slot->version = msg.version;
        std::memcpy(slot->merkle_root, msg.merkle_root, Sv2::kU256Bytes);

        activate = msg.has_min_ntime && have_prevhash_;
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "NewMiningJob %lu (%s)", static_cast<unsigned long>(msg.job_id),
             msg.has_min_ntime ? "active" : "future");

    if (activate)
    {
        (void)activateJob(msg.job_id, false);
    }
}

void Sv2Client::handleSetNewPrevHash(const uint8_t *payload, size_t len)
{
    Sv2::SetNewPrevHash msg = {};
    if (Sv2::decodeSetNewPrevHash(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SetNewPrevHash");
        return;
    }

    bool activate = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }
    if (!isOurChannelLocked(msg.channel_id))
    {
        xSemaphoreGive(mutex_);
        ESP_LOGW(TAG, "SetNewPrevHash for channel %lu ignored",
                 static_cast<unsigned long>(msg.channel_id));
        return;
    }
    {
        std::memcpy(prev_hash_, msg.prev_hash, Sv2::kU256Bytes);
        prevhash_nbits_ = msg.nbits;
        prevhash_min_ntime_ = msg.min_ntime;
        have_prevhash_ = true;

        activate = (findJobLocked(msg.job_id) != nullptr);
        // Every other job was built on the previous block: none of them may be mined.
        for (size_t i = 0U; i < kSv2JobCacheSize; i++)
        {
            if (jobs_[i].valid && (jobs_[i].job_id != msg.job_id))
            {
                jobs_[i].valid = false;
            }
        }
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "SetNewPrevHash for job %lu (nbits=%08lx ntime=%lu)",
             static_cast<unsigned long>(msg.job_id), static_cast<unsigned long>(msg.nbits),
             static_cast<unsigned long>(msg.min_ntime));

    if (activate)
    {
        // A new previous hash invalidates everything already queued.
        (void)activateJob(msg.job_id, true);
    }
    else
    {
        ESP_LOGW(TAG, "SetNewPrevHash names job %lu which was never announced",
                 static_cast<unsigned long>(msg.job_id));
    }
}

void Sv2Client::nextExtranonceLocked(uint8_t *out_snapshot)
{
    std::memcpy(out_snapshot, extranonce_counter_, Sv2::kMaxExtranonceSize);

    // Big-endian increment across exactly the rollable bytes.
    incrementBigEndianCounter(extranonce_counter_, extranonce_size_);
}

esp_err_t Sv2Client::buildWorkLocked(const Sv2Job &job, const uint8_t *extranonce,
                                     PMAsic::MiningWork *out_work) const
{
    if (out_work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!have_prevhash_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    const uint32_t ntime = job.has_min_ntime ? job.min_ntime : prevhash_min_ntime_;
    const uint32_t mask =
        (job.version_rolling_allowed && !server_fixed_version_) ? kBip320VersionRollingMask : 0U;

    char job_id_str[16] = {};
    (void)std::snprintf(job_id_str, sizeof(job_id_str), "%lu",
                        static_cast<unsigned long>(job.job_id));

    esp_err_t err;

    if (job.extended)
    {
        StratumJob sj = {};
        (void)std::snprintf(sj.job_id, sizeof(sj.job_id), "%s", job_id_str);

        // buildMiningWork() undoes Stratum V1's per-word byte swap on prevhash.
        // Ours is already in block-header order, so pre-apply the same involution
        // to cancel it out.
        std::memcpy(sj.prevhash, prev_hash_, 32U);
        swapStratumWordOrder(sj.prevhash, 32U);

        std::memcpy(sj.coinb1, job.coinbase_prefix, job.coinbase_prefix_len);
        sj.coinb1_len = job.coinbase_prefix_len;
        // The job outlives this call (mutex_ held), so the suffix is used in place.
        sj.coinb2 = job.coinbase_suffix;
        sj.coinb2_len = job.coinbase_suffix_len;
        for (uint8_t i = 0U; i < job.merkle_path_count; i++)
        {
            std::memcpy(sj.merkle_branches[i], job.merkle_path[i], 32U);
        }
        sj.merkle_branch_count = job.merkle_path_count;
        sj.version = job.version;
        sj.nbits = prevhash_nbits_;
        sj.ntime = ntime;
        sj.clean_jobs = false;

        char prefix_hex[(2U * Sv2::kMaxExtranoncePrefix) + 1U] = {};
        hexEncode(extranonce_prefix_, extranonce_prefix_len_, prefix_hex);

        err = buildMiningWork(sj, prefix_hex, extranonce, static_cast<int>(extranonce_size_),
                              difficulty_, out_work);
    }
    else
    {
        // Standard channel: the pool already folded the coinbase and merkle path
        // into a finished merkle root.
        err = buildMiningWorkFromHeaderFields(job.version, prev_hash_, job.merkle_root, ntime,
                                              prevhash_nbits_, difficulty_, job_id_str, out_work);
    }

    if (err != ESP_OK)
    {
        return err;
    }

    // Stratum V2 states the target exactly; keep it rather than the rounded value
    // derived from the scalar difficulty.
    std::memcpy(out_work->target, target_, sizeof(out_work->target));
    out_work->version_mask = mask;

    return ESP_OK;
}

esp_err_t Sv2Client::activateJob(uint32_t job_id, bool clean_jobs)
{
    PMAsic::MiningWork work = {};
    WorkCallback cb = nullptr;
    void *cb_ctx = nullptr;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    const Sv2Job *job = findJobLocked(job_id);
    if (job == nullptr)
    {
        xSemaphoreGive(mutex_);
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t extranonce[Sv2::kMaxExtranonceSize] = {};
    if (clean_jobs)
    {
        // A new previous hash restarts the local search space.
        std::memset(extranonce_counter_, 0, sizeof(extranonce_counter_));
    }
    nextExtranonceLocked(extranonce);

    version_mask_ = (job->version_rolling_allowed && !server_fixed_version_)
                        ? kBip320VersionRollingMask
                        : 0U;

    const esp_err_t err = buildWorkLocked(*job, extranonce, &work);
    if (err == ESP_OK)
    {
        active_job_ = *job;
        has_active_job_ = true;
        cb = work_callback_;
        cb_ctx = work_callback_ctx_;
    }

    xSemaphoreGive(mutex_);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to build work for job %lu: %s",
                 static_cast<unsigned long>(job_id), esp_err_to_name(err));
        return err;
    }

    if (cb != nullptr)
    {
        cb(work, clean_jobs, cb_ctx);
    }

    return ESP_OK;
}

// ============================================================================
// Mining
// ============================================================================

esp_err_t Sv2Client::generateNextWork(PMAsic::MiningWork *out_work)
{
    if (out_work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (!has_active_job_)
    {
        xSemaphoreGive(mutex_);
        return ESP_ERR_NOT_FOUND;
    }

    if (!channel_extended_ || extranonce_size_ == 0U)
    {
        // A standard channel owns no extranonce space, so there is nothing to
        // roll; the device keeps working the same job through nonce and version.
        xSemaphoreGive(mutex_);
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint8_t extranonce[Sv2::kMaxExtranonceSize] = {};
    nextExtranonceLocked(extranonce);
    const esp_err_t err = buildWorkLocked(active_job_, extranonce, out_work);

    xSemaphoreGive(mutex_);

    return err;
}

esp_err_t Sv2Client::submitShare(const PMAsic::MiningResult &result)
{
    if (!PoolTransport::instance().txStagingReady())
    {
        return ESP_ERR_NO_MEM;
    }

    Sv2::SubmitShares msg = {};
    bool extended = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::AUTHORIZED || !have_channel_)
    {
        ESP_LOGW(TAG, "Cannot submit share: channel not open (state=%d)",
                 static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    const uint32_t job_id = static_cast<uint32_t>(strtoul(result.job_id_str, nullptr, 10));

    // Recover the job's base version so the rolled bits land in the right place.
    uint32_t base_version = active_job_.version;
    if (!has_active_job_ || active_job_.job_id != job_id)
    {
        const Sv2Job *cached = findJobLocked(job_id);
        if (cached != nullptr)
        {
            base_version = cached->version;
        }
    }

    const uint32_t effective_version =
        applyRolledVersionBits(base_version, result.version_bits, result.version_mask);

    msg.channel_id = channel_id_;
    msg.sequence_number = sequence_number_;
    sequence_number_++;
    msg.job_id = job_id;
    msg.nonce = result.nonce;
    msg.ntime = result.ntime;
    msg.version = effective_version;

    extended = channel_extended_;
    if (extended)
    {
        uint8_t len = result.extranonce2_len;
        if (len > Sv2::kMaxExtranonceSize)
        {
            len = static_cast<uint8_t>(Sv2::kMaxExtranonceSize);
        }
        std::memcpy(msg.extranonce, result.extranonce2, len);
        msg.extranonce_len = len;
    }

    stats_.shares_submitted++;

    xSemaphoreGive(mutex_);

    void *const staging = PoolTransport::instance().acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t *const frame = static_cast<uint8_t *>(staging);

    size_t frame_len = 0U;
    esp_err_t err = Sv2::encodeSubmitShares(msg, extended, frame, kTxStagingBufferSize, &frame_len);
    if (err == ESP_OK)
    {
        err = sendFrame(frame, frame_len);
    }
    PoolTransport::instance().releaseTxStaging();

    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Submitted share: job=%lu seq=%lu nonce=%08lx ntime=%08lx version=%08lx",
                 static_cast<unsigned long>(msg.job_id),
                 static_cast<unsigned long>(msg.sequence_number),
                 static_cast<unsigned long>(msg.nonce), static_cast<unsigned long>(msg.ntime),
                 static_cast<unsigned long>(msg.version));
    }

    return err;
}

void Sv2Client::handleSubmitSharesSuccess(const uint8_t *payload, size_t len)
{
    Sv2::SubmitSharesSuccess msg = {};
    if (Sv2::decodeSubmitSharesSuccess(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SubmitShares.Success");
        return;
    }

    ShareResponseCallback cb = nullptr;
    void *cb_ctx = nullptr;
    uint32_t accepted = msg.new_submits_accepted_count;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        if (have_channel_ && (msg.channel_id != channel_id_))
        {
            // Another channel's shares: none of ours were counted here.
            accepted = 0U;
        }
        stats_.shares_accepted += accepted;
        cb = share_response_callback_;
        cb_ctx = share_response_callback_ctx_;
        xSemaphoreGive(mutex_);
    }
    if ((accepted == 0U) && (msg.new_submits_accepted_count > 0U))
    {
        ESP_LOGW(TAG, "SubmitShares.Success for channel %lu ignored",
                 static_cast<unsigned long>(msg.channel_id));
        return;
    }

    ESP_LOGI(TAG, "SubmitShares.Success: %lu accepted (last seq %lu)",
             static_cast<unsigned long>(accepted),
             static_cast<unsigned long>(msg.last_sequence_number));

    // Acknowledgements are batched; the coordinator counts one share at a time.
    if (cb != nullptr)
    {
        const ShareResponse response = {true, false, nullptr};
        for (uint32_t i = 0U; i < accepted; i++)
        {
            cb(response, cb_ctx);
        }
    }
}

void Sv2Client::handleSubmitSharesError(const uint8_t *payload, size_t len)
{
    Sv2::SubmitSharesError msg = {};
    if (Sv2::decodeSubmitSharesError(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed SubmitShares.Error");
        return;
    }

    ShareResponseCallback cb = nullptr;
    void *cb_ctx = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        stats_.shares_rejected++;
        cb = share_response_callback_;
        cb_ctx = share_response_callback_ctx_;
        xSemaphoreGive(mutex_);
    }

    ESP_LOGW(TAG, "SubmitShares.Error seq=%lu: %s",
             static_cast<unsigned long>(msg.sequence_number), msg.error_code);

    if (cb != nullptr)
    {
        // The specification's code for a share on a replaced job is "stale-share";
        // difficulty-too-low and the rest are plain rejects with the pool's code.
        const ShareResponse response = {false, std::strstr(msg.error_code, "stale") != nullptr,
                                        msg.error_code};
        cb(response, cb_ctx);
    }

    if (std::strcmp(msg.error_code, "invalid-channel-id") == 0)
    {
        // The pool no longer knows our channel: start a session with a new one.
        endSession(makePoolFailure(PoolFailure::PROTOCOL, "pool lost the channel"));
    }
}

void Sv2Client::handleCloseChannel(const uint8_t *payload, size_t len)
{
    Sv2::CloseChannel msg = {};
    if (Sv2::decodeCloseChannel(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed CloseChannel");
        return;
    }
    bool ours = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        ours = have_channel_ && isOurChannelLocked(msg.channel_id);
        xSemaphoreGive(mutex_);
    }
    if (!ours)
    {
        return;
    }
    ESP_LOGW(TAG, "Pool closed channel %lu: %s", static_cast<unsigned long>(msg.channel_id),
             msg.reason_code);
    // No more shares on a closed channel: reconnect for a new one.
    PoolFailureInfo failure = makePoolFailure(PoolFailure::PROTOCOL, "channel closed: ");
    appendPoolDetail(failure.detail, sizeof(failure.detail), msg.reason_code);
    endSession(failure);
}

void Sv2Client::handleChannelEndpointChanged(const uint8_t *payload, size_t len)
{
    Sv2::ChannelEndpointChanged msg = {};
    if (Sv2::decodeChannelEndpointChanged(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed ChannelEndpointChanged");
        return;
    }
    bool ours = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        ours = have_channel_ && isOurChannelLocked(msg.channel_id);
        xSemaphoreGive(mutex_);
    }
    if (ours)
    {
        ESP_LOGW(TAG, "Channel %lu endpoint changed: reopening",
                 static_cast<unsigned long>(msg.channel_id));
        endSession(makePoolFailure(PoolFailure::PROTOCOL, "channel endpoint changed"));
    }
}

void Sv2Client::handleUpdateChannelError(const uint8_t *payload, size_t len)
{
    Sv2::UpdateChannelError msg = {};
    if (Sv2::decodeUpdateChannelError(payload, len, &msg) != ESP_OK)
    {
        ESP_LOGE(TAG, "Malformed UpdateChannel.Error");
        return;
    }
    // Advisory: the channel keeps its current target.
    ESP_LOGW(TAG, "UpdateChannel.Error for channel %lu: %s",
             static_cast<unsigned long>(msg.channel_id), msg.error_code);
}

void Sv2Client::reportHashrate(uint64_t hashrate_hps)
{
    if (hashrate_hps == 0U)
    {
        return;
    }

    Sv2::UpdateChannel msg = {};
    const uint64_t now_ms = esp_timer_get_time() / 1000;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }

    nominal_hashrate_ = static_cast<float>(hashrate_hps);

    /* First report after the channel opens, then every kSv2HashrateUpdateIntervalMs,
     * or sooner (not before kSv2HashrateDriftMinIntervalMs) when the rate moved
     * more than kSv2HashrateDriftPercent from the one the pool has: its vardiff
     * works from this number. */
    const float declared = declared_hashrate_;
    const float drift = (nominal_hashrate_ > declared) ? (nominal_hashrate_ - declared)
                                                       : (declared - nominal_hashrate_);
    const bool drifted =
        (declared > 0.0F) &&
        ((drift * 100.0F) > (declared * static_cast<float>(kSv2HashrateDriftPercent)));
    const uint64_t since_ms = now_ms - last_hashrate_update_ms_;
    const bool due = have_channel_ && (state_ == PoolState::AUTHORIZED) &&
                     ((last_hashrate_update_ms_ == 0U) ||
                      (since_ms >= kSv2HashrateUpdateIntervalMs) ||
                      (drifted && (since_ms >= kSv2HashrateDriftMinIntervalMs)));
    if (!due)
    {
        xSemaphoreGive(mutex_);
        return;
    }

    last_hashrate_update_ms_ = now_ms;
    declared_hashrate_ = nominal_hashrate_;
    msg.channel_id = channel_id_;
    msg.nominal_hash_rate = nominal_hashrate_;
    // The device's limit, as when the channel opened; the pool picks the target below it.
    uint8_t max_target_be[Sv2::kU256Bytes] = {};
    deviceMaxTargetLocked(max_target_be);
    bigEndianToU256(max_target_be, msg.maximum_target);

    xSemaphoreGive(mutex_);

    void *const staging = PoolTransport::instance().acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return;
    }
    uint8_t *const frame = static_cast<uint8_t *>(staging);

    size_t frame_len = 0U;
    esp_err_t err = Sv2::encodeUpdateChannel(msg, frame, kTxStagingBufferSize, &frame_len);
    if (err == ESP_OK)
    {
        err = sendFrame(frame, frame_len);
    }
    PoolTransport::instance().releaseTxStaging();

    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "UpdateChannel: nominal hashrate now %.1f GH/s",
                 static_cast<double>(msg.nominal_hash_rate) / 1.0e9);
    }
}

// ============================================================================
// Status & Monitoring
// ============================================================================

esp_err_t Sv2Client::getJobSummary(PoolJobSummary *out) const
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out = PoolJobSummary{};

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t result = ESP_ERR_NOT_FOUND;
    if (has_active_job_)
    {
        // A standard channel gets a finished merkle root and no coinbase: nbits only.
        if (active_job_.extended)
        {
            (void)decodeCoinbase(active_job_.coinbase_prefix, active_job_.coinbase_prefix_len,
                                 active_job_.coinbase_suffix, active_job_.coinbase_suffix_len,
                                 static_cast<size_t>(extranonce_prefix_len_) +
                                     static_cast<size_t>(extranonce_size_),
                                 out);
        }
        out->nbits = have_prevhash_ ? prevhash_nbits_ : 0U;
        result = ESP_OK;
    }
    xSemaphoreGive(mutex_);
    return result;
}

esp_err_t Sv2Client::getTelemetry(PoolTelemetry *out) const
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = PoolTelemetry{};
    out->protocol = PoolProtocol::STRATUM_V2;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    out->state = state_;
    out->link_encrypted = config_.use_noise;
    out->cert_verify_skipped = false;

    out->has_version_mask = true;
    out->version_mask = version_mask_;

    out->has_extranonce = (extranonce_prefix_len_ > 0U);
    hexEncode(extranonce_prefix_, extranonce_prefix_len_, out->extranonce1);
    out->extranonce2_size = static_cast<int>(extranonce_size_);

    out->has_job = has_active_job_;
    if (has_active_job_)
    {
        (void)std::snprintf(out->job_id, sizeof(out->job_id), "%lu",
                            static_cast<unsigned long>(active_job_.job_id));
        out->job_ntime = active_job_.has_min_ntime ? active_job_.min_ntime : prevhash_min_ntime_;
    }

    out->has_channel = have_channel_;
    out->channel_id = channel_id_;

    xSemaphoreGive(mutex_);

    return ESP_OK;
}

} // namespace PMPool
