// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file firmware_update_policy.cpp
 * @brief Host-testable rules of pulled firmware updates: which release to offer, and when
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/firmware_update_policy.h"
#include "helpers/format/bounded_copy.h"
#include <cstring>

namespace PMGateway
{

namespace
{

constexpr size_t kSha256HexDigits = 64U;
constexpr int kFirstValidYear = 2024; // an unset clock reads 1970 (populateTimeDisplayStatus)

/// A string member shorter than @p capacity, or nullptr.
const char *boundedString(const cJSON *object, const char *name, size_t capacity)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsString(item) || (item->valuestring == nullptr) ||
        (std::strlen(item->valuestring) >= capacity))
    {
        return nullptr;
    }
    return item->valuestring;
}

bool isLowerHexSha256(const char *text)
{
    if ((text == nullptr) || (std::strlen(text) != kSha256HexDigits))
    {
        return false;
    }
    for (size_t i = 0U; i < kSha256HexDigits; ++i)
    {
        const char c = text[i];
        if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f'))))
        {
            return false;
        }
    }
    return true;
}

/// The build's application image, when all three fields are present and sane.
bool parseRelease(const cJSON *entry, const char *version, FirmwareRelease *out)
{
    const char *url = boundedString(entry, "app_url", kFirmwareUrlCapacity);
    const char *sha256 = boundedString(entry, "app_sha256", kFirmwareSha256HexCapacity);
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(entry, "app_size");
    if ((url == nullptr) || (std::strncmp(url, "https://", 8U) != 0) || !isLowerHexSha256(sha256) ||
        !cJSON_IsNumber(size) || (size->valuedouble < 1.0) || (size->valuedouble > 4294967295.0) ||
        (size->valuedouble != static_cast<double>(static_cast<uint32_t>(size->valuedouble))))
    {
        return false;
    }
    PMHelpers::copyBounded(out->version, sizeof(out->version), version);
    PMHelpers::copyBounded(out->app_url, sizeof(out->app_url), url);
    PMHelpers::copyBounded(out->app_sha256, sizeof(out->app_sha256), sha256);
    out->app_size = static_cast<uint32_t>(size->valuedouble);
    return true;
}

} // namespace

const char *firmwareRunningTag(const char *running_version)
{
    if (running_version == nullptr)
    {
        return "";
    }
    const char *at = std::strchr(running_version, '@');
    return (at != nullptr) ? (at + 1) : running_version;
}

bool isReleaseCandidate(const char *tag)
{
    return (tag != nullptr) && (std::strchr(tag, '-') != nullptr);
}

FirmwareOffer selectFirmwareOffer(const cJSON *manifest, const char *board_name, const char *running_tag,
                                  bool include_rc, FirmwareRelease *out)
{
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(manifest, "schema");
    const cJSON *boards = cJSON_GetObjectItemCaseSensitive(manifest, "boards");
    const cJSON *builds = cJSON_GetObjectItemCaseSensitive(boards, (board_name != nullptr) ? board_name : "");
    if ((out == nullptr) || !cJSON_IsNumber(schema) || (schema->valuedouble != 1.0) || !cJSON_IsArray(builds))
    {
        return FirmwareOffer::BAD_MANIFEST;
    }
    if ((running_tag == nullptr) || (running_tag[0] == '\0'))
    {
        return FirmwareOffer::NOT_LISTED;
    }

    FirmwareRelease newest = {};
    bool have_newest = false;
    const cJSON *entry = nullptr;
    cJSON_ArrayForEach(entry, builds)
    {
        const char *version = boundedString(entry, "version", kFirmwareVersionCapacity);
        if (version == nullptr)
        {
            continue;
        }
        if (std::strcmp(version, running_tag) == 0)
        {
            if (!have_newest)
            {
                return FirmwareOffer::UP_TO_DATE;
            }
            *out = newest;
            return FirmwareOffer::AVAILABLE;
        }
        if (!have_newest && (include_rc || !isReleaseCandidate(version)))
        {
            have_newest = parseRelease(entry, version, &newest);
        }
    }
    return FirmwareOffer::NOT_LISTED;
}

int nightlyCheckMinute(uint32_t random_value)
{
    return kNightlyCheckStartMinute +
           static_cast<int>(random_value % static_cast<uint32_t>(kNightlyCheckWindowMinutes));
}

int32_t localDayKey(const struct tm &local)
{
    return (static_cast<int32_t>(local.tm_year + 1900) * 1000) + static_cast<int32_t>(local.tm_yday);
}

bool nightlyCheckDue(const struct tm &local, int check_minute, int32_t last_check_day)
{
    if (((local.tm_year + 1900) < kFirstValidYear) || (localDayKey(local) == last_check_day))
    {
        return false;
    }
    const int minute = (local.tm_hour * 60) + local.tm_min;
    return (minute >= check_minute) && (minute < (kNightlyCheckStartMinute + kNightlyCheckWindowMinutes));
}

bool shouldAutoInstall(const FirmwareRelease &offer, bool auto_update, const char *rolled_back_version)
{
    if (!auto_update)
    {
        return false;
    }
    const bool rolled_back = (rolled_back_version != nullptr) && (rolled_back_version[0] != '\0') &&
                             (std::strcmp(firmwareRunningTag(rolled_back_version), offer.version) == 0);
    return !rolled_back;
}

} // namespace PMGateway
