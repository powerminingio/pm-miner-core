// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ota_manager.h
 * @brief The OTA domain: applying an uploaded image, and rollback
 *
 * HttpServer owns the transport of POST /api/ota (Content-Length, the receive
 * loop and its stall bound, HTTP status codes) and hands each chunk here. This
 * class owns everything about the image itself: the update slot and its size,
 * esp_ota_begin/write/abort/end/set_boot_partition, the header-magic check, the
 * board lock and the reboot into the new image, with the optional settings wipe.
 * It also owns what happens after: confirming the new image (TaskManager's stats
 * task asks), the boot log of the running slot and the once-per-rollback
 * system_ota_rolled_back fault (systemInit() asks), and the immediate rollback of
 * an image whose first boot failed (safe mode asks). The gateway reads the OTA
 * status fields and the enable flag from it.
 *
 * Board lock: every build stamps esp_app_desc_t.version as
 * "<ota_id>@<git describe>", board token first, and an image whose token is not
 * this board's BoardInfo::ota_id is refused before any of it is committed. There
 * is no override flag.
 *
 * One instance, created by the composition root (main/system_init.cpp) and bound
 * into its users. One upload at a time: POST /api/ota (httpd) and a pulled update
 * (FirmwareUpdateService) can both start one, and the second gets BUSY.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "ota_image_identity.h"
#include "esp_ota_ops.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMCore
{
class ConfigManager;
}

namespace PMOta
{

/// beginUpload(): the caller maps each to an HTTP status.
enum class OtaBeginResult : uint8_t
{
    OK,
    NO_PARTITION,   //!< No inactive OTA slot.
    TOO_LARGE,      //!< The image is larger than the slot.
    PENDING_VERIFY, //!< The running image is not confirmed yet (rollback refuses).
    BEGIN_FAILED,   //!< esp_ota_begin() failed otherwise.
    BUSY,           //!< Another upload is open (a web upload or a pulled update).
};

/// writeChunk(): on anything but OK the upload is already aborted.
enum class OtaWriteResult : uint8_t
{
    OK,
    BAD_IMAGE,    //!< Header magic is not ESP_IMAGE_HEADER_MAGIC.
    WRONG_BOARD,  //!< Board lock refused it; formatRejection() says why.
    WRITE_FAILED, //!< esp_ota_write() failed.
};

/// finishUpload()
enum class OtaFinishResult : uint8_t
{
    OK,
    VALIDATION_FAILED, //!< esp_ota_end() refused the image.
    SET_BOOT_FAILED,   //!< esp_ota_set_boot_partition() failed.
};

/// The OTA slots for GET /api/status `system`; the gateway names the JSON fields.
struct OtaStatus
{
    const char *running_partition = nullptr; ///< nullptr: unknown (its fields are omitted)
    const char *ota_state = nullptr; ///< set with running_partition: "pending_verify", ..., "none"
    const char *next_partition = nullptr; ///< nullptr: no update slot (its fields are omitted)
    size_t next_partition_size = 0U;
};

class OtaManager
{
  public:
    /// The board's web.enable_ota (true when the board has no web section).
    bool isEnabled() const;

    /**
     * @brief Open the inactive slot for an image of @p image_bytes
     * @param reset_settings the upload asked for factory_reset=1: the settings are
     *        wiped after the image is committed (rebootIntoUpdate()).
     */
    OtaBeginResult beginUpload(size_t image_bytes, bool reset_settings);

    /// Check (the leading bytes) and write one received chunk.
    OtaWriteResult writeChunk(const void *data, size_t len);

    /// Drop the upload after a transport failure; a no-op when none is open.
    void abortUpload();

    /// esp_ota_end() and switch the boot slot to the new image.
    OtaFinishResult finishUpload();

    /// The 400 message after WRONG_BOARD.
    void formatRejection(char *out, size_t out_size) const;

    /**
     * @brief Restart into the committed image; never returns
     *
     * Call after the response is sent. Quiesces the components first (so their
     * stop()-path NVS commits land before a requested wipe), then wipes the
     * settings if the upload asked for it, then restarts.
     */
    void rebootIntoUpdate(uint32_t response_grace_ms);

    /**
     * @brief Confirm a freshly OTA'd image so the bootloader stops arming rollback.
     *
     * The stats task calls it after two clean 30 s cycles. That task only exists
     * because systemInit() returned ESP_OK (see main.cpp), so every component
     * initialised and started: that is the health signal.
     *
     * Deliberately NOT gated on network connectivity. A headless board, a powered-down
     * AP or wrong Wi-Fi credentials would then never confirm, and the next reboot —
     * including a routine power-cycle by the user — would silently revert to the old
     * firmware while the UI had already reported success. Rollback also buys nothing
     * without a network, since the device is unreachable either way.
     *
     * The PENDING_VERIFY gate matters: esp_ota_mark_app_valid_cancel_rollback()
     * rewrites otadata whenever the state is not VALID, so calling it unconditionally
     * would erase and rewrite an otadata sector on every single boot. The gate also
     * makes every other case a no-op — blank otadata after a factory flash
     * (ESP_ERR_NOT_FOUND), a `factory` partition layout (ESP_ERR_NOT_SUPPORTED), and
     * images written before rollback was enabled (UNDEFINED/VALID).
     */
    void markImageValidIfPending();

    /**
     * @brief Log which slot booted and its rollback state.
     *
     * This is how a field rollback gets diagnosed: an unexpected revert shows up as
     * the previous version running from the other slot, and a firmware stuck in
     * PENDING_VERIFY shows that markImageValidIfPending() never ran.
     */
    void logBootPartitionState() const;

    /**
     * @brief Raise system_ota_rolled_back once per rollback
     *
     * The rolled-back slot stays marked until the next successful update, so the
     * rolled-back image's version is remembered in NVS (`ota_rb_seen`) and the fault
     * is raised only on the first boot that sees it.
     */
    void reportRollbackOnce(PMCore::ConfigManager &cfg) const;

    /// The version of the image that rolled back on this unit ("" and false when none).
    bool rolledBackVersion(char *out, size_t out_size) const;

    /**
     * @brief Safe mode: send an image that failed its first boot back now
     *
     * An OTA image is confirmed only by a normal boot (docs/ERROR_HANDLING.md, "OTA image rolled back"). A
     * fresh image that cannot boot goes back to the previous one at once, instead
     * of waiting in safe mode for someone to reboot it; the next boot raises
     * system_ota_rolled_back with this version. Acts only on a PENDING_VERIFY image
     * with a previous one to go back to, and then does not return unless the
     * rollback failed (logged; safe mode carries on with this image).
     */
    void rollBackUnconfirmedImage();

    /// The running slot and its otadata state, and the slot an update would go to.
    OtaStatus status() const;

  private:
    OtaBeginResult openUpdateSlot(size_t image_bytes, bool reset_settings);

    OtaImagePrefixGate gate_;
    const esp_partition_t *update_partition_ = nullptr;
    esp_ota_handle_t handle_ = 0U;
    size_t written_bytes_ = 0U;
    bool upload_open_ = false;
    bool reset_settings_ = false;
    /// Claimed by beginUpload(), released when the upload ends however it ends.
    std::atomic<bool> busy_{false};
};

} // namespace PMOta
