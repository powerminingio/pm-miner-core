// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_timezone_service_parse.cpp
 * @brief Host tests for timezone geo/DST JSON parsers
 */

#include "gateway/timezone_service_parse.h"
#include "cJSON.h"
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "host_test.h"

TEST(parse_timeapi_zone)
{
    const char *json =
        R"({"timezone":"Europe/Berlin","has_dst":true,"standard_utc_offset_seconds":3600,"dst_utc_offset_seconds":7200,"dst_from":"2026-03-29T01:00:00.000000+00:00","dst_until":"2026-10-25T01:00:00.000000+00:00"})";
    cJSON *root = cJSON_Parse(json);
    ASSERT_TRUE(root != nullptr);

    PMGateway::TimeApiZoneParseResult zone = {};
    ASSERT_TRUE(PMGateway::parseTimeApiZoneJson(root, &zone));
    ASSERT_TRUE(zone.has_dst);
    ASSERT_TRUE(zone.standard_utc_offset_seconds == 3600);
    ASSERT_TRUE(zone.dst_utc_offset_seconds == 7200);
    ASSERT_TRUE(zone.dst_from_epoch_s > 0);
    ASSERT_TRUE(zone.dst_until_epoch_s > zone.dst_from_epoch_s);

    cJSON_Delete(root);
}

TEST(parse_ip_api_geo)
{
    const char *json = R"({"status":"success","timezone":"Europe/Riga"})";
    cJSON *root = cJSON_Parse(json);
    ASSERT_TRUE(root != nullptr);

    char iana[48] = {};
    ASSERT_TRUE(PMGateway::parseIpApiGeoJson(root, iana, sizeof(iana)));
    ASSERT_TRUE(std::strcmp(iana, "Europe/Riga") == 0);

    cJSON_Delete(root);
}

TEST(parse_ip_api_location_is_optional)
{
    // The full answer: a suggested place.
    cJSON *root = cJSON_Parse(R"({"status":"success","timezone":"Europe/Riga","lat":56.9496,"lon":24.1052,"city":"Riga"})");
    ASSERT_TRUE(root != nullptr);
    PMGateway::GeoIpLocation loc;
    ASSERT_TRUE(PMGateway::parseIpApiLocationJson(root, &loc));
    ASSERT_TRUE(loc.valid);
    ASSERT_NEAR(loc.latitude, 56.9496, 1e-9);
    ASSERT_NEAR(loc.longitude, 24.1052, 1e-9);
    ASSERT_TRUE(std::strcmp(loc.city, "Riga") == 0);
    cJSON_Delete(root);

    // An answer with the time zone only: no location, the zone still parses.
    root = cJSON_Parse(R"({"status":"success","timezone":"Europe/Riga"})");
    ASSERT_FALSE(PMGateway::parseIpApiLocationJson(root, &loc));
    ASSERT_FALSE(loc.valid);
    char iana[48] = {};
    ASSERT_TRUE(PMGateway::parseIpApiGeoJson(root, iana, sizeof(iana)));
    cJSON_Delete(root);

    // Out of range coordinates are not a place.
    root = cJSON_Parse(R"({"status":"success","lat":91,"lon":0})");
    ASSERT_FALSE(PMGateway::parseIpApiLocationJson(root, &loc));
    cJSON_Delete(root);
}

static void setProcessTimeZone(const char *tz)
{
#if defined(_WIN32)
    _putenv_s("TZ", tz);
    _tzset();
#else
    setenv("TZ", tz, 1);
    tzset();
#endif
}

static int32_t offsetAt(time_t instant)
{
    struct tm local_tm = {};
    struct tm utc_tm = {};
#if defined(_WIN32)
    localtime_s(&local_tm, &instant);
    gmtime_s(&utc_tm, &instant);
#else
    localtime_r(&instant, &local_tm);
    gmtime_r(&instant, &utc_tm);
#endif
    return PMGateway::computeUtcOffsetMinutes(local_tm, utc_tm);
}

// Utc_offset_min lost the DST hour (Riga in summer: 120, not 180). July and January are DST /
// standard time under both EU and US rules (MSVC applies US ones).
TEST(utc_offset_includes_dst)
{
    setProcessTimeZone("EET-2EEST");
    ASSERT_TRUE(offsetAt(static_cast<time_t>(1784116800)) == 180); // 2026-07-15 12:00 UTC
    ASSERT_TRUE(offsetAt(static_cast<time_t>(1768478400)) == 120); // 2026-01-15 12:00 UTC
    setProcessTimeZone("UTC0");
    ASSERT_TRUE(offsetAt(static_cast<time_t>(1784116800)) == 0);
}

PM_HOST_TEST_MAIN()
