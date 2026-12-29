// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file firmware_update_service.cpp
 * @brief Pulled firmware updates: the nightly check of the release manifest, and installing
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/firmware_update_service.h"
#include "gateway/gateway_http_get.h"
#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "helpers/format/bounded_copy.h"
#include "helpers/memory/heap_caps_helper.h"
#include "ota/ota_manager.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include <cstdio>
#include <cstring>
#include <ctime>

namespace PMGateway
{

namespace
{

constexpr const char *TAG = "FwUpdate";
/// "<running version> <offered tag>": the offer shown again after a restart on the same image.
constexpr const char *kNvsKeyOffer = "ota_avail";
/// A bigger manifest is refused; whoever publishes one must keep it under this.
constexpr size_t kManifestCapacity = 65536U;
constexpr size_t kChunkBytes = 2048U;
constexpr uint32_t kSocketTimeoutMs = 15000U;
constexpr uint32_t kManifestTimeoutMs = 30000U;
/// ~3 MB at the ~80 KB/s a flash write per 2 KB chunk allows, with room for a slow link.
constexpr uint32_t kDownloadTimeoutMs = 300000U;
/// What a TLS handshake needs free before it starts.
constexpr size_t kMinLargestInternalBlockBytes = 4096U;
constexpr size_t kMinLargestInternalDmaBlockBytes = 3072U;
constexpr size_t kSha256Bytes = 32U;
constexpr size_t kOfferTextCapacity = (2U * kFirmwareVersionCapacity) + 1U;

EXT_RAM_BSS_ATTR char s_manifest[kManifestCapacity + 1U];
EXT_RAM_BSS_ATTR uint8_t s_chunk[kChunkBytes];

struct ManifestSink
{
    size_t len = 0U;
};

bool collectManifest(void *ctx, const char *data, size_t length)
{
    ManifestSink *sink = static_cast<ManifestSink *>(ctx);
    if ((sink->len + length) > kManifestCapacity)
    {
        return false;
    }
    (void)std::memcpy(&s_manifest[sink->len], data, length);
    sink->len += length;
    return true;
}

struct DownloadSink
{
    PMOta::OtaManager *ota = nullptr;
    FirmwareUpdateService *service = nullptr;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint32_t size = 0U;
    uint32_t written = 0U;
    bool write_failed = false;
    uint8_t reported_pct = 0U;
};

const char *runningVersion()
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return (desc != nullptr) ? desc->version : "";
}

const char *manifestUrl()
{
    const BoardConfig::WebConfig *web = BoardConfig::getWebConfig();
    return ((web != nullptr) && (web->update_manifest_url != nullptr)) ? web->update_manifest_url : "";
}

bool hasTlsMemory()
{
    const PMHelpers::HeapSnapshot heap = PMHelpers::captureHeapSnapshot();
    return (heap.internal_largest >= kMinLargestInternalBlockBytes) &&
           (heap.internal_dma_largest >= kMinLargestInternalDmaBlockBytes);
}

bool readSetting(const char *key)
{
    bool value = false;
    (void)PMCore::ConfigManager::instance().getBool(key, &value, false);
    return value;
}

void toHex(const uint8_t *bytes, size_t count, char *out, size_t out_size)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    size_t pos = 0U;
    for (size_t i = 0U; (i < count) && ((pos + 2U) < out_size); ++i)
    {
        out[pos] = kDigits[(bytes[i] >> 4U) & 0x0FU];
        out[pos + 1U] = kDigits[bytes[i] & 0x0FU];
        pos += 2U;
    }
    out[pos] = '\0';
}

} // namespace

bool autoUpdateEnabled()
{
    const BoardConfig::WebConfig *web = BoardConfig::getWebConfig();
    bool value = (web != nullptr) && web->auto_update_default;
    // Not persisted: a unit nobody configured keeps following the board's default.
    (void)PMCore::ConfigManager::instance().getBool(NVS_KEY_AUTO_UPDATE, &value, value, false);
    return value;
}

const char *firmwareUpdateStateName(FirmwareUpdateState state)
{
    switch (state)
    {
    case FirmwareUpdateState::AVAILABLE:
        return "available";
    case FirmwareUpdateState::CHECKING:
        return "checking";
    case FirmwareUpdateState::DOWNLOADING:
        return "downloading";
    case FirmwareUpdateState::INSTALLING:
        return "installing";
    case FirmwareUpdateState::FAILED:
        return "failed";
    case FirmwareUpdateState::NONE:
    default:
        return "none";
    }
}

const char *firmwareUpdateErrorName(FirmwareUpdateError error)
{
    switch (error)
    {
    case FirmwareUpdateError::LOW_MEMORY:
        return "low_memory";
    case FirmwareUpdateError::UNREACHABLE:
        return "unreachable";
    case FirmwareUpdateError::UP_TO_DATE:
        return "up_to_date";
    case FirmwareUpdateError::BUSY:
        return "busy";
    case FirmwareUpdateError::PENDING_VERIFY:
        return "pending_verify";
    case FirmwareUpdateError::DOWNLOAD:
        return "download";
    case FirmwareUpdateError::CORRUPT:
        return "corrupt";
    case FirmwareUpdateError::REFUSED:
        return "refused";
    case FirmwareUpdateError::NOT_LISTED:
        return "not_listed";
    case FirmwareUpdateError::NONE:
    default:
        return "";
    }
}

FirmwareUpdateService &FirmwareUpdateService::instance()
{
    static FirmwareUpdateService service;
    return service;
}

void FirmwareUpdateService::bindOta(PMOta::OtaManager *ota)
{
    ota_ = ota;
    if (!isSupported())
    {
        return;
    }

    char offer[kOfferTextCapacity] = {};
    size_t offer_len = sizeof(offer);
    (void)PMCore::ConfigManager::instance().getString(kNvsKeyOffer, offer, &offer_len, "", false);
    char *separator = std::strchr(offer, ' ');
    if (separator == nullptr)
    {
        return;
    }
    *separator = '\0';
    const char *tag = separator + 1;
    if ((std::strcmp(offer, runningVersion()) == 0) && (tag[0] != '\0'))
    {
        portENTER_CRITICAL(&status_lock_);
        status_.state = FirmwareUpdateState::AVAILABLE;
        PMHelpers::copyBounded(status_.version, sizeof(status_.version), tag);
        portEXIT_CRITICAL(&status_lock_);
    }
}

bool FirmwareUpdateService::isSupported() const
{
    return (ota_ != nullptr) && ota_->isEnabled() && (manifestUrl()[0] != '\0');
}

void FirmwareUpdateService::requestCheck()
{
    portENTER_CRITICAL(&status_lock_);
    check_requested_.store(true);
    status_.checking = true;
    portEXIT_CRITICAL(&status_lock_);
}

bool FirmwareUpdateService::requestInstall()
{
    if (!isSupported())
    {
        return false;
    }
    portENTER_CRITICAL(&status_lock_);
    status_.state = FirmwareUpdateState::CHECKING;
    status_.progress_pct = 0U;
    status_.error = FirmwareUpdateError::NONE;
    portEXIT_CRITICAL(&status_lock_);
    install_requested_.store(true);
    return true;
}

FirmwareUpdateStatus FirmwareUpdateService::status() const
{
    portENTER_CRITICAL(&status_lock_);
    const FirmwareUpdateStatus copy = status_;
    portEXIT_CRITICAL(&status_lock_);
    return copy;
}

void FirmwareUpdateService::poll()
{
    if (!isSupported())
    {
        return;
    }
    if (check_minute_ < 0)
    {
        check_minute_ = nightlyCheckMinute(esp_random());
        ESP_LOGI(TAG, "Nightly update check at %02d:%02d local time", check_minute_ / 60, check_minute_ % 60);
    }

    if (install_requested_.exchange(false))
    {
        runCheck(Trigger::INSTALL);
        return;
    }
    if (check_requested_.exchange(false))
    {
        runCheck(Trigger::SETTINGS);
        portENTER_CRITICAL(&status_lock_);
        status_.checking = check_requested_.load();  // another request came in: still to do
        portEXIT_CRITICAL(&status_lock_);
        return;
    }

    const time_t now_s = time(nullptr);
    struct tm local = {};
    if ((localtime_r(&now_s, &local) != nullptr) && nightlyCheckDue(local, check_minute_, last_check_day_))
    {
        // shortcut: one attempt per night; a failed one waits for the next night.
        last_check_day_ = localDayKey(local);
        runCheck(Trigger::NIGHTLY);
    }
}

void FirmwareUpdateService::runCheck(Trigger trigger)
{
    const bool installing = (trigger == Trigger::INSTALL);
    if (!hasTlsMemory())
    {
        ESP_LOGW(TAG, "Update check skipped: low internal memory");
        setCheckError(FirmwareUpdateError::LOW_MEMORY);
        if (installing)
        {
            setState(FirmwareUpdateState::FAILED, 0U, FirmwareUpdateError::LOW_MEMORY);
        }
        return;
    }

    HttpStreamOptions options;
    options.socket_timeout_ms = kSocketTimeoutMs;
    options.total_timeout_ms = kManifestTimeoutMs;
    options.max_body = kManifestCapacity;
    options.chunk_buffer = s_chunk;
    options.chunk_buffer_size = sizeof(s_chunk);
    ManifestSink sink;
    const HttpStreamResult fetched = httpGetStream(manifestUrl(), options, collectManifest, &sink);
    if (!fetched.ok)
    {
        ESP_LOGW(TAG, "Update check failed: manifest status %d", fetched.status);
        setCheckError(FirmwareUpdateError::UNREACHABLE);
        if (installing)
        {
            setState(FirmwareUpdateState::FAILED, 0U, FirmwareUpdateError::UNREACHABLE);
        }
        return;
    }

    cJSON *manifest = cJSON_ParseWithLength(s_manifest, sink.len);
    const BoardConfig::BoardInfo *board = BoardConfig::getBoardInfo();
    FirmwareRelease release = {};
    const FirmwareOffer offer =
        selectFirmwareOffer(manifest, (board != nullptr) ? board->name : nullptr,
                            firmwareRunningTag(runningVersion()), readSetting(NVS_KEY_UPDATE_RC), &release);
    cJSON_Delete(manifest);

    if (offer == FirmwareOffer::BAD_MANIFEST)
    {
        ESP_LOGW(TAG, "Update check failed: the manifest has no schema 1 list for this board");
        setCheckError(FirmwareUpdateError::UNREACHABLE);
        if (installing)
        {
            setState(FirmwareUpdateState::FAILED, 0U, FirmwareUpdateError::UNREACHABLE);
        }
        return;
    }
    if (offer != FirmwareOffer::AVAILABLE)
    {
        ESP_LOGI(TAG, "Update check: %s", (offer == FirmwareOffer::NOT_LISTED)
                                              ? "this image is not a published release"
                                              : "up to date");
        setOffer(nullptr);
        setCheckError((offer == FirmwareOffer::NOT_LISTED) ? FirmwareUpdateError::NOT_LISTED
                                                            : FirmwareUpdateError::NONE);
        if (installing)
        {
            setState(FirmwareUpdateState::FAILED, 0U, FirmwareUpdateError::UP_TO_DATE);
        }
        return;
    }

    ESP_LOGI(TAG, "Firmware %s is available", release.version);
    setOffer(&release);
    setCheckError(FirmwareUpdateError::NONE);
    char rolled_back[kFirmwareVersionCapacity] = {};
    if (ota_ != nullptr)
    {
        (void)ota_->rolledBackVersion(rolled_back, sizeof(rolled_back));
    }
    if (installing || ((trigger == Trigger::NIGHTLY) &&
                       shouldAutoInstall(release, autoUpdateEnabled(), rolled_back)))
    {
        install(release);
    }
}

void FirmwareUpdateService::install(const FirmwareRelease &release)
{
    const PMOta::OtaBeginResult begin = ota_->beginUpload(release.app_size, false);
    if (begin != PMOta::OtaBeginResult::OK)
    {
        ESP_LOGW(TAG, "Cannot install %s: the update slot is not available (%u)", release.version,
                 static_cast<unsigned>(begin));
        setState(FirmwareUpdateState::FAILED, 0U,
                 (begin == PMOta::OtaBeginResult::BUSY)             ? FirmwareUpdateError::BUSY
                 : (begin == PMOta::OtaBeginResult::PENDING_VERIFY) ? FirmwareUpdateError::PENDING_VERIFY
                                                                    : FirmwareUpdateError::REFUSED);
        return;
    }

    ESP_LOGI(TAG, "Installing firmware %s (%lu bytes, settings kept)", release.version,
             static_cast<unsigned long>(release.app_size));
    setState(FirmwareUpdateState::DOWNLOADING, 0U, FirmwareUpdateError::NONE);
    DownloadSink sink;
    sink.ota = ota_;
    sink.service = this;
    sink.size = release.app_size;
    bool hash_ok = (psa_hash_setup(&sink.hash, PSA_ALG_SHA_256) == PSA_SUCCESS);

    HttpStreamOptions options;
    options.socket_timeout_ms = kSocketTimeoutMs;
    options.total_timeout_ms = kDownloadTimeoutMs;
    options.max_body = release.app_size;
    options.chunk_buffer = s_chunk;
    options.chunk_buffer_size = sizeof(s_chunk);
    const auto write_chunk = [](void *ctx, const char *data, size_t length) -> bool {
        DownloadSink *download = static_cast<DownloadSink *>(ctx);
        if ((psa_hash_update(&download->hash, static_cast<const uint8_t *>(static_cast<const void *>(data)),
                             length) != PSA_SUCCESS) ||
            (download->ota->writeChunk(data, length) != PMOta::OtaWriteResult::OK))
        {
            download->write_failed = true;
            return false;
        }
        download->written += static_cast<uint32_t>(length);
        const uint8_t pct = static_cast<uint8_t>((static_cast<uint64_t>(download->written) * 100U) / download->size);
        if (pct != download->reported_pct)
        {
            download->reported_pct = pct;
            download->service->setState(FirmwareUpdateState::DOWNLOADING, pct, FirmwareUpdateError::NONE);
        }
        // The flash erase/write per chunk needs the same yield as a web upload (handlePostOta).
        vTaskDelay(2);
        return true;
    };
    const HttpStreamResult fetched =
        hash_ok ? httpGetStream(release.app_url, options, write_chunk, &sink) : HttpStreamResult{};

    uint8_t digest[kSha256Bytes] = {};
    size_t digest_len = 0U;
    hash_ok = hash_ok && (psa_hash_finish(&sink.hash, digest, sizeof(digest), &digest_len) == PSA_SUCCESS);
    (void)psa_hash_abort(&sink.hash);
    char digest_hex[kFirmwareSha256HexCapacity] = {};
    toHex(digest, digest_len, digest_hex, sizeof(digest_hex));

    FirmwareUpdateError error = FirmwareUpdateError::NONE;
    if (!fetched.ok || sink.write_failed || (sink.written != release.app_size))
    {
        ESP_LOGW(TAG, "Download of %s failed: status %d, %lu of %lu bytes", release.version, fetched.status,
                 static_cast<unsigned long>(sink.written), static_cast<unsigned long>(release.app_size));
        error = FirmwareUpdateError::DOWNLOAD;
    }
    else if (!hash_ok || (std::strcmp(digest_hex, release.app_sha256) != 0))
    {
        ESP_LOGW(TAG, "Download of %s does not match the manifest's SHA-256", release.version);
        error = FirmwareUpdateError::CORRUPT;
    }
    else
    {
        // Every byte arrived and checked: commit below.
    }
    if (error != FirmwareUpdateError::NONE)
    {
        ota_->abortUpload(); // a no-op when writeChunk() already aborted it
        setState(FirmwareUpdateState::FAILED, 0U, error);
        return;
    }

    if (ota_->finishUpload() != PMOta::OtaFinishResult::OK)
    {
        setState(FirmwareUpdateState::FAILED, 0U, FirmwareUpdateError::REFUSED);
        return;
    }
    setState(FirmwareUpdateState::INSTALLING, 100U, FirmwareUpdateError::NONE);
    ota_->rebootIntoUpdate(0U);
}

void FirmwareUpdateService::setOffer(const FirmwareRelease *release)
{
    portENTER_CRITICAL(&status_lock_);
    status_.state = (release != nullptr) ? FirmwareUpdateState::AVAILABLE : FirmwareUpdateState::NONE;
    PMHelpers::copyBounded(status_.version, sizeof(status_.version), (release != nullptr) ? release->version : "");
    status_.progress_pct = 0U;
    status_.error = FirmwareUpdateError::NONE;
    portEXIT_CRITICAL(&status_lock_);

    char offer[kOfferTextCapacity] = {};
    if (release != nullptr)
    {
        (void)std::snprintf(offer, sizeof(offer), "%s %s", runningVersion(), release->version);
    }
    char stored[kOfferTextCapacity] = {};
    size_t stored_len = sizeof(stored);
    auto &cfg = PMCore::ConfigManager::instance();
    (void)cfg.getString(kNvsKeyOffer, stored, &stored_len, "", false);
    if (std::strcmp(stored, offer) != 0)
    {
        (void)cfg.setString(kNvsKeyOffer, offer);
    }
}

void FirmwareUpdateService::setCheckError(FirmwareUpdateError error)
{
    portENTER_CRITICAL(&status_lock_);
    status_.check_error = error;
    portEXIT_CRITICAL(&status_lock_);
}

void FirmwareUpdateService::setState(FirmwareUpdateState state, uint8_t progress_pct, FirmwareUpdateError error)
{
    portENTER_CRITICAL(&status_lock_);
    status_.state = state;
    status_.progress_pct = progress_pct;
    status_.error = error;
    portEXIT_CRITICAL(&status_lock_);
}

} // namespace PMGateway
