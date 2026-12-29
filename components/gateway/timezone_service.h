// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file timezone_service.h
 * @brief Timezone detection, DST refresh, and POSIX TZ application
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMGateway
{

struct GeoIpLocation;

enum class TimezoneDetectContext : uint8_t
{
    BOOT = 0,
    CONFIG = 1,
};

enum class TimezoneSuggestStatus : uint8_t
{
    IDLE = 0,
    DETECTING = 1,
    READY = 2,
    FAILED = 3,
};

struct TimezonePersistedConfig
{
    char iana[48] = {};
    char posix[64] = {};
    char source[16] = {};
    bool has_dst = false;
    bool guess_done = false;
    int32_t std_ofs_seconds = 0;
    int32_t dst_ofs_seconds = 0;
    int64_t dst_from_epoch_s = 0;
    int64_t dst_until_epoch_s = 0;
    int64_t last_fetch_epoch_s = 0;
};

struct TimezoneSuggestionState
{
    TimezoneSuggestStatus status = TimezoneSuggestStatus::IDLE;
    char suggested_iana[48] = {};
    bool suggestion_differs = false;
};

esp_err_t timezoneServiceInit();
esp_err_t timezoneServiceShutdown();
esp_err_t timezoneApplyPersisted();
esp_err_t timezoneLoadPersisted(TimezonePersistedConfig *out_config);
esp_err_t timezoneApplyIana(const char *iana, const char *source);
void timezoneRequestDetection(TimezoneDetectContext context);
void timezoneGetSuggestionState(TimezoneSuggestionState *out_state);
/** The Bitcube's GeoIP place, stored by the last detection (nullptr: only ask); false: none yet. */
bool timezoneGeoLocation(GeoIpLocation *out_location);
/** Told on the detecting task each time a detection stores a GeoIP place (bind once at boot). */
using GeoLocationHook = void (*)(const GeoIpLocation &location, void *ctx);
void timezoneSetGeoLocationHook(GeoLocationHook hook, void *ctx);
esp_err_t timezoneBuildSuggestJson(char **out_json);
esp_err_t timezoneBuildCatalogJson(const char *query, size_t offset, size_t limit, char **out_json);

} // namespace PMGateway
