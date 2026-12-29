// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_client.cpp
 * @brief Stratum V1 Client implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "stratum_client.h"
#include "core/generated/component_manifest.h"
#include "core/input_validation.h"
#include "helpers/json/json_writer.h"
#include "helpers/memory/heap_caps_helper.h"
#include "pool/pool_transport.h"
#include "pool/stratum_work.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <atomic>

#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char *TAG = "StratumClient";

/// Stratum V1 reject codes (cgminer/ckpool convention; 29 is Foundry's)
static constexpr int kStratumErrorOther = 20;
/// A share on a job the pool has already replaced
static constexpr int kStratumErrorStaleJob = 21;
static constexpr int kStratumErrorDuplicate = 22;
static constexpr int kStratumErrorLowDifficulty = 23;
static constexpr int kStratumErrorUnauthorized = 24;
static constexpr int kStratumErrorNotSubscribed = 25;
static constexpr int kStratumErrorInvalidUsername = 29;
/// Fewest rollable version bits worth using (the min-bit-count sent in mining.configure)
static constexpr int kMinVersionRollingBits = 2;
/// Share interval a hashrate-based suggested difficulty aims at
static constexpr uint64_t kSuggestShareIntervalS = 30U;
/// Longest pool error text kept (JsonView refuses to truncate, so be generous)
static constexpr size_t kStratumErrorTextBytes = 128U;
/// Handshake request id meaning "no request outstanding"
static constexpr int kNoRequestId = -1;

static constexpr size_t kTxParamsBufferBytes = 512U;
static constexpr size_t kRxJsonTokenCount = 96U;
EXT_RAM_BSS_ATTR static PMHelpers::JsonToken s_rx_tokens[kRxJsonTokenCount] = {};

/// Longest JSON-RPC id echoed in a reply (a pool's request ids are short)
static constexpr size_t kMaxReplyIdLength = 48U;
/// "PM-Miner/" plus the firmware's git describe
static constexpr size_t kUserAgentLength = 48U;

/* The pool's last text message (client.show_message) and the host it came from;
 * telemetry shows it only while that host is the one configured. Under the
 * client mutex. */
struct PoolMessageRecord
{
    char text[PMPool::kMaxPoolMessageLength];
    char host[PMPool::kMaxHostnameLength];
    int64_t at_ms;
};
EXT_RAM_BSS_ATTR static PoolMessageRecord s_pool_message = {};

namespace PMPool
{

/**
 * @brief The version bits this session may roll
 *
 * Only the BIP320 bits the chips roll, and none at all when fewer than
 * kMinVersionRollingBits remain: a pool may grant more or fewer bits than asked.
 *
 * @param server_mask Mask from mining.configure or mining.set_version_mask
 * @return Session mask, 0 = version rolling off
 */
static uint32_t sessionVersionMask(uint32_t server_mask)
{
    const uint32_t mask = server_mask & kBip320VersionRollingMask;
    return (__builtin_popcount(mask) >= kMinVersionRollingBits) ? mask : 0U;
}

/**
 * @brief The user agent sent in mining.subscribe and client.get_version
 *
 * The image version is "<ota_id>@<git describe>"; the pool sees the describe part.
 */
static void formatUserAgent(char *out, size_t out_len)
{
    const esp_app_desc_t *const desc = esp_app_get_description();
    const char *version = (desc != nullptr) ? desc->version : "";
    const char *const at = std::strchr(version, '@');
    if (at != nullptr)
    {
        version = at + 1;
    }
    (void)std::snprintf(out, out_len, "PM-Miner/%s", (version[0] != '\0') ? version : "unknown");
}

static esp_err_t appendJsonRpcRequest(PMHelpers::JsonWriter &writer, int req_id,
                                      const char *method, const char *params_json)
{
    if (method == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = writer.appendRaw("{\"id\":");
    if (err == ESP_OK)
    {
        err = writer.appendSigned(req_id);
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(",\"method\":");
    }
    if (err == ESP_OK)
    {
        err = writer.appendString(method);
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(",\"params\":");
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw((params_json != nullptr) ? params_json : "[]");
    }
    if (err == ESP_OK)
    {
        err = writer.appendChar('}');
    }
    return err;
}

static bool copyJsonString(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *token,
                           char *out, size_t out_len, const char *field_name)
{
    if (!view.copyString(token, out, out_len))
    {
        ESP_LOGW(TAG, "JSON string field invalid or too long: %s", field_name);
        return false;
    }
    return true;
}

/**
 * @brief Pull the code and text out of a JSON-RPC error
 *
 * Stratum pools send [code, "message", traceback]. Some send an object with
 * code/message, a bare string or a bare number instead.
 *
 * @param view Parsed message
 * @param error The error token (not null, not JSON null)
 * @param out_code Error code, 0 when absent
 * @param out_text Error text, empty when absent
 * @param text_len Size of out_text
 */
static void parseStratumError(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *error,
                              int *out_code, char *out_text, size_t text_len)
{
    *out_code = 0;
    out_text[0] = '\0';

    const PMHelpers::JsonToken *code_item = nullptr;
    const PMHelpers::JsonToken *text_item = nullptr;
    if (view.isArray(error))
    {
        (void)view.arrayGet(error, 0U, &code_item);
        (void)view.arrayGet(error, 1U, &text_item);
    }
    else if (view.isObject(error))
    {
        (void)view.objectGet(error, "code", &code_item);
        (void)view.objectGet(error, "message", &text_item);
    }
    else
    {
        code_item = error;
        text_item = error;
    }

    if (code_item != nullptr)
    {
        (void)view.numberToInt(code_item, out_code);
    }
    if ((text_item != nullptr) && !view.copyString(text_item, out_text, text_len))
    {
        out_text[0] = '\0';
    }
}

/**
 * @brief Case-insensitive substring test (ASCII)
 *
 * @param haystack Text to search
 * @param needle Lower-case text to find
 * @return true when needle occurs in haystack
 */
static bool containsNoCase(const char *haystack, const char *needle)
{
    const size_t needle_len = std::strlen(needle);
    for (const char *start = haystack; *start != '\0'; start++)
    {
        size_t i = 0U;
        while ((i < needle_len) && (start[i] != '\0'))
        {
            char c = start[i];
            if ((c >= 'A') && (c <= 'Z'))
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
            if (c != needle[i])
            {
                break;
            }
            i++;
        }
        if (i == needle_len)
        {
            return true;
        }
    }
    return false;
}

static bool tokenHexToUint32(const PMHelpers::JsonView &view,
                             const PMHelpers::JsonToken *token, uint32_t *out_value)
{
    char text[16] = {};
    if (out_value == nullptr || !view.copyString(token, text, sizeof(text)))
    {
        return false;
    }
    *out_value = static_cast<uint32_t>(strtoul(text, nullptr, 16));
    return true;
}

struct NotifyJsonScratch
{
    char job_id[kMaxJobIdLength];
    char prevhash[65];
    char version[16];
    char nbits[16];
    char ntime[16];
    char branch[65];
};

EXT_RAM_BSS_ATTR static NotifyJsonScratch s_notify_scratch = {};

/* coinb2 of the current job and of the one being parsed. A notify decodes into
 * the slot the current job does not use and publishes it under the client mutex;
 * work is built from the current job under that mutex, so neither side ever sees
 * a slot change underneath it. PSRAM: up to 2 x 32 KB (OCEAN's TIDES payouts). */
EXT_RAM_BSS_ATTR static uint8_t s_coinb2_store[2][PMPool::kMaxCoinbase2Size] = {};

// ============================================================================
// Construction / Destruction
// ============================================================================

StratumClient::StratumClient()
    : PoolClientBase(TAG), next_request_id_(1), difficulty_(1), pending_difficulty_(1),
      has_pending_difficulty_(false), difficulty_received_(false), version_mask_(0), extranonce2_size_(0),
      extranonce2_counter_{}, subscribe_request_id_(kNoRequestId),
      authorize_request_id_(kNoRequestId), configure_request_id_(kNoRequestId),
      suggest_difficulty_request_id_(kNoRequestId),
      extranonce_subscribe_request_id_(kNoRequestId), pending_submit_ids_{},
      pending_submit_next_(0U), discarding_line_(false), current_job_{}, coinb2_slot_(0U),
      has_job_(false), extranonce_changed_(false), reported_hashrate_hps_(0U)
{
    memset(extranonce1_, 0, sizeof(extranonce1_));
    for (size_t i = 0U; i < kMaxPendingSubmits; i++)
    {
        pending_submit_ids_[i] = kNoRequestId;
    }
}

StratumClient::~StratumClient()
{
    // Here, not in the base: disconnect() can reach resetSessionLocked().
    disconnect();
}

// ============================================================================
// Connection Management
// ============================================================================

PoolProtocol StratumClient::protocol() const
{
    return PoolProtocol::STRATUM_V1;
}

void StratumClient::prepareConnectLocked(PoolTransportConfig *transport_cfg)
{
    transport_cfg->use_tls = config_.use_tls;
    transport_cfg->skip_cert_verify = config_.skip_cert_verify;
}

void StratumClient::reportShareResponse(const ShareResponse &response)
{
    ShareResponseCallback cb = nullptr;
    void *cb_ctx = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        cb = share_response_callback_;
        cb_ctx = share_response_callback_ctx_;
        xSemaphoreGive(mutex_);
    }
    if (cb != nullptr)
    {
        cb(response, cb_ctx);
    }
}

// ============================================================================
// Transport sink (IPoolProtocolSink)
// ============================================================================

void StratumClient::resetSessionLocked()
{
    has_job_ = false;
    current_job_ = {};
    memset(extranonce1_, 0, sizeof(extranonce1_));
    extranonce2_size_ = 0;
    memset(extranonce2_counter_, 0, sizeof(extranonce2_counter_));
    version_mask_ = 0U;
    // Stratum's session default until the pool sends mining.set_difficulty.
    difficulty_ = 1.0;
    pending_difficulty_ = 1.0;
    has_pending_difficulty_ = false;
    difficulty_received_ = false;
    extranonce_changed_ = false;
}

esp_err_t StratumClient::onLinkUp()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        resetSessionLocked();
        setStateLocked(PoolState::CONNECTED);
        connect_time_ms_ = esp_timer_get_time() / 1000;
        // A previous session's ids must not match this session's replies.
        subscribe_request_id_ = kNoRequestId;
        authorize_request_id_ = kNoRequestId;
        configure_request_id_ = kNoRequestId;
        suggest_difficulty_request_id_ = kNoRequestId;
        extranonce_subscribe_request_id_ = kNoRequestId;
        for (size_t i = 0U; i < kMaxPendingSubmits; i++)
        {
            pending_submit_ids_[i] = kNoRequestId;
        }
        pending_submit_next_ = 0U;
        discarding_line_ = false;
        xSemaphoreGive(mutex_);
    }

    /* configure (BIP 310) and subscribe go out together: a pool that never
     * answers configure (older ckpool, some proxies) still subscribes, and its
     * late or missing reply only decides version rolling. authorize follows the
     * subscribe reply. */
    if (configure() != ESP_OK)
    {
        ESP_LOGW(TAG, "mining.configure not sent, subscribing without it");
    }
    esp_err_t err = subscribe();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send subscribe: %s", esp_err_to_name(err));
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
    }

    return err;
}

size_t StratumClient::onBytesReceived(uint8_t *data, size_t len)
{
    if (data == nullptr || len == 0U)
    {
        return 0U;
    }

    /* Stratum V1 frames on newlines. Terminate each line in place — the transport
     * hands us a mutable buffer precisely so this needs no copy — and report how
     * much was consumed so the transport can compact the remainder. */
    char *base = static_cast<char *>(static_cast<void *>(data));
    size_t consumed = 0U;
    size_t line_start = 0U;

    if (discarding_line_)
    {
        // The rest of an over-long line: drop it through its newline.
        const void *newline = std::memchr(base, '\n', len);
        if (newline == nullptr)
        {
            return len;
        }
        line_start = static_cast<size_t>(static_cast<const char *>(newline) - base) + 1U;
        consumed = line_start;
        discarding_line_ = false;
    }

    for (size_t i = line_start; i < len; i++)
    {
        if (base[i] != '\n')
        {
            continue;
        }

        base[i] = '\0';

        // Trim trailing \r if present
        size_t end = i;
        if (end > line_start && base[end - 1U] == '\r')
        {
            base[end - 1U] = '\0';
        }

        if (base[line_start] != '\0')
        {
            processMessage(&base[line_start]);
        }

        line_start = i + 1U;
        consumed = line_start;
    }

    return consumed;
}

size_t StratumClient::maxFrameBytes() const
{
    // A single JSON-RPC line may use the whole accumulation buffer.
    return kRecvBufferSize;
}

void StratumClient::onFramingOverflow()
{
    /* The transport has thrown the buffered start of the line away; its tail is
     * still on the way and must not be read as a line of its own. */
    ESP_LOGW(TAG, "Discarding over-long Stratum line (over %u bytes)",
             static_cast<unsigned int>(kRecvBufferSize));
    discarding_line_ = true;
}

// ============================================================================
// Stratum Protocol
// ============================================================================

esp_err_t StratumClient::configure()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::CONNECTED)
    {
        ESP_LOGW(TAG, "Cannot configure: not connected (state=%d)", static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    configure_request_id_ = next_request_id_;
    const uint32_t difficulty_floor = config_.suggest_difficulty;
    xSemaphoreGive(mutex_);

    /* subscribe-extranonce is the BIP 310 form of mining.extranonce.subscribe; pools
     * implement one or the other, so both are sent. minimum-difficulty goes with a
     * configured suggested difficulty, which is also the ASIC's hit floor: shares
     * below it never leave the device, so the pool should not ask for them. */
    char params_json[224] = {};
    if (difficulty_floor > 0U)
    {
        (void)snprintf(params_json, sizeof(params_json),
                       "[[\"version-rolling\",\"subscribe-extranonce\",\"minimum-difficulty\"],"
                       "{\"version-rolling.mask\":\"%08lx\",\"version-rolling.min-bit-count\":%d,"
                       "\"minimum-difficulty.value\":%lu}]",
                       static_cast<unsigned long>(kBip320VersionRollingMask), kMinVersionRollingBits,
                       static_cast<unsigned long>(difficulty_floor));
    }
    else
    {
        (void)snprintf(params_json, sizeof(params_json),
                       "[[\"version-rolling\",\"subscribe-extranonce\"],"
                       "{\"version-rolling.mask\":\"%08lx\",\"version-rolling.min-bit-count\":%d}]",
                       static_cast<unsigned long>(kBip320VersionRollingMask), kMinVersionRollingBits);
    }
    esp_err_t err = sendRequestRaw("mining.configure", params_json);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to send mining.configure");
    }
    else
    {
        ESP_LOGI(TAG, "Sent mining.configure (version-rolling, subscribe-extranonce%s)",
                 (difficulty_floor > 0U) ? ", minimum-difficulty" : "");
    }

    return err;
}

esp_err_t StratumClient::subscribe()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::CONNECTED)
    {
        ESP_LOGW(TAG, "Cannot subscribe: not connected (state=%d)", static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    setStateLocked(PoolState::SUBSCRIBING);

    subscribe_request_id_ = next_request_id_;
    xSemaphoreGive(mutex_);

    char user_agent[kUserAgentLength] = {};
    formatUserAgent(user_agent, sizeof(user_agent));
    char params_json[kUserAgentLength + 8U] = {};
    PMHelpers::JsonWriter params_writer(params_json, sizeof(params_json));
    esp_err_t err = params_writer.appendChar('[');
    if (err == ESP_OK)
    {
        err = params_writer.appendString(user_agent);
    }
    if (err == ESP_OK)
    {
        err = params_writer.appendChar(']');
    }
    if (err == ESP_OK)
    {
        err = sendRequestRaw("mining.subscribe", params_json);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send mining.subscribe");
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
    }

    return err;
}

esp_err_t StratumClient::authorize()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::SUBSCRIBED)
    {
        ESP_LOGW(TAG, "Cannot authorize: not subscribed (state=%d)", static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    setStateLocked(PoolState::AUTHORIZING);

    char params_json[kTxParamsBufferBytes] = {};
    PMHelpers::JsonWriter params_writer(params_json, sizeof(params_json));
    esp_err_t build_err = params_writer.appendChar('[');
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(config_.worker);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(',');
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(config_.password);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(']');
    }
    if (build_err != ESP_OK)
    {
        xSemaphoreGive(mutex_);
        ESP_LOGE(TAG, "Failed to serialize mining.authorize params");
        return build_err;
    }

    authorize_request_id_ = next_request_id_;
    xSemaphoreGive(mutex_);

    esp_err_t err = sendRequestRaw("mining.authorize", params_json);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send mining.authorize");
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::ERROR);
            xSemaphoreGive(mutex_);
        }
    }

    return err;
}

esp_err_t StratumClient::suggestDifficulty(uint32_t difficulty)
{
    if (difficulty == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::AUTHORIZED)
    {
        ESP_LOGW(TAG, "Cannot suggest difficulty: not authorized (state=%d)",
                 static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreGive(mutex_);

    int req_id = getNextRequestId();
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        suggest_difficulty_request_id_ = req_id;
        xSemaphoreGive(mutex_);
    }

    char params_json[32] = {};
    int written = snprintf(params_json, sizeof(params_json), "[%lu]",
                           static_cast<unsigned long>(difficulty));
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(params_json))
    {
        ESP_LOGE(TAG, "Failed to serialize mining.suggest_difficulty params");
        return ESP_FAIL;
    }

    esp_err_t err =
        sendRequestRawWithId(req_id, "mining.suggest_difficulty", params_json);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to send mining.suggest_difficulty (%lu): %s",
                 static_cast<unsigned long>(difficulty), esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "Sent mining.suggest_difficulty: %lu (id=%d)",
                 static_cast<unsigned long>(difficulty), req_id);
    }

    return err;
}

uint32_t StratumClient::suggestedDifficultyLocked() const
{
    if (config_.suggest_difficulty > 0U)
    {
        return config_.suggest_difficulty;
    }
    // diff = hashrate x interval / 2^32, rounded down to a power of two.
    const uint64_t target = (reported_hashrate_hps_ * kSuggestShareIntervalS) >> 32U;
    if (target == 0U)
    {
        return 0U;
    }
    uint64_t power = 1U;
    while (((power << 1U) <= target) && (power < 0x80000000ULL))
    {
        power <<= 1U;
    }
    return static_cast<uint32_t>(power);
}

void StratumClient::subscribeExtranonce()
{
    const int req_id = getNextRequestId();
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        extranonce_subscribe_request_id_ = req_id;
        xSemaphoreGive(mutex_);
    }
    if (sendRequestRawWithId(req_id, "mining.extranonce.subscribe", "[]") != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to send mining.extranonce.subscribe");
    }
}

esp_err_t StratumClient::submitShare(const PMAsic::MiningResult &result)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (state_ != PoolState::AUTHORIZED)
    {
        ESP_LOGW(TAG, "Cannot submit share: not authorized (state=%d)", static_cast<int>(state_));
        xSemaphoreGive(mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    if (extranonce_changed_)
    {
        // Built on the old extranonce1: the pool would rebuild a different coinbase.
        xSemaphoreGive(mutex_);
        ESP_LOGW(TAG, "Share on job %s dropped: extranonce changed, waiting for the next job",
                 result.job_id_str);
        return ESP_ERR_INVALID_STATE;
    }

    stats_.shares_submitted++;

    // Build mining.submit request
    // {"id": N, "method": "mining.submit",
    //  "params": ["worker", "job_id", "extranonce2", "ntime", "nonce"]}
    //
    // job_id: original string from mining.notify (NOT a numeric hash)
    // extranonce2: hex-encoded, zero-padded to pool-specified length
    // ntime: 8-char hex
    // nonce: 8-char hex

    // Format extranonce2 from result byte array
    char extranonce2_hex[66]; // Up to 32 bytes = 64 hex chars + null
    int en2_len = static_cast<int>(result.extranonce2_len);
    if (en2_len <= 0 || en2_len > 32)
    {
        en2_len = extranonce2_size_;
    }
    if (en2_len < 0)
        en2_len = 0;
    if (en2_len > 32)
        en2_len = 32;
    hexEncode(result.extranonce2, static_cast<size_t>(en2_len), extranonce2_hex);

    char ntime_hex[16];
    snprintf(ntime_hex, sizeof(ntime_hex), "%08lx", static_cast<unsigned long>(result.ntime));

    char nonce_hex[16];
    snprintf(nonce_hex, sizeof(nonce_hex), "%08lx", static_cast<unsigned long>(result.nonce));

    // The mask of the work the hit came from, not the session's current one: a
    // mining.set_version_mask after that work was built would move the rolled bits.
    const uint32_t vmask = result.version_mask;

    char params_json[kTxParamsBufferBytes] = {};
    PMHelpers::JsonWriter params_writer(params_json, sizeof(params_json));
    esp_err_t build_err = params_writer.appendChar('[');
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(config_.worker);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(',');
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(result.job_id_str);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(',');
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(extranonce2_hex);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(',');
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(ntime_hex);
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(',');
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendString(nonce_hex);
    }

    // BIP 310: include rolled version bits as 6th param when version rolling active.
    // The ASIC returns 16-bit version bits packed from the rollable range.
    // Shift them to align with the mask before submitting to pool.
    if (vmask != 0U)
    {
        const uint32_t rolled = rolledVersionBits(result.version_bits, vmask);
        char vbits_hex[16];
        snprintf(vbits_hex, sizeof(vbits_hex), "%08lx", static_cast<unsigned long>(rolled));
        if (build_err == ESP_OK)
        {
            build_err = params_writer.appendChar(',');
        }
        if (build_err == ESP_OK)
        {
            build_err = params_writer.appendString(vbits_hex);
        }
    }
    if (build_err == ESP_OK)
    {
        build_err = params_writer.appendChar(']');
    }
    if (build_err != ESP_OK)
    {
        xSemaphoreGive(mutex_);
        ESP_LOGE(TAG, "Failed to serialize mining.submit params");
        return build_err;
    }

    // Recorded before sending, so a fast reply already finds it.
    const int req_id = getNextRequestId();
    rememberSubmitLocked(req_id);
    xSemaphoreGive(mutex_);

    esp_err_t err = sendRequestRawWithId(req_id, "mining.submit", params_json);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send mining.submit");
    }
    else
    {
        ESP_LOGI(TAG, "Submitted share: job=%s nonce=%08lx ntime=%08lx en2=%s vbits=%u",
                 result.job_id_str, static_cast<unsigned long>(result.nonce),
                 static_cast<unsigned long>(result.ntime), extranonce2_hex,
                 static_cast<unsigned int>(result.version_bits));
    }

    return err;
}

void StratumClient::rememberSubmitLocked(int id)
{
    // Oldest first out: a reply that never came must not hold a slot for good.
    pending_submit_ids_[pending_submit_next_] = id;
    pending_submit_next_ = (pending_submit_next_ + 1U) % kMaxPendingSubmits;
}

bool StratumClient::takeSubmitId(int id)
{
    if (id == kNoRequestId)
    {
        return false;
    }
    bool found = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        for (size_t i = 0U; i < kMaxPendingSubmits; i++)
        {
            if (pending_submit_ids_[i] == id)
            {
                pending_submit_ids_[i] = kNoRequestId;
                found = true;
                break;
            }
        }
        xSemaphoreGive(mutex_);
    }
    return found;
}

// ============================================================================
// Work Generation
// ============================================================================

bool StratumClient::nextExtranonce2Locked(uint8_t out_snapshot[32], int *out_size)
{
    const int en2_size = extranonce2_size_;
    *out_size = en2_size;
    if (en2_size < 1 || en2_size > 32)
    {
        return false;
    }
    // Snapshot current counter value, then increment (big-endian)
    memcpy(out_snapshot, extranonce2_counter_, sizeof(extranonce2_counter_));
    incrementBigEndianCounter(extranonce2_counter_, static_cast<size_t>(en2_size));
    return true;
}

void StratumClient::logUnusableExtranonce2Size(const char *what, int en2_size)
{
    if (en2_size == 0)
    {
        ESP_LOGE(TAG, "%s: extranonce2_size must be >=1", what);
    }
    else
    {
        ESP_LOGE(TAG, "%s: invalid extranonce2_size %d", what, en2_size);
    }
}

esp_err_t StratumClient::generateNextWork(PMAsic::MiningWork *out_work)
{
    if (out_work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (!has_job_)
    {
        xSemaphoreGive(mutex_);
        return ESP_ERR_NOT_FOUND;
    }

    int en2_size = 0;
    uint8_t en2_snapshot[32];
    if (!nextExtranonce2Locked(en2_snapshot, &en2_size))
    {
        xSemaphoreGive(mutex_);
        logUnusableExtranonce2Size("generateNextWork", en2_size);
        return ESP_ERR_INVALID_STATE;
    }

    // Built under the mutex: the job's coinb2 slot must not be reused meanwhile.
    esp_err_t err = buildMiningWork(current_job_, extranonce1_, en2_snapshot, en2_size,
                                    difficulty_, out_work);
    if (err == ESP_OK)
    {
        out_work->version_mask = version_mask_;
    }
    xSemaphoreGive(mutex_);
    if (err != ESP_OK)
    {
        return err;
    }

    char en2_hex[66];
    hexEncode(en2_snapshot, static_cast<size_t>(en2_size), en2_hex);
    ESP_LOGD(TAG, "Generated work: en2=%s", en2_hex);
    return ESP_OK;
}

void StratumClient::reportHashrate(uint64_t hashrate_hps)
{
    // Stratum V1 has no way to declare a hashrate (the pool infers it from the share
    // rate); it only sizes the suggested difficulty when none is configured.
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        reported_hashrate_hps_ = hashrate_hps;
        xSemaphoreGive(mutex_);
    }
}

// ============================================================================
// Status & Monitoring
// ============================================================================

esp_err_t StratumClient::getJobSummary(PoolJobSummary *out) const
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
    if (has_job_)
    {
        // extranonce1 is hex; the miner's extranonce2 follows it in the scriptSig.
        const size_t extranonce_len =
            (std::strlen(extranonce1_) / 2U) +
            ((extranonce2_size_ > 0) ? static_cast<size_t>(extranonce2_size_) : 0U);
        (void)decodeCoinbase(current_job_.coinb1, current_job_.coinb1_len, current_job_.coinb2,
                             current_job_.coinb2_len, extranonce_len, out);
        out->nbits = current_job_.nbits;
        result = ESP_OK;
    }
    xSemaphoreGive(mutex_);
    return result;
}

esp_err_t StratumClient::getTelemetry(PoolTelemetry *out) const
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out = PoolTelemetry{};
    out->protocol = PoolProtocol::STRATUM_V1;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    out->state = state_;
    out->link_encrypted = config_.use_tls;
    out->cert_verify_skipped = config_.skip_cert_verify;

    out->has_version_mask = true;
    out->version_mask = version_mask_;

    out->has_extranonce = (extranonce1_[0] != '\0');
    std::snprintf(out->extranonce1, sizeof(out->extranonce1), "%s", extranonce1_);
    out->extranonce2_size = extranonce2_size_;

    out->has_job = has_job_;
    if (has_job_)
    {
        std::snprintf(out->job_id, sizeof(out->job_id), "%s", current_job_.job_id);
        out->job_ntime = current_job_.ntime;
    }

    // Stratum V1 has no channel concept.
    out->has_channel = false;
    out->channel_id = 0U;

    if ((s_pool_message.text[0] != '\0') &&
        (std::strcmp(s_pool_message.host, config_.hostname) == 0))
    {
        out->has_message = true;
        std::snprintf(out->message, sizeof(out->message), "%s", s_pool_message.text);
        const int64_t age_ms = (esp_timer_get_time() / 1000) - s_pool_message.at_ms;
        out->message_age_s = (age_ms > 0) ? static_cast<uint32_t>(age_ms / 1000) : 0U;
    }

    xSemaphoreGive(mutex_);

    return ESP_OK;
}

// ============================================================================
// Internal: Transmit
// ============================================================================

esp_err_t StratumClient::sendMessage(const char *json_str)
{
    if (json_str == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    /* Body and delimiter go out as one transport operation so a concurrent sender
     * cannot interleave a write between them. */
    static const char kNewline = '\n';
    const PoolIoVec vecs[2] = {
        {json_str, strlen(json_str)},
        {&kNewline, 1U},
    };

    const esp_err_t err = PoolTransport::instance().sendv(vecs, 2U);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Send failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGD(TAG, "Sent: %s", json_str);

    return ESP_OK;
}


esp_err_t StratumClient::sendRequestRaw(const char *method, const char *params_json)
{
    const int req_id = getNextRequestId();
    return sendRequestRawWithId(req_id, method, params_json);
}

esp_err_t StratumClient::sendRequestRawWithId(int req_id, const char *method,
                                              const char *params_json)
{
    if (method == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    PoolTransport &transport = PoolTransport::instance();
    if (!transport.txStagingReady())
    {
        return ESP_ERR_NO_MEM;
    }

    void *const staging = transport.acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return ESP_ERR_TIMEOUT;
    }
    char *const request = static_cast<char *>(staging);

    PMHelpers::JsonWriter writer(request, kTxStagingBufferSize);
    esp_err_t err = appendJsonRpcRequest(writer, req_id, method, params_json);
    if (err != ESP_OK)
    {
        transport.releaseTxStaging();
        ESP_LOGE(TAG, "Failed to serialize Stratum request %s", method);
        return err;
    }

    ESP_LOGD(TAG, "Sending: %s (id=%d)", method, req_id);

    err = sendMessage(request);
    transport.releaseTxStaging();

    return err;
}

int StratumClient::getNextRequestId()
{
    // next_request_id_ is std::atomic<int> — safe to call outside mutex
    return next_request_id_.fetch_add(1, std::memory_order_relaxed);
}

// ============================================================================
// Internal: Message Handling
// ============================================================================

void StratumClient::processMessage(const char *json_str)
{
    if (json_str == nullptr || json_str[0] == '\0')
    {
        return;
    }

    ESP_LOGD(TAG, "Received: %s", json_str);

    PMHelpers::JsonView view(json_str, s_rx_tokens, kRxJsonTokenCount);
    if (!view.parse() || !view.isObject(view.root()))
    {
        ESP_LOGW(TAG, "Failed to parse JSON message");
        return;
    }

    const PMHelpers::JsonToken *method = nullptr;
    const PMHelpers::JsonToken *result = nullptr;
    const PMHelpers::JsonToken *id_item = nullptr;
    const PMHelpers::JsonToken *params = nullptr;
    const PMHelpers::JsonToken *error = nullptr;
    (void)view.objectGet(view.root(), "method", &method);
    (void)view.objectGet(view.root(), "result", &result);
    (void)view.objectGet(view.root(), "id", &id_item);
    (void)view.objectGet(view.root(), "params", &params);
    (void)view.objectGet(view.root(), "error", &error);

    if (view.isString(method))
    {
        char method_str[40] = {};
        if (!view.copyString(method, method_str, sizeof(method_str)))
        {
            ESP_LOGW(TAG, "Invalid method string");
            return;
        }

        if (strcmp(method_str, "mining.notify") == 0)
        {
            handleMiningNotify(view, params);
        }
        else if (strcmp(method_str, "mining.set_difficulty") == 0)
        {
            handleSetDifficulty(view, params);
        }
        else if (strcmp(method_str, "mining.set_extranonce") == 0)
        {
            handleSetExtranonce(view, params);
        }
        else if (strcmp(method_str, "mining.set_version_mask") == 0)
        {
            handleSetVersionMask(view, params);
        }
        else if (strcmp(method_str, "client.reconnect") == 0)
        {
            handleClientReconnect(view, params);
        }
        else if (strcmp(method_str, "client.get_version") == 0)
        {
            char user_agent[kUserAgentLength] = {};
            formatUserAgent(user_agent, sizeof(user_agent));
            char result_json[kUserAgentLength + 4U] = {};
            PMHelpers::JsonWriter writer(result_json, sizeof(result_json));
            if (writer.appendString(user_agent) == ESP_OK)
            {
                sendReply(view, id_item, result_json, "null");
            }
        }
        else if (strcmp(method_str, "client.show_message") == 0)
        {
            handleShowMessage(view, params);
            sendReply(view, id_item, "true", "null");
        }
        else if (strcmp(method_str, "mining.ping") == 0)
        {
            sendReply(view, id_item, "\"pong\"", "null");
        }
        else if (strcmp(method_str, "mining.pong") == 0)
        {
            // Some dialects answer a ping with a method of their own; nothing to do.
        }
        else
        {
            // A request still gets an answer: several proxies probe for optional methods.
            ESP_LOGW(TAG, "Unknown method: %s", method_str);
            sendReply(view, id_item, "null", "[-32601,\"Method not found\",null]");
        }
    }
    else if (result != nullptr || error != nullptr)
    {
        int id = 0;
        if (id_item != nullptr)
        {
            (void)view.numberToInt(id_item, &id);
        }
        handleResponse(id, view, result, error);
    }
    else
    {
        ESP_LOGW(TAG, "Unrecognized message format");
    }
}

/**
 * @brief Check and decode mining.notify params into a job
 *
 * Logs and returns false for anything malformed; the job is then unusable.
 * The caller passes a zeroed job.
 */
/**
 * @brief Decode a hex string token straight from the received line
 *
 * @return Bytes decoded, or -1 when the token is not hex or does not fit
 */
static int decodeHexToken(const PMHelpers::JsonView &view, const PMHelpers::JsonToken *token,
                          uint8_t *out, size_t out_len, const char *field_name)
{
    const char *text = nullptr;
    size_t text_len = 0U;
    const int decoded = (view.isString(token) && view.rawSpan(token, &text, &text_len))
                            ? hexDecodeSpan(text, text_len, out, out_len)
                            : -1;
    if (decoded < 0)
    {
        ESP_LOGW(TAG, "mining.notify: invalid %s (%u hex chars, room for %u bytes)", field_name,
                 static_cast<unsigned int>(text_len), static_cast<unsigned int>(out_len));
    }
    return decoded;
}

static bool parseNotifyParams(const PMHelpers::JsonView &view,
                              const PMHelpers::JsonToken *params, StratumJob *out_job,
                              uint8_t *coinb2_store, bool *out_clean_jobs)
{
    if (!view.isArray(params))
    {
        ESP_LOGW(TAG, "mining.notify: invalid params");
        return false;
    }

    // mining.notify params:
    // [0] job_id (string)
    // [1] prevhash (string, 64 hex chars = 32 bytes)
    // [2] coinb1 (string, hex)
    // [3] coinb2 (string, hex)
    // [4] merkle_branch (array of hex strings, each 64 chars)
    // [5] version (string, 8 hex chars)
    // [6] nbits (string, 8 hex chars)
    // [7] ntime (string, 8 hex chars)
    // [8] clean_jobs (bool)

    const size_t array_size = view.arraySize(params);
    if (array_size < 9U)
    {
        ESP_LOGW(TAG, "mining.notify: insufficient params (got %zu, need 9)", array_size);
        return false;
    }

    const PMHelpers::JsonToken *job_id_item = nullptr;
    const PMHelpers::JsonToken *prevhash_item = nullptr;
    const PMHelpers::JsonToken *coinb1_item = nullptr;
    const PMHelpers::JsonToken *coinb2_item = nullptr;
    const PMHelpers::JsonToken *merkle_item = nullptr;
    const PMHelpers::JsonToken *version_item = nullptr;
    const PMHelpers::JsonToken *nbits_item = nullptr;
    const PMHelpers::JsonToken *ntime_item = nullptr;
    const PMHelpers::JsonToken *clean_item = nullptr;
    (void)view.arrayGet(params, 0U, &job_id_item);
    (void)view.arrayGet(params, 1U, &prevhash_item);
    (void)view.arrayGet(params, 2U, &coinb1_item);
    (void)view.arrayGet(params, 3U, &coinb2_item);
    (void)view.arrayGet(params, 4U, &merkle_item);
    (void)view.arrayGet(params, 5U, &version_item);
    (void)view.arrayGet(params, 6U, &nbits_item);
    (void)view.arrayGet(params, 7U, &ntime_item);
    (void)view.arrayGet(params, 8U, &clean_item);

    if (!view.isString(job_id_item) || !view.isString(prevhash_item) ||
        !view.isString(coinb1_item) || !view.isString(coinb2_item) ||
        !view.isArray(merkle_item) || !view.isString(version_item) ||
        !view.isString(nbits_item) || !view.isString(ntime_item))
    {
        ESP_LOGW(TAG, "mining.notify: invalid param types");
        return false;
    }

    if (!copyJsonString(view, job_id_item, s_notify_scratch.job_id,
                        sizeof(s_notify_scratch.job_id), "job_id") ||
        !copyJsonString(view, prevhash_item, s_notify_scratch.prevhash,
                        sizeof(s_notify_scratch.prevhash), "prevhash") ||
        !copyJsonString(view, version_item, s_notify_scratch.version,
                        sizeof(s_notify_scratch.version), "version") ||
        !copyJsonString(view, nbits_item, s_notify_scratch.nbits,
                        sizeof(s_notify_scratch.nbits), "nbits") ||
        !copyJsonString(view, ntime_item, s_notify_scratch.ntime,
                        sizeof(s_notify_scratch.ntime), "ntime"))
    {
        return false;
    }

    const size_t job_id_len = strnlen(s_notify_scratch.job_id, kMaxJobIdLength);
    if (job_id_len >= kMaxJobIdLength)
    {
        ESP_LOGW(TAG, "mining.notify: job_id too long (%zu >= %zu)", job_id_len, kMaxJobIdLength);
        return false;
    }

    bool clean_jobs = false;
    if (clean_item != nullptr)
    {
        (void)view.boolValue(clean_item, &clean_jobs);
    }
    *out_clean_jobs = clean_jobs;

    // INFO only for a new block; plain job rotations arrive every ~30 s.
    if (clean_jobs)
    {
        ESP_LOGI(TAG, "New job: id=%s clean=true", s_notify_scratch.job_id);
    }
    else
    {
        ESP_LOGD(TAG, "New job: id=%s clean=false", s_notify_scratch.job_id);
    }

    // Parse into StratumJob struct
    StratumJob &job = *out_job; // zeroed by the caller

    // Job ID
    strncpy(job.job_id, s_notify_scratch.job_id, sizeof(job.job_id) - 1);
    job.job_id[sizeof(job.job_id) - 1] = '\0';

    // Previous block hash (64 hex chars -> 32 bytes)
    if (hexDecode(s_notify_scratch.prevhash, job.prevhash, sizeof(job.prevhash)) != 32)
    {
        ESP_LOGW(TAG, "mining.notify: invalid prevhash length");
        return false;
    }

    // Coinbase parts, decoded in place from the line (coinb2 can be tens of KB)
    const int cb1_len = decodeHexToken(view, coinb1_item, job.coinb1, sizeof(job.coinb1), "coinb1");
    if (cb1_len < 0)
    {
        return false;
    }
    job.coinb1_len = static_cast<size_t>(cb1_len);

    const int cb2_len = decodeHexToken(view, coinb2_item, coinb2_store, kMaxCoinbase2Size, "coinb2");
    if (cb2_len < 0)
    {
        return false;
    }
    job.coinb2 = coinb2_store;
    job.coinb2_len = static_cast<size_t>(cb2_len);

    // Merkle branches
    const size_t branch_count = view.arraySize(merkle_item);
    if (branch_count > kMaxMerkleBranches)
    {
        ESP_LOGE(TAG, "mining.notify: too many merkle branches (%zu > %zu), rejecting job",
                 branch_count, kMaxMerkleBranches);
        return false;
    }
    job.merkle_branch_count = branch_count;
    for (size_t i = 0U; i < branch_count; ++i)
    {
        const PMHelpers::JsonToken *branch = nullptr;
        (void)view.arrayGet(merkle_item, i, &branch);
        if (!copyJsonString(view, branch, s_notify_scratch.branch,
                            sizeof(s_notify_scratch.branch), "merkle_branch") ||
            hexDecode(s_notify_scratch.branch, job.merkle_branches[i], 32) != 32)
        {
            ESP_LOGW(TAG, "mining.notify: invalid merkle branch[%zu]", i);
            return false;
        }
    }

    // Version (8 hex chars -> uint32)
    job.version = static_cast<uint32_t>(strtoul(s_notify_scratch.version, nullptr, 16));

    // nbits
    job.nbits = static_cast<uint32_t>(strtoul(s_notify_scratch.nbits, nullptr, 16));

    // ntime
    job.ntime = static_cast<uint32_t>(strtoul(s_notify_scratch.ntime, nullptr, 16));

    job.clean_jobs = clean_jobs;

    return true;
}

void StratumClient::handleMiningNotify(const PMHelpers::JsonView &view,
                                       const PMHelpers::JsonToken *params)
{
    // Only this (receive) task changes coinb2_slot_, so it is read here unlocked.
    const uint8_t parse_slot = static_cast<uint8_t>(1U - coinb2_slot_);
    StratumJob job = {};
    bool clean_jobs = false;
    if (!parseNotifyParams(view, params, &job, s_coinb2_store[parse_slot], &clean_jobs))
    {
        return;
    }

    // Store the job for generateNextWork and apply a queued difficulty
    bool difficulty_applied = false;
    double applied_difficulty = 0.0;
    DifficultyCallback diff_cb = nullptr;
    void *diff_cb_ctx = nullptr;
    bool authorized = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "mining.notify: mutex timeout");
        return;
    }
    current_job_ = job;
    coinb2_slot_ = parse_slot;
    has_job_ = true;
    if (has_pending_difficulty_)
    {
        difficulty_ = pending_difficulty_;
        has_pending_difficulty_ = false;
        applied_difficulty = difficulty_;
        diff_cb = difficulty_callback_;
        diff_cb_ctx = difficulty_callback_ctx_;
        difficulty_applied = true;
    }
    authorized = (state_ == PoolState::AUTHORIZED);
    // The first job after mining.set_extranonce replaces all work on the old one.
    const bool extranonce_changed = extranonce_changed_;
    extranonce_changed_ = false;
    xSemaphoreGive(mutex_);

    if (difficulty_applied && diff_cb != nullptr)
    {
        diff_cb(applied_difficulty, diff_cb_ctx);
    }

    if (authorized)
    {
        dispatchCurrentJob(clean_jobs || extranonce_changed);
    }
    else
    {
        ESP_LOGI(TAG, "Job %s held until the worker is authorized", job.job_id);
    }
}

void StratumClient::dispatchCurrentJob(bool clean_jobs)
{
    PMAsic::MiningWork work = {};
    const esp_err_t err = generateNextWork(&work);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to build mining work: %s", esp_err_to_name(err));
        return;
    }

    // Invoke work callback
    WorkCallback cb = nullptr;
    void *cb_ctx = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        cb = work_callback_;
        cb_ctx = work_callback_ctx_;
        xSemaphoreGive(mutex_);
    }

    if (cb != nullptr)
    {
        cb(work, clean_jobs, cb_ctx);
    }
}

void StratumClient::handleSetDifficulty(const PMHelpers::JsonView &view,
                                        const PMHelpers::JsonToken *params)
{
    if (!view.isArray(params))
    {
        ESP_LOGW(TAG, "mining.set_difficulty: invalid params");
        return;
    }

    const PMHelpers::JsonToken *diff_item = nullptr;
    double new_difficulty = 0.0;
    if (!view.arrayGet(params, 0U, &diff_item) || !view.numberToDouble(diff_item, &new_difficulty))
    {
        ESP_LOGW(TAG, "mining.set_difficulty: invalid difficulty value");
        return;
    }

    if (new_difficulty <= 0.0)
    {
        ESP_LOGW(TAG, "mining.set_difficulty: invalid value %.6f", new_difficulty);
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }
    // The session's first difficulty applies at once: the default of 1 is no pool's real
    // difficulty, and a job notified before it would otherwise be mined (and its shares
    // rejected as too low) until the next notify. Later changes wait for the next notify.
    const bool apply_now = !difficulty_received_;
    difficulty_received_ = true;
    DifficultyCallback diff_cb = nullptr;
    void *diff_cb_ctx = nullptr;
    if (apply_now)
    {
        difficulty_ = new_difficulty;
        has_pending_difficulty_ = false;
        diff_cb = difficulty_callback_;
        diff_cb_ctx = difficulty_callback_ctx_;
    }
    else
    {
        pending_difficulty_ = new_difficulty;
        has_pending_difficulty_ = true;
    }
    xSemaphoreGive(mutex_);

    if (apply_now)
    {
        ESP_LOGI(TAG, "Difficulty %.6f (first of the session, applied now)", new_difficulty);
        if (diff_cb != nullptr)
        {
            diff_cb(new_difficulty, diff_cb_ctx);
        }
    }
    else
    {
        ESP_LOGI(TAG, "Queued difficulty %.6f (will apply on next mining.notify)", new_difficulty);
    }
}

void StratumClient::handleSetExtranonce(const PMHelpers::JsonView &view,
                                        const PMHelpers::JsonToken *params)
{
    if (!view.isArray(params))
    {
        ESP_LOGW(TAG, "mining.set_extranonce: invalid params");
        return;
    }

    const PMHelpers::JsonToken *en1_item = nullptr;
    const PMHelpers::JsonToken *en2_size_item = nullptr;
    int en2_size = 0;
    char en1_value[kMaxExtranonce1Length] = {};
    if (!view.arrayGet(params, 0U, &en1_item) || !view.arrayGet(params, 1U, &en2_size_item) ||
        !view.copyString(en1_item, en1_value, sizeof(en1_value)) ||
        !view.numberToInt(en2_size_item, &en2_size))
    {
        ESP_LOGW(TAG, "mining.set_extranonce: invalid parameter types");
        return;
    }

    const size_t en1_len = strnlen(en1_value, sizeof(en1_value));
    if (en1_len == 0 || en1_len >= sizeof(extranonce1_))
    {
        ESP_LOGW(TAG, "mining.set_extranonce: extranonce1 length invalid (%zu)", en1_len);
        return;
    }
    if ((en1_len & 1U) != 0U)
    {
        ESP_LOGW(TAG, "mining.set_extranonce: extranonce1 must be even-length hex");
        return;
    }

    if (en2_size < 1 || en2_size > 32)
    {
        ESP_LOGW(TAG, "mining.set_extranonce: invalid extranonce2_size %d", en2_size);
        return;
    }

    /* Every job so far was built for the old extranonce1: stop building work from
     * it and drop its shares until the pool's next notify, which then starts clean
     * (V1 has no way to ask for that job). */
    uint32_t suggested_difficulty = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        std::strncpy(extranonce1_, en1_value, sizeof(extranonce1_) - 1);
        extranonce1_[sizeof(extranonce1_) - 1] = '\0';
        extranonce2_size_ = en2_size;
        std::memset(extranonce2_counter_, 0, sizeof(extranonce2_counter_));
        has_job_ = false;
        extranonce_changed_ = true;
        if (state_ == PoolState::AUTHORIZED)
        {
            suggested_difficulty = suggestedDifficultyLocked();
        }
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Updated extranonce from pool: en1=%s en2_size=%d", en1_value, en2_size);
    if (suggested_difficulty > 0U)
    {
        // A re-keyed session may start from the pool's default difficulty again.
        (void)suggestDifficulty(suggested_difficulty);
    }
}

void StratumClient::handleClientReconnect(const PMHelpers::JsonView &view,
                                          const PMHelpers::JsonToken *params)
{
    char requested_host[kMaxHostnameLength] = {};
    uint16_t requested_port = 0;
    bool host_set = false;
    bool port_set = false;
    uint32_t wait_seconds = 0;

    if (view.isArray(params))
    {
        const PMHelpers::JsonToken *host_item = nullptr;
        const PMHelpers::JsonToken *port_item = nullptr;
        const PMHelpers::JsonToken *wait_item = nullptr;
        (void)view.arrayGet(params, 0U, &host_item);
        (void)view.arrayGet(params, 1U, &port_item);
        (void)view.arrayGet(params, 2U, &wait_item);

        char host_value[kMaxHostnameLength] = {};
        if (view.copyString(host_item, host_value, sizeof(host_value)) && host_value[0] != '\0')
        {
            const size_t host_len = strnlen(host_value, sizeof(requested_host));
            if (host_len > 0 && host_len < sizeof(requested_host))
            {
                std::strncpy(requested_host, host_value, sizeof(requested_host) - 1);
                host_set = true;
            }
            else
            {
                ESP_LOGW(TAG, "client.reconnect: invalid host length");
                return;
            }
        }

        int port_val = 0;
        if (view.numberToInt(port_item, &port_val))
        {
            if (port_val > 0 && port_val <= 65535)
            {
                requested_port = static_cast<uint16_t>(port_val);
                port_set = true;
            }
            else
            {
                ESP_LOGW(TAG, "client.reconnect: invalid port %d", port_val);
                return;
            }
        }

        int wait_val = 0;
        if (view.numberToInt(wait_item, &wait_val) && wait_val > 0)
        {
            wait_seconds = static_cast<uint32_t>(wait_val);
        }
    }

    ESP_LOGI(TAG, "Pool requested reconnect to %s:%u (wait=%lu s)",
             host_set ? requested_host : "(same host)", static_cast<unsigned int>(requested_port),
             static_cast<unsigned long>(wait_seconds));

    /* Only within the configured pool, and only once logged in: a redirect is an
     * unauthenticated order to move the hashrate. A refused one is a plain
     * disconnect, and the next attempt goes to the configured URL. */
    bool authorized = false;
    bool allowed = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        authorized = (state_ == PoolState::AUTHORIZED);
        allowed = PMCore::isRedirectAllowed(config_.hostname, host_set ? requested_host : nullptr);
        xSemaphoreGive(mutex_);
    }
    if (!authorized || !allowed)
    {
        ESP_LOGW(TAG, "client.reconnect to %s refused (%s)",
                 host_set ? requested_host : "(same host)",
                 authorized ? "outside the configured pool's domain" : "before login");
        PoolFailureInfo refused = makePoolFailure(PoolFailure::PROTOCOL, "redirect to ");
        appendPoolDetail(refused.detail, sizeof(refused.detail),
                         host_set ? requested_host : "same host");
        appendPoolDetail(refused.detail, sizeof(refused.detail), " refused");
        endSession(refused);
        return;
    }

    /* Record the endpoint and the wait, then drop the link. This runs on the
     * receive task, so it must neither wait for that task to park nor sleep out
     * the pool's wait here: the supervisor collects the redirect and reconnects
     * after the wait. */
    PoolFailureInfo redirect_info =
        makePoolFailure(PoolFailure::REDIRECT, host_set ? requested_host : "same host");
    if (port_set)
    {
        const size_t used = std::strlen(redirect_info.detail);
        (void)std::snprintf(&redirect_info.detail[used], sizeof(redirect_info.detail) - used,
                            ":%u", static_cast<unsigned int>(requested_port));
    }
    redirect_info.retry_after_s = wait_seconds;

    PoolTransport &transport = PoolTransport::instance();
    transport.redirect(host_set ? requested_host : nullptr, port_set ? requested_port : 0U);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        recordFailureLocked(redirect_info);
        setStateLocked(PoolState::ERROR);
        xSemaphoreGive(mutex_);
    }

    transport.dropLink();
}


void StratumClient::sendReply(const PMHelpers::JsonView &view,
                              const PMHelpers::JsonToken *id_item, const char *result_json,
                              const char *error_json)
{
    if ((id_item == nullptr) || view.isNull(id_item))
    {
        return; // a notification
    }
    char id_text[kMaxReplyIdLength] = {};
    bool quoted = false;
    if (view.isString(id_item))
    {
        if (!view.copyString(id_item, id_text, sizeof(id_text)))
        {
            ESP_LOGW(TAG, "Request id too long to answer");
            return;
        }
        quoted = true;
    }
    else
    {
        const char *raw = nullptr;
        size_t raw_len = 0U;
        if (!view.rawSpan(id_item, &raw, &raw_len) || (raw_len == 0U) ||
            (raw_len >= sizeof(id_text)))
        {
            ESP_LOGW(TAG, "Request id unusable, not answered");
            return;
        }
        std::memcpy(id_text, raw, raw_len);
    }

    PoolTransport &transport = PoolTransport::instance();
    if (!transport.txStagingReady())
    {
        return;
    }
    void *const staging = transport.acquireTxStaging(1000U);
    if (staging == nullptr)
    {
        return;
    }
    PMHelpers::JsonWriter writer(static_cast<char *>(staging), kTxStagingBufferSize);
    esp_err_t err = writer.appendRaw("{\"id\":");
    if (err == ESP_OK)
    {
        err = quoted ? writer.appendString(id_text) : writer.appendRaw(id_text);
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(",\"result\":");
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(result_json);
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(",\"error\":");
    }
    if (err == ESP_OK)
    {
        err = writer.appendRaw(error_json);
    }
    if (err == ESP_OK)
    {
        err = writer.appendChar('}');
    }
    if (err == ESP_OK)
    {
        err = sendMessage(static_cast<const char *>(staging));
    }
    transport.releaseTxStaging();
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to answer the pool's request: %s", esp_err_to_name(err));
    }
}

void StratumClient::handleShowMessage(const PMHelpers::JsonView &view,
                                      const PMHelpers::JsonToken *params)
{
    const PMHelpers::JsonToken *text_item = nullptr;
    char text[2U * kMaxPoolMessageLength] = {};
    if (!view.arrayGet(params, 0U, &text_item) || !view.isString(text_item))
    {
        ESP_LOGW(TAG, "client.show_message: no text");
        return;
    }
    if (!view.copyString(text_item, text, sizeof(text)))
    {
        // Too long to decode here: keep the start of it as sent.
        const char *raw = nullptr;
        size_t raw_len = 0U;
        (void)view.rawSpan(text_item, &raw, &raw_len);
        const size_t keep = (raw_len < (sizeof(text) - 1U)) ? raw_len : (sizeof(text) - 1U);
        std::memcpy(text, raw, keep);
    }
    ESP_LOGW(TAG, "Pool message: %s", text);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        // Kept up to the record's size: a longer message is cut, not dropped.
        const size_t keep = strnlen(text, sizeof(s_pool_message.text) - 1U);
        std::memcpy(s_pool_message.text, text, keep);
        s_pool_message.text[keep] = '\0';
        (void)std::snprintf(s_pool_message.host, sizeof(s_pool_message.host), "%s",
                            config_.hostname);
        s_pool_message.at_ms = esp_timer_get_time() / 1000;
        xSemaphoreGive(mutex_);
    }
}

void StratumClient::handleSetVersionMask(const PMHelpers::JsonView &view,
                                         const PMHelpers::JsonToken *params)
{
    if (!view.isArray(params))
    {
        ESP_LOGW(TAG, "mining.set_version_mask: invalid params");
        return;
    }

    const PMHelpers::JsonToken *mask_item = nullptr;
    uint32_t mask = 0U;
    if (!view.arrayGet(params, 0U, &mask_item) || !tokenHexToUint32(view, mask_item, &mask))
    {
        ESP_LOGW(TAG, "mining.set_version_mask: invalid mask value");
        return;
    }

    const uint32_t session_mask = sessionVersionMask(mask);
    ESP_LOGI(TAG, "Version mask set: 0x%08lx (rolling 0x%08lx)", static_cast<unsigned long>(mask),
             static_cast<unsigned long>(session_mask));

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        version_mask_ = session_mask;
        xSemaphoreGive(mutex_);
    }
}

StratumClient::RequestIds StratumClient::snapshotRequestIds() const
{
    RequestIds ids = {kNoRequestId, kNoRequestId, kNoRequestId, kNoRequestId, kNoRequestId};
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        ids.subscribe = subscribe_request_id_;
        ids.authorize = authorize_request_id_;
        ids.configure = configure_request_id_;
        ids.suggest_difficulty = suggest_difficulty_request_id_;
        ids.extranonce_subscribe = extranonce_subscribe_request_id_;
        xSemaphoreGive(mutex_);
    }
    return ids;
}

void StratumClient::handleResponse(int id, const PMHelpers::JsonView &view,
                                   const PMHelpers::JsonToken *result,
                                   const PMHelpers::JsonToken *error)
{
    // The ids change only when this session sends a handshake request, which
    // happens after the branch below that sends it; one read serves the reply.
    const RequestIds ids = snapshotRequestIds();

    if (error != nullptr && !view.isNull(error))
    {
        handleErrorResponse(id, ids, view, error);
    }
    else if (id == ids.configure)
    {
        handleConfigureResult(view, result);
    }
    else if (id == ids.subscribe)
    {
        handleSubscribeResult(view, result);
    }
    else if (id == ids.authorize)
    {
        handleAuthorizeResult(view, result);
    }
    else if (id == ids.suggest_difficulty)
    {
        // Ignore explicit response to mining.suggest_difficulty.
        ESP_LOGI(TAG, "Pool acknowledged mining.suggest_difficulty (id=%d)", id);
    }
    else if (id == ids.extranonce_subscribe)
    {
        bool subscribed = false;
        (void)view.boolValue(result, &subscribed);
        ESP_LOGI(TAG, "mining.extranonce.subscribe: %s",
                 subscribed ? "pool will send mining.set_extranonce" : "not offered");
    }
    else if (takeSubmitId(id))
    {
        handleShareResult(id, view, result);
    }
    else
    {
        ESP_LOGW(TAG, "Reply to unknown request id=%d ignored", id);
    }
}

void StratumClient::handleErrorResponse(int id, const RequestIds &ids,
                                        const PMHelpers::JsonView &view,
                                        const PMHelpers::JsonToken *error)
{
    char error_text[kStratumErrorTextBytes] = {};
    int error_code = 0;
    parseStratumError(view, error, &error_code, error_text, sizeof(error_text));
    ESP_LOGW(TAG, "Error response for id=%d: %d %s", id, error_code, error_text);

    if (id == ids.configure)
    {
        // Version rolling is optional, and subscribe already went out with configure.
        ESP_LOGW(TAG, "mining.configure rejected, proceeding without version rolling");
    }
    else if (id == ids.subscribe)
    {
        PoolFailureInfo failure = makePoolFailure(PoolFailure::PROTOCOL, "subscribe refused: ");
        appendPoolDetail(failure.detail, sizeof(failure.detail),
                         (error_text[0] != '\0') ? error_text : "no reason given");
        endSession(failure);
    }
    else if (id == ids.authorize)
    {
        endSession(makePoolFailure(PoolFailure::AUTH_REJECTED,
                                   (error_text[0] != '\0') ? error_text : "login refused"));
    }
    else if ((id == ids.suggest_difficulty) || (id == ids.extranonce_subscribe))
    {
        // Advisory only: the pool keeps its own difficulty, or re-keys by reconnecting.
    }
    else if (takeSubmitId(id))
    {
        handleShareError(error_code, error_text);
    }
    else
    {
        ESP_LOGW(TAG, "Error reply to unknown request id=%d ignored", id);
    }
}

/**
 * @brief Reason shown for a reject the pool sent without text
 *
 * @param error_code Stratum error code
 * @return Fixed text for the codes in common use, nullptr for others
 */
static const char *defaultRejectReason(int error_code)
{
    switch (error_code)
    {
    case kStratumErrorOther:
        return "rejected";
    case kStratumErrorStaleJob:
        return "job not found (stale)";
    case kStratumErrorDuplicate:
        return "duplicate share";
    case kStratumErrorLowDifficulty:
        return "low difficulty share";
    case kStratumErrorUnauthorized:
        return "unauthorized worker";
    case kStratumErrorNotSubscribed:
        return "not subscribed";
    case kStratumErrorInvalidUsername:
        return "invalid username";
    default:
        return nullptr;
    }
}

void StratumClient::handleShareError(int error_code, const char *error_text)
{
    const char *const reason =
        (error_text[0] != '\0') ? error_text : defaultRejectReason(error_code);
    const bool stale =
        (error_code == kStratumErrorStaleJob) || containsNoCase(error_text, "stale");
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        stats_.shares_rejected++;
        xSemaphoreGive(mutex_);
    }
    const ShareResponse response = {false, stale, reason};
    reportShareResponse(response);

    /* Every other reject leaves the session alone. These say the login or the
     * subscription is gone (Luxor keeps sending work to a worker it calls
     * unauthorized), so hashing on would only collect more rejects. */
    if ((error_code == kStratumErrorUnauthorized) || (error_code == kStratumErrorInvalidUsername))
    {
        endSession(makePoolFailure(PoolFailure::AUTH_REJECTED, reason));
    }
    else if (error_code == kStratumErrorNotSubscribed)
    {
        endSession(makePoolFailure(PoolFailure::PROTOCOL, reason));
    }
}

void StratumClient::handleConfigureResult(const PMHelpers::JsonView &view,
                                          const PMHelpers::JsonToken *result)
{
    // mining.configure response:
    // result: {"version-rolling": true, "version-rolling.mask": "1fffe000"}
    if (view.isObject(result))
    {
        const PMHelpers::JsonToken *vr = nullptr;
        bool version_rolling = false;
        (void)view.objectGet(result, "version-rolling", &vr);
        if (view.boolValue(vr, &version_rolling) && version_rolling)
        {
            const PMHelpers::JsonToken *mask_item = nullptr;
            uint32_t mask = 0U;
            (void)view.objectGet(result, "version-rolling.mask", &mask_item);
            if (tokenHexToUint32(view, mask_item, &mask))
            {
                const uint32_t session_mask = sessionVersionMask(mask);
                if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
                {
                    version_mask_ = session_mask;
                    xSemaphoreGive(mutex_);
                }
                if (session_mask != 0U)
                {
                    logVersionRollingGrant(session_mask);
                }
                else
                {
                    ESP_LOGW(TAG, "Pool granted mask 0x%08lx: fewer than %d rollable bits, "
                                  "version rolling off",
                             static_cast<unsigned long>(mask), kMinVersionRollingBits);
                }
            }
        }
        else
        {
            ESP_LOGW(TAG, "Pool does not support version rolling - the ASIC keeps its "
                          "init-time mask and every job carries one version value");
        }
    }
    if (view.isObject(result))
    {
        const PMHelpers::JsonToken *se = nullptr;
        bool subscribe_extranonce = false;
        (void)view.objectGet(result, "subscribe-extranonce", &se);
        if (view.boolValue(se, &subscribe_extranonce) && subscribe_extranonce)
        {
            ESP_LOGI(TAG, "Pool accepted subscribe-extranonce");
        }
        const PMHelpers::JsonToken *md = nullptr;
        bool minimum_difficulty = false;
        (void)view.objectGet(result, "minimum-difficulty", &md);
        if (view.boolValue(md, &minimum_difficulty) && minimum_difficulty)
        {
            ESP_LOGI(TAG, "Pool accepted minimum-difficulty");
        }
    }
    // subscribe went out with configure; nothing more to send here.
}

void StratumClient::logVersionRollingGrant(uint32_t mask)
{
    // Bit count matters: an ASIC's per-job search space scales with the number
    // of version values it may walk, so a narrow grant shortens the interval
    // after which the chip exhausts a job template.
    const int mask_bits = __builtin_popcount(mask);
    if (mask_bits < 16)
    {
        ESP_LOGW(TAG,
                 "Version rolling enabled: mask=0x%08lx, only %d bits "
                 "(BIP320 grants 16) - job templates are exhausted %ldx "
                 "sooner than at full width",
                 static_cast<unsigned long>(mask), mask_bits,
                 static_cast<long>(1L << (16 - mask_bits)));
    }
    else
    {
        ESP_LOGI(TAG, "Version rolling enabled: mask=0x%08lx (%d bits)",
                 static_cast<unsigned long>(mask), mask_bits);
    }
}

void StratumClient::handleSubscribeResult(const PMHelpers::JsonView &view,
                                          const PMHelpers::JsonToken *result)
{
    // mining.subscribe response:
    // result: [[["mining.set_difficulty", "sub_id"], ["mining.notify", "sub_id"]],
    //          "extranonce1", extranonce2_size]
    if (view.isArray(result))
    {
        const size_t result_size = view.arraySize(result);

        // Extract extranonce1
        if (result_size >= 2U)
        {
            storeSubscribeExtranonce1(view, result);
        }

        // Extract extranonce2_size (must fit in extranonce2_counter_[32])
        if (result_size >= 3U && !storeSubscribeExtranonce2Size(view, result))
        {
            return;
        }
    }

    ESP_LOGI(TAG, "Subscribe successful");

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        setStateLocked(PoolState::SUBSCRIBED);
        xSemaphoreGive(mutex_);
    }

    // Proceed to authorize
    authorize();
}

void StratumClient::storeSubscribeExtranonce1(const PMHelpers::JsonView &view,
                                              const PMHelpers::JsonToken *result)
{
    const PMHelpers::JsonToken *en1_item = nullptr;
    char en1_value[kMaxExtranonce1Length] = {};
    if (view.arrayGet(result, 1U, &en1_item) &&
        view.copyString(en1_item, en1_value, sizeof(en1_value)))
    {
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            strncpy(extranonce1_, en1_value, sizeof(extranonce1_) - 1);
            extranonce1_[sizeof(extranonce1_) - 1] = '\0';
            xSemaphoreGive(mutex_);
        }
        ESP_LOGI(TAG, "Extranonce1: %s", en1_value);
    }
}

bool StratumClient::storeSubscribeExtranonce2Size(const PMHelpers::JsonView &view,
                                                  const PMHelpers::JsonToken *result)
{
    const PMHelpers::JsonToken *en2_size_item = nullptr;
    int en2_val = 0;
    if (view.arrayGet(result, 2U, &en2_size_item) && view.numberToInt(en2_size_item, &en2_val))
    {
        if (en2_val < 1 || en2_val > 32)
        {
            ESP_LOGE(TAG, "Pool sent invalid extranonce2_size %d (must be 1-32)", en2_val);
            PoolFailureInfo failure = makePoolFailure(PoolFailure::PROTOCOL, nullptr);
            (void)std::snprintf(failure.detail, sizeof(failure.detail),
                                "unusable extranonce2 size %d", en2_val);
            endSession(failure);
            return false;
        }
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            extranonce2_size_ = en2_val;
            xSemaphoreGive(mutex_);
        }
        ESP_LOGI(TAG, "Extranonce2 size: %d", en2_val);
    }
    return true;
}

void StratumClient::handleAuthorizeResult(const PMHelpers::JsonView &view,
                                          const PMHelpers::JsonToken *result)
{
    // mining.authorize response: result is true/false
    bool authorized = false;
    if (!view.boolValue(result, &authorized))
    {
        int authorized_number = 0;
        if (view.numberToInt(result, &authorized_number))
        {
            authorized = (authorized_number != 0);
        }
    }

    if (authorized)
    {
        ESP_LOGI(TAG, "Worker authorized: %s", config_.worker);
        uint32_t suggested_difficulty = 0;
        bool job_held = false;
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            setStateLocked(PoolState::AUTHORIZED);
            suggested_difficulty = suggestedDifficultyLocked();
            job_held = has_job_;
            xSemaphoreGive(mutex_);
        }
        if (suggested_difficulty > 0U)
        {
            suggestDifficulty(suggested_difficulty);
        }
        subscribeExtranonce();
        if (job_held)
        {
            // A job notified during the login was held; it starts now.
            dispatchCurrentJob(true);
        }
    }
    else
    {
        ESP_LOGE(TAG, "Worker authorization failed: %s", config_.worker);
        endSession(makePoolFailure(PoolFailure::AUTH_REJECTED, "login refused"));
    }
}

void StratumClient::handleShareResult(int id, const PMHelpers::JsonView &view,
                                      const PMHelpers::JsonToken *result)
{
    bool accepted = false;
    (void)view.boolValue(result, &accepted);
    if (accepted)
    {
        ESP_LOGD(TAG, "Share accepted (id=%d)", id);
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            stats_.shares_accepted++;
            xSemaphoreGive(mutex_);
        }
    }
    else
    {
        ESP_LOGW(TAG, "Share rejected (id=%d)", id);
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            stats_.shares_rejected++;
            xSemaphoreGive(mutex_);
        }
    }

    const ShareResponse response = {accepted, false, nullptr};
    reportShareResponse(response);
}

} // namespace PMPool
