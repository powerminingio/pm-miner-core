// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ota_manager.cpp
 * @brief The OTA domain: applying an uploaded image, and rollback
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ota_manager.h"
#include "core/config_manager.h"
#include "core/factory_reset.h"
#include "core/fault_registry.h"
#include "core/generated/board_config.h"
#include "core/restart_sequence.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstddef>
#include <cstdio>
#include <cstring>

#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)
// sdkconfig.defaults enables this, but an existing build-directory sdkconfig wins
// over sdkconfig.defaults, so a stale build tree would silently ship without
// rollback protection and a bad web-flashed image would brick the unit.
#error "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is required. Delete build_*/sdkconfig and rebuild."
#endif

static const char *TAG = "OtaManager";

/// Version string of the last rolled-back image already reported to the user.
static constexpr const char *kNvsKeyOtaRollbackSeen = "ota_rb_seen";

// ota_image_identity.h describes the image prefix by byte offset so it can be
// unit-tested on the host. Pin those offsets to the real ESP-IDF structs here.
static_assert(PMOta::kEspImageHeaderBytes == sizeof(esp_image_header_t),
              "esp_image_header_t size changed; update ota_image_identity.h");
static_assert(PMOta::kEspImageHeaderMagicOffset == offsetof(esp_image_header_t, magic),
              "esp_image_header_t.magic moved; update ota_image_identity.h");
static_assert(PMOta::kEspImageHeaderMagic == ESP_IMAGE_HEADER_MAGIC,
              "ESP_IMAGE_HEADER_MAGIC changed; update ota_image_identity.h");
static_assert(PMOta::kEspImageSegmentHeaderBytes == sizeof(esp_image_segment_header_t),
              "esp_image_segment_header_t size changed; update ota_image_identity.h");
static_assert(PMOta::kEspAppDescBytes == sizeof(esp_app_desc_t),
              "esp_app_desc_t size changed; update ota_image_identity.h");
static_assert(PMOta::kEspAppDescVersionOffset == offsetof(esp_app_desc_t, version),
              "esp_app_desc_t.version moved; update ota_image_identity.h");
static_assert(PMOta::kEspAppDescVersionBytes == sizeof(esp_app_desc_t::version),
              "esp_app_desc_t.version resized; update ota_image_identity.h");
static_assert(PMOta::kEspAppDescMagicWord == ESP_APP_DESC_MAGIC_WORD,
              "ESP_APP_DESC_MAGIC_WORD changed; update ota_image_identity.h");

namespace PMOta
{

namespace
{

/**
 * @brief The OTA slot whose image was rolled back, or nullptr
 *
 * Reads the otadata state only. esp_ota_get_last_invalid_partition() also
 * verifies the whole image (a SHA-256 over ~4 MB, 1.37 s on pm_bitcube),
 * and boot asked twice, so every boot after a rollback was 2.7 s slower until
 * the next update.
 */
const esp_partition_t *findRolledBackPartition()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(nullptr);
    if ((other == nullptr) || (other == running))
    {
        return nullptr;
    }
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(other, &state) != ESP_OK)
    {
        return nullptr;
    }
    return ((state == ESP_OTA_IMG_INVALID) || (state == ESP_OTA_IMG_ABORTED)) ? other : nullptr;
}

/// status.system.ota_state; the web UI blocks an upload while it is "pending_verify".
const char *otaImgStateToString(esp_ota_img_states_t state)
{
    switch (state)
    {
    case ESP_OTA_IMG_NEW:
        return "new";
    case ESP_OTA_IMG_PENDING_VERIFY:
        return "pending_verify";
    case ESP_OTA_IMG_VALID:
        return "valid";
    case ESP_OTA_IMG_INVALID:
        return "invalid";
    case ESP_OTA_IMG_ABORTED:
        return "aborted";
    case ESP_OTA_IMG_UNDEFINED:
        return "undefined";
    default:
        return "unknown";
    }
}

} // namespace

bool OtaManager::isEnabled() const
{
    const BoardConfig::WebConfig *web_cfg = BoardConfig::getWebConfig();
    return (web_cfg == nullptr) ? true : web_cfg->enable_ota;
}

OtaBeginResult OtaManager::beginUpload(size_t image_bytes, bool reset_settings)
{
    bool idle = false;
    if (!busy_.compare_exchange_strong(idle, true))
    {
        ESP_LOGW(TAG, "OTA refused: another update is in progress");
        return OtaBeginResult::BUSY;
    }
    const OtaBeginResult result = openUpdateSlot(image_bytes, reset_settings);
    if (result != OtaBeginResult::OK)
    {
        busy_.store(false);
    }
    return result;
}

OtaBeginResult OtaManager::openUpdateSlot(size_t image_bytes, bool reset_settings)
{
    upload_open_ = false;
    written_bytes_ = 0U;
    reset_settings_ = reset_settings;
    // The board lock compares the image's token with this board's ota_id.
    const BoardConfig::BoardInfo *board_info = BoardConfig::getBoardInfo();
    gate_.reset((board_info != nullptr) ? board_info->ota_id : nullptr);

    update_partition_ = esp_ota_get_next_update_partition(nullptr);
    if (update_partition_ == nullptr)
    {
        ESP_LOGE(TAG, "No OTA update partition available");
        return OtaBeginResult::NO_PARTITION;
    }

    if (image_bytes > update_partition_->size)
    {
        ESP_LOGE(TAG, "OTA payload too large for partition %s (%lu > %lu bytes)",
                 update_partition_->label, static_cast<unsigned long>(image_bytes),
                 static_cast<unsigned long>(update_partition_->size));
        return OtaBeginResult::TOO_LARGE;
    }

    // Erase sector by sector as data arrives, not the whole image up front: a
    // 3.5 MB erase froze both CPUs (cache disabled) for ~5 s in 64 KB bursts,
    // starving IDLE0 into the task watchdog. Each 4 KB erase is now followed by
    // the per-chunk yield in the receive loop (HttpServer::handlePostOta).
    const esp_err_t err =
        esp_ota_begin(update_partition_, OTA_WITH_SEQUENTIAL_WRITES, &handle_);
    if (err == ESP_ERR_OTA_ROLLBACK_INVALID_STATE)
    {
        // With rollback enabled, ESP-IDF refuses to start an update while the
        // running image is still ESP_OTA_IMG_PENDING_VERIFY — deliberately, so
        // an unverified image cannot be chained over. That lasts for roughly the
        // first minute after an update; the caller says so (409) instead of
        // reporting a generic failure.
        ESP_LOGW(TAG, "OTA refused: running image is still pending verification");
        return OtaBeginResult::PENDING_VERIFY;
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return OtaBeginResult::BEGIN_FAILED;
    }

    upload_open_ = true;
    return OtaBeginResult::OK;
}

OtaWriteResult OtaManager::writeChunk(const void *data, size_t len)
{
    if (!upload_open_)
    {
        return OtaWriteResult::WRITE_FAILED;
    }

    // Header magic, then the board lock, before the chunk that completes the
    // prefix is committed; a refused image is aborted here, never written.
    const OtaPrefixVerdict verdict = gate_.feed(static_cast<const uint8_t *>(data), len);
    if (verdict == OtaPrefixVerdict::BAD_HEADER_MAGIC)
    {
        ESP_LOGE(TAG, "OTA image magic mismatch: 0x%02x", gate_.headerMagic());
        abortUpload();
        return OtaWriteResult::BAD_IMAGE;
    }
    if (verdict == OtaPrefixVerdict::IDENTITY_REJECTED)
    {
        const char *expected_ota_id = gate_.expectedOtaId();
        ESP_LOGE(TAG, "OTA rejected: %s (image '%s', board '%s')",
                 otaImageIdentityToString(gate_.identity()), gate_.imageBoard(),
                 (expected_ota_id != nullptr) ? expected_ota_id : "");
        abortUpload();
        return OtaWriteResult::WRONG_BOARD;
    }

    const esp_err_t err = esp_ota_write(handle_, data, len);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_write failed at %lu bytes: %s",
                 static_cast<unsigned long>(written_bytes_), esp_err_to_name(err));
        abortUpload();
        return OtaWriteResult::WRITE_FAILED;
    }

    written_bytes_ += len;
    return OtaWriteResult::OK;
}

void OtaManager::abortUpload()
{
    if (upload_open_)
    {
        (void)esp_ota_abort(handle_);
        upload_open_ = false;
        busy_.store(false);
    }
}

OtaFinishResult OtaManager::finishUpload()
{
    // esp_ota_end() releases the handle whatever it returns.
    upload_open_ = false;
    busy_.store(false);
    esp_err_t err = esp_ota_end(handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return OtaFinishResult::VALIDATION_FAILED;
    }

    err = esp_ota_set_boot_partition(update_partition_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return OtaFinishResult::SET_BOOT_FAILED;
    }

    ESP_LOGI(TAG, "OTA image accepted (%lu bytes), rebooting into %s%s",
             static_cast<unsigned long>(written_bytes_), update_partition_->label,
             reset_settings_ ? " (settings will be reset to defaults)" : "");
    return OtaFinishResult::OK;
}

void OtaManager::formatRejection(char *out, size_t out_size) const
{
    formatOtaImageRejection(out, out_size, gate_.identity(), gate_.imageBoard(),
                            gate_.expectedOtaId());
}

void OtaManager::rebootIntoUpdate(uint32_t response_grace_ms)
{
    // Quiesce first so any NVS commit on a component stop() path lands before a
    // requested erase wipes it, rather than after.
    PMCore::runCoordinatedQuiesce("ota", response_grace_ms);

    if (reset_settings_)
    {
        // The factory reset's own wipe (FactoryReset::eraseSettings): only the
        // pm_miner namespace, which holds user settings. The rest of the partition
        // belongs to ESP-IDF, notably the "phy" namespace (esp_phy/src/phy_init.c),
        // this unit's cached RF calibration: per-device hardware characterisation,
        // not configuration, so nvs_flash_erase_partition() is never used. Retried,
        // and a failure is recorded for the next boot. No reseed here: the new
        // firmware seeds its own board defaults on its first boot
        // (FactoryReset::reseedShippedNvsDefaultsIfEmpty()).
        const esp_err_t erase_err =
            PMCore::FactoryReset::eraseSettings(PMCore::ConfigManager::instance(), false);
        if (erase_err == ESP_OK)
        {
            ESP_LOGW(TAG, "NVS erased on OTA request; defaults will be reseeded on next boot");
        }
        else
        {
            // Never block the reboot: the new image is already the boot target.
            ESP_LOGE(TAG, "NVS erase failed: %s", esp_err_to_name(erase_err));
        }
    }

    esp_restart();
}

void OtaManager::markImageValidIfPending()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == nullptr)
    {
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK)
    {
        return;
    }

    if (state != ESP_OTA_IMG_PENDING_VERIFY)
    {
        return;
    }

    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "OTA image in %s confirmed valid; rollback cancelled", running->label);
    }
    else
    {
        ESP_LOGE(TAG, "Failed to confirm OTA image in %s: %s", running->label,
                 esp_err_to_name(err));
    }
}

void OtaManager::logBootPartitionState() const
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == nullptr)
    {
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    const esp_err_t state_err = esp_ota_get_state_partition(running, &state);
    if (state_err == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY)
    {
        ESP_LOGW(TAG, "Running from %s: first boot after OTA, confirming shortly",
                 running->label);
    }
    else
    {
        ESP_LOGI(TAG, "Running from %s (ota_state=%d, err=%s)", running->label,
                 static_cast<int>(state), esp_err_to_name(state_err));
    }

    const esp_partition_t *invalid = findRolledBackPartition();
    if (invalid != nullptr)
    {
        ESP_LOGW(TAG, "Previous OTA image in %s was rolled back", invalid->label);
    }
}

bool OtaManager::rolledBackVersion(char *out, size_t out_size) const
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return false;
    }
    out[0] = '\0';
    const esp_partition_t *invalid = findRolledBackPartition();
    if (invalid == nullptr)
    {
        return false;
    }

    esp_app_desc_t invalid_desc = {};
    const bool have_desc = (esp_ota_get_partition_description(invalid, &invalid_desc) == ESP_OK);
    std::snprintf(out, out_size, "%s", have_desc ? invalid_desc.version : invalid->label);
    return true;
}

void OtaManager::reportRollbackOnce(PMCore::ConfigManager &cfg) const
{
    char rolled_back_version[sizeof(esp_app_desc_t::version)] = {};
    if (!rolledBackVersion(rolled_back_version, sizeof(rolled_back_version)))
    {
        return;
    }

    char seen[sizeof(rolled_back_version)] = {};
    size_t seen_len = sizeof(seen);
    (void)cfg.getString(kNvsKeyOtaRollbackSeen, seen, &seen_len, "", false);
    if (std::strcmp(seen, rolled_back_version) == 0)
    {
        return;
    }

    (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::SYSTEM_OTA_ROLLED_BACK,
                                                  rolled_back_version);
    (void)cfg.setString(kNvsKeyOtaRollbackSeen, rolled_back_version);
}

void OtaManager::rollBackUnconfirmedImage()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if ((running != nullptr) && (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) &&
        (ota_state == ESP_OTA_IMG_PENDING_VERIFY) && esp_ota_check_rollback_is_possible())
    {
        ESP_LOGE(TAG, "SAFE MODE: new OTA image in %s failed its first boot; rolling back",
                 running->label);
        vTaskDelay(pdMS_TO_TICKS(200)); // let the log drain
        const esp_err_t rb_err = esp_ota_mark_app_invalid_rollback_and_reboot();
        // Only returns on failure: carry on into safe mode with this image.
        ESP_LOGE(TAG, "SAFE MODE: rollback failed: %s", esp_err_to_name(rb_err));
    }
}

OtaStatus OtaManager::status() const
{
    OtaStatus out = {};
    const esp_partition_t *running_partition = esp_ota_get_running_partition();
    if (running_partition != nullptr)
    {
        out.running_partition = running_partition->label;

        esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
        const esp_err_t state_err = esp_ota_get_state_partition(running_partition, &ota_state);
        out.ota_state = (state_err == ESP_OK) ? otaImgStateToString(ota_state) : "none";
    }

    const esp_partition_t *next_partition = esp_ota_get_next_update_partition(nullptr);
    if (next_partition != nullptr)
    {
        out.next_partition = next_partition->label;
        out.next_partition_size = next_partition->size;
    }
    return out;
}

} // namespace PMOta
