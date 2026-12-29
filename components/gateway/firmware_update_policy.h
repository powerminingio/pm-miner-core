// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file firmware_update_policy.h
 * @brief Host-testable rules of pulled firmware updates: which release to offer, and when
 *
 * The release manifest is JSON: "schema" is 1 and "boards" maps a board name to its builds,
 * newest first, each with a "version" (the release tag). A miner offers the first build above its own running tag that carries an
 * application image (app_url, app_sha256, app_size) and is a stable release, or a release
 * candidate when the owner opted in. A running tag the manifest does not list (a
 * development or test image) is never offered anything, and the list order alone
 * decides "newer", so an update never goes backwards.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "cJSON.h"
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace PMGateway
{

/// esp_app_desc_t.version is 32 bytes; a release tag is shorter.
inline constexpr size_t kFirmwareVersionCapacity = 32U;
inline constexpr size_t kFirmwareUrlCapacity = 160U;
inline constexpr size_t kFirmwareSha256HexCapacity = 65U;

/// The nightly check runs at a random minute from 02:00 to 04:59 local time.
inline constexpr int kNightlyCheckStartMinute = 2 * 60;
inline constexpr int kNightlyCheckWindowMinutes = 3 * 60;

/// One release a miner can install: its tag and bare application image.
struct FirmwareRelease
{
    char version[kFirmwareVersionCapacity] = {};
    char app_url[kFirmwareUrlCapacity] = {};
    char app_sha256[kFirmwareSha256HexCapacity] = {}; ///< 64 lowercase hex digits
    uint32_t app_size = 0U;
};

enum class FirmwareOffer : uint8_t
{
    UP_TO_DATE,   //!< The running tag is listed and nothing newer is eligible.
    AVAILABLE,    //!< *out holds the release to offer.
    NOT_LISTED,   //!< The running tag is not in this board's list: no offer, ever.
    BAD_MANIFEST, //!< Not schema 1, or no list for this board.
};

/// The tag in "<ota_id>@<tag>" (the whole string when it has no '@').
const char *firmwareRunningTag(const char *running_version);

/// A tag with a '-' suffix (v1.2.0-rc.1) is a release candidate.
bool isReleaseCandidate(const char *tag);

/**
 * @brief What @p manifest offers a miner of @p board_name running @p running_tag
 * @param include_rc the owner opted in to release candidates
 * @param out set only when AVAILABLE
 */
FirmwareOffer selectFirmwareOffer(const cJSON *manifest, const char *board_name, const char *running_tag,
                                  bool include_rc, FirmwareRelease *out);

/// The minute of the day the nightly check runs, from a random number.
int nightlyCheckMinute(uint32_t random_value);

/// A number naming @p local's calendar day (changes once per local midnight).
int32_t localDayKey(const struct tm &local);

/**
 * @brief The nightly check is due: the clock is set, it is past @p check_minute but still
 *        inside the window, and no nightly check ran on this local day (@p last_check_day).
 */
bool nightlyCheckDue(const struct tm &local, int check_minute, int32_t last_check_day);

/**
 * @brief The nightly check installs @p offer without asking
 *
 * Only with automatic updates on, and never the version that rolled back on this miner
 * (@p rolled_back_version, "<ota_id>@<tag>" or ""): it failed its first boot here once.
 */
bool shouldAutoInstall(const FirmwareRelease &offer, bool auto_update, const char *rolled_back_version);

} // namespace PMGateway
