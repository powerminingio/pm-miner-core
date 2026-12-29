// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file timezone_service_parse.h
 * @brief Host-testable JSON parsers for timezone geo/DST services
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

struct TimeApiZoneParseResult
{
    char timezone[48] = {};
    bool has_dst = false;
    int32_t standard_utc_offset_seconds = 0;
    int32_t dst_utc_offset_seconds = 0;
    int64_t dst_from_epoch_s = 0;
    int64_t dst_until_epoch_s = 0;
};

bool parseIpApiGeoJson(const cJSON *root, char *out_iana, size_t out_iana_size);

/** The Bitcube's approximate place from its public IP: a suggestion, never a fix. */
struct GeoIpLocation
{
    bool valid = false;
    double latitude = 0.0;
    double longitude = 0.0;
    char city[48] = {};
};

/**
 * @brief ip-api's lat, lon and city, when the answer has them (all optional)
 *
 * Valid only with both coordinates in range; a missing city leaves it empty.
 */
bool parseIpApiLocationJson(const cJSON *root, GeoIpLocation *out_location);
bool parseTimeApiZoneJson(const cJSON *root, TimeApiZoneParseResult *out_result);
bool parseIso8601UtcToEpochS(const char *text, int64_t *out_epoch_s);

/**
 * @brief Local time's offset from UTC in minutes, DST included
 *
 * mktime() reads utc_tm as local time; it takes local_tm's DST flag so the DST hour
 * is not lost (Riga in summer: 180, not 120). Uses the process time zone (TZ).
 *
 * @param local_tm localtime() of the instant
 * @param utc_tm gmtime() of the same instant
 */
int32_t computeUtcOffsetMinutes(const struct tm &local_tm, const struct tm &utc_tm);

} // namespace PMGateway
