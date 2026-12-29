// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file firmware_update_service.h
 * @brief Pulled firmware updates: the nightly check of the release manifest, and installing
 *
 * A board with board.release: true has a manifest URL (BoardConfig::WebConfig). Once per
 * local day, at a random minute from 02:00 to 04:59, the miner reads the manifest and works
 * out what it is offered (firmware_update_policy.h). With automatic updates on it installs
 * the offer straight away; otherwise the offer is shown on the screen and in the web UI
 * until the owner installs it (POST /api/ota/pull). Saving an update setting, or the owner's
 * Check for updates (POST /api/ota/check), checks at once, but only the nightly check ever
 * installs without asking. Installing streams the bare
 * application image into the update slot through OtaManager (the board lock and the
 * one-upload-at-a-time rule included), checks its SHA-256 against the manifest and restarts
 * into it; settings are always kept.
 *
 * Runs on the timezone_svc task (poll()), which has the internal stack TLS and flash writes
 * need, exists only while the network is up and holds no stack through provisioning.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "gateway/firmware_update_policy.h"
#include "freertos/FreeRTOS.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMOta
{
class OtaManager;
}

namespace PMGateway
{

/// NVS key of system.auto_update: the nightly check installs an offer without asking.
inline constexpr const char *NVS_KEY_AUTO_UPDATE = "auto_update";
/// NVS key of system.update_rc: release candidates are offered too.
inline constexpr const char *NVS_KEY_UPDATE_RC = "update_rc";

/// system.auto_update: the saved value, else the board's default (web.auto_update).
bool autoUpdateEnabled();

enum class FirmwareUpdateState : uint8_t
{
    NONE,        //!< Nothing to offer (or never checked).
    AVAILABLE,   //!< status().version is offered.
    CHECKING,    //!< An install was asked for: reading the manifest.
    DOWNLOADING, //!< Writing status().version into the update slot.
    INSTALLING,  //!< Committed; restarting into it.
    FAILED,      //!< The last install did not happen; status().error says why.
};

/// Why the last install did not happen (FAILED); the web UI words it.
enum class FirmwareUpdateError : uint8_t
{
    NONE,
    LOW_MEMORY,     //!< Not enough internal memory for TLS right now.
    UNREACHABLE,    //!< The manifest could not be read.
    UP_TO_DATE,     //!< Nothing newer to install after all.
    BUSY,           //!< Another update is being installed.
    PENDING_VERIFY, //!< The running image is not confirmed yet.
    DOWNLOAD,       //!< The image download or a flash write failed.
    CORRUPT,        //!< The image does not match the manifest's SHA-256.
    REFUSED,        //!< OtaManager refused the image (slot, validation, boot switch).
    NOT_LISTED,     //!< A check: the running image is not a published release (never offered).
};

/// "none", "available", "checking", "downloading", "installing" or "failed".
const char *firmwareUpdateStateName(FirmwareUpdateState state);
/// "" for NONE, else e.g. "unreachable", "up_to_date", "corrupt".
const char *firmwareUpdateErrorName(FirmwareUpdateError error);

struct FirmwareUpdateStatus
{
    FirmwareUpdateState state = FirmwareUpdateState::NONE;
    char version[kFirmwareVersionCapacity] = {}; ///< the offered tag ("" with NONE)
    uint8_t progress_pct = 0U;                   ///< DOWNLOADING
    FirmwareUpdateError error = FirmwareUpdateError::NONE; ///< FAILED
    bool checking = false;                                  ///< a requested check has not finished
    FirmwareUpdateError check_error = FirmwareUpdateError::NONE; ///< how the last check ended
};

class FirmwareUpdateService
{
  public:
    static FirmwareUpdateService &instance();

    /// Bound once with the OTA manager; restores an offer remembered from before a restart.
    void bindOta(PMOta::OtaManager *ota);

    /// The board pulls updates: it has a manifest URL and OTA is enabled.
    bool isSupported() const;

    /// The timezone_svc loop calls this every tick while the network is up.
    void poll();

    /// Check soon (an update setting changed, or the owner asked); never installs without asking.
    /// status().checking stays true until that check has finished.
    void requestCheck();

    /// Check and install the offer (Update now); false when the board does not pull updates.
    bool requestInstall();

    FirmwareUpdateStatus status() const;

  private:
    enum class Trigger : uint8_t
    {
        NIGHTLY,
        SETTINGS,
        INSTALL,
    };

    void runCheck(Trigger trigger);
    void install(const FirmwareRelease &release);
    void setOffer(const FirmwareRelease *release);
    void setState(FirmwareUpdateState state, uint8_t progress_pct, FirmwareUpdateError error);
    void setCheckError(FirmwareUpdateError error);

    PMOta::OtaManager *ota_ = nullptr;
    int check_minute_ = -1;
    int32_t last_check_day_ = -1;
    std::atomic<bool> check_requested_{false};
    std::atomic<bool> install_requested_{false};
    FirmwareUpdateStatus status_ = {};
    mutable portMUX_TYPE status_lock_ = portMUX_INITIALIZER_UNLOCKED;
};

} // namespace PMGateway
