// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file timezone_service_parse.cpp
 * @brief Host-testable JSON parsers for timezone geo/DST services
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/timezone_service_parse.h"
#include "helpers/format/bounded_copy.h"
#include <cstdio>
#include <cstring>
#include <ctime>

namespace PMGateway
{

bool parseIso8601UtcToEpochS(const char *text, int64_t *out_epoch_s)
{
    if (text == nullptr || out_epoch_s == nullptr || text[0] == '\0')
    {
        return false;
    }

    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (std::strlen(text) < 19U)
    {
        return false;
    }

    if (std::sscanf(text, "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6)
    {
        return false;
    }

    if (month < 1 || month > 12 || day < 1 || day > 31)
    {
        return false;
    }

    struct tm utc_tm = {};
    utc_tm.tm_year = year - 1900;
    utc_tm.tm_mon = month - 1;
    utc_tm.tm_mday = day;
    utc_tm.tm_hour = hour;
    utc_tm.tm_min = minute;
    utc_tm.tm_sec = second;
    utc_tm.tm_isdst = 0;

#if defined(_WIN32)
    const time_t epoch = _mkgmtime(&utc_tm);
#else
    const time_t epoch = timegm(&utc_tm);
#endif
    if (epoch < 0)
    {
        return false;
    }

    *out_epoch_s = static_cast<int64_t>(epoch);
    return true;
}

bool parseIpApiGeoJson(const cJSON *root, char *out_iana, size_t out_iana_size)
{
    if (root == nullptr || out_iana == nullptr || out_iana_size == 0U)
    {
        return false;
    }

    out_iana[0] = '\0';

    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (!cJSON_IsString(status) || status->valuestring == nullptr ||
        std::strcmp(status->valuestring, "success") != 0)
    {
        return false;
    }

    const cJSON *timezone = cJSON_GetObjectItemCaseSensitive(root, "timezone");
    if (!cJSON_IsString(timezone) || timezone->valuestring == nullptr)
    {
        return false;
    }

    PMHelpers::copyBounded(out_iana, out_iana_size, timezone->valuestring);
    return out_iana[0] != '\0';
}

bool parseIpApiLocationJson(const cJSON *root, GeoIpLocation *out_location)
{
    if ((root == nullptr) || (out_location == nullptr))
    {
        return false;
    }
    *out_location = GeoIpLocation{};
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON *lat = cJSON_GetObjectItemCaseSensitive(root, "lat");
    const cJSON *lon = cJSON_GetObjectItemCaseSensitive(root, "lon");
    if (!cJSON_IsString(status) || (status->valuestring == nullptr) ||
        (std::strcmp(status->valuestring, "success") != 0) || !cJSON_IsNumber(lat) || !cJSON_IsNumber(lon) ||
        !(lat->valuedouble >= -90.0) || !(lat->valuedouble <= 90.0) || !(lon->valuedouble >= -180.0) ||
        !(lon->valuedouble <= 180.0))
    {
        return false;
    }
    out_location->latitude = lat->valuedouble;
    out_location->longitude = lon->valuedouble;
    const cJSON *city = cJSON_GetObjectItemCaseSensitive(root, "city");
    if (cJSON_IsString(city) && (city->valuestring != nullptr))
    {
        PMHelpers::copyBounded(out_location->city, sizeof(out_location->city), city->valuestring);
    }
    out_location->valid = true;
    return true;
}

bool parseTimeApiZoneJson(const cJSON *root, TimeApiZoneParseResult *out_result)
{
    if (root == nullptr || out_result == nullptr)
    {
        return false;
    }

    *out_result = TimeApiZoneParseResult{};

    const cJSON *timezone = cJSON_GetObjectItemCaseSensitive(root, "timezone");
    if (!cJSON_IsString(timezone) || timezone->valuestring == nullptr)
    {
        return false;
    }
    PMHelpers::copyBounded(out_result->timezone, sizeof(out_result->timezone),
                           timezone->valuestring);

    const cJSON *has_dst = cJSON_GetObjectItemCaseSensitive(root, "has_dst");
    if (cJSON_IsBool(has_dst))
    {
        out_result->has_dst = cJSON_IsTrue(has_dst);
    }

    const cJSON *std_ofs = cJSON_GetObjectItemCaseSensitive(root, "standard_utc_offset_seconds");
    if (cJSON_IsNumber(std_ofs))
    {
        out_result->standard_utc_offset_seconds = static_cast<int32_t>(std_ofs->valuedouble);
    }

    const cJSON *dst_ofs = cJSON_GetObjectItemCaseSensitive(root, "dst_utc_offset_seconds");
    if (cJSON_IsNumber(dst_ofs))
    {
        out_result->dst_utc_offset_seconds = static_cast<int32_t>(dst_ofs->valuedouble);
    }

    const cJSON *dst_from = cJSON_GetObjectItemCaseSensitive(root, "dst_from");
    if (cJSON_IsString(dst_from))
    {
        (void)parseIso8601UtcToEpochS(dst_from->valuestring, &out_result->dst_from_epoch_s);
    }

    const cJSON *dst_until = cJSON_GetObjectItemCaseSensitive(root, "dst_until");
    if (cJSON_IsString(dst_until))
    {
        (void)parseIso8601UtcToEpochS(dst_until->valuestring, &out_result->dst_until_epoch_s);
    }

    return out_result->timezone[0] != '\0';
}

int32_t computeUtcOffsetMinutes(const struct tm &local_tm, const struct tm &utc_tm)
{
    struct tm local_copy = local_tm;
    struct tm utc_copy = utc_tm;
    const time_t local_epoch = mktime(&local_copy);
    // mktime() reads utc_tm as local time. With tm_isdst 0 it took it as
    // standard time, so the offset lost the DST hour (Riga: 120, not 180).
    utc_copy.tm_isdst = local_tm.tm_isdst;
    const time_t utc_epoch = mktime(&utc_copy);
    return static_cast<int32_t>((local_epoch - utc_epoch) / 60);
}

} // namespace PMGateway
