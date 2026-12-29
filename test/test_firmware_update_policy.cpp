// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_firmware_update_policy.cpp
 * @brief Host tests for pulled firmware updates: the offer rule and the nightly window
 */

#include "gateway/firmware_update_policy.h"
#include "cJSON.h"
#include <cstring>
#include <ctime>
#include "host_test.h"

namespace
{

/// A release manifest; app fields only when @p with_app.
const char *const kManifest = R"({
  "schema": 1,
  "boards": {
    "pm_bitcube": [
      {"version": "v1.3.0-rc.1", "url": "u", "sha256": "s", "size": 1, "date": "d",
       "app_url": "https://firmware.example/v1.3.0-rc.1/pm_bitcube_app.bin",
       "app_sha256": "1111111111111111111111111111111111111111111111111111111111111111", "app_size": 3000001},
      {"version": "v1.2.0", "url": "u", "sha256": "s", "size": 1, "date": "d",
       "app_url": "https://firmware.example/v1.2.0/pm_bitcube_app.bin",
       "app_sha256": "2222222222222222222222222222222222222222222222222222222222222222", "app_size": 3000000},
      {"version": "v1.2.0-rc.2", "url": "u", "sha256": "s", "size": 1, "date": "d"},
      {"version": "v1.1.0", "url": "u", "sha256": "s", "size": 1, "date": "d",
       "app_url": "https://firmware.example/v1.1.0/pm_bitcube_app.bin",
       "app_sha256": "3333333333333333333333333333333333333333333333333333333333333333", "app_size": 2900000},
      {"version": "v1.0.0", "url": "u", "sha256": "s", "size": 1, "date": "d"}
    ]
  }
})";

PMGateway::FirmwareOffer offer(const char *running_tag, bool include_rc, PMGateway::FirmwareRelease *out,
                               const char *manifest = kManifest, const char *board = "pm_bitcube")
{
    cJSON *root = cJSON_Parse(manifest);
    const PMGateway::FirmwareOffer result = PMGateway::selectFirmwareOffer(root, board, running_tag, include_rc, out);
    cJSON_Delete(root);
    return result;
}

struct tm localTime(int year, int yday, int hour, int minute)
{
    struct tm local = {};
    local.tm_year = year - 1900;
    local.tm_yday = yday;
    local.tm_hour = hour;
    local.tm_min = minute;
    return local;
}

} // namespace

TEST(stable_unit_is_offered_the_newest_stable_release_with_an_app_image)
{
    PMGateway::FirmwareRelease release = {};
    ASSERT_TRUE(offer("v1.0.0", false, &release) == PMGateway::FirmwareOffer::AVAILABLE);
    ASSERT_STREQ(release.version, "v1.2.0");
    ASSERT_STREQ(release.app_url, "https://firmware.example/v1.2.0/pm_bitcube_app.bin");
    ASSERT_STREQ(release.app_sha256, "2222222222222222222222222222222222222222222222222222222222222222");
    ASSERT_EQ(release.app_size, 3000000U);
}

TEST(release_candidates_are_offered_only_when_opted_in)
{
    PMGateway::FirmwareRelease release = {};
    ASSERT_TRUE(offer("v1.2.0", false, &release) == PMGateway::FirmwareOffer::UP_TO_DATE);
    ASSERT_TRUE(offer("v1.2.0", true, &release) == PMGateway::FirmwareOffer::AVAILABLE);
    ASSERT_STREQ(release.version, "v1.3.0-rc.1");
    // A unit on a release candidate without the opt-in still moves on to the next stable one.
    ASSERT_TRUE(offer("v1.2.0-rc.2", false, &release) == PMGateway::FirmwareOffer::AVAILABLE);
    ASSERT_STREQ(release.version, "v1.2.0");
}

TEST(newest_unit_and_unlisted_images_are_offered_nothing)
{
    PMGateway::FirmwareRelease release = {};
    ASSERT_TRUE(offer("v1.3.0-rc.1", true, &release) == PMGateway::FirmwareOffer::UP_TO_DATE);
    // Development and test images are not listed: never offered anything, not even an "upgrade"
    // that is really older than what they run.
    ASSERT_TRUE(offer("v1.2.0-5-gabcdef0", true, &release) == PMGateway::FirmwareOffer::NOT_LISTED);
    ASSERT_TRUE(offer("qc-v1.2.0", true, &release) == PMGateway::FirmwareOffer::NOT_LISTED);
    ASSERT_TRUE(offer("", true, &release) == PMGateway::FirmwareOffer::NOT_LISTED);
}

TEST(builds_without_a_valid_app_image_are_skipped)
{
    const char *manifest = R"({"schema": 1, "boards": {"b": [
      {"version": "v5.0.0", "app_url": "http://plain.example/a.bin",
       "app_sha256": "4444444444444444444444444444444444444444444444444444444444444444", "app_size": 10},
      {"version": "v4.0.0", "app_url": "https://x.example/a.bin", "app_sha256": "ABCD", "app_size": 10},
      {"version": "v3.0.0", "app_url": "https://x.example/a.bin",
       "app_sha256": "5555555555555555555555555555555555555555555555555555555555555555", "app_size": 0},
      {"version": "v2.0.0", "app_url": "https://x.example/a.bin",
       "app_sha256": "6666666666666666666666666666666666666666666666666666666666666666", "app_size": 10},
      {"version": "v1.0.0"}]}})";
    PMGateway::FirmwareRelease release = {};
    ASSERT_TRUE(offer("v1.0.0", false, &release, manifest, "b") == PMGateway::FirmwareOffer::AVAILABLE);
    ASSERT_STREQ(release.version, "v2.0.0");
    ASSERT_TRUE(offer("v2.0.0", false, &release, manifest, "b") == PMGateway::FirmwareOffer::UP_TO_DATE);
}

TEST(manifest_of_another_schema_or_without_this_board_is_refused)
{
    PMGateway::FirmwareRelease release = {};
    ASSERT_TRUE(offer("v1.0.0", false, &release, kManifest, "nerdqaxe++") ==
                PMGateway::FirmwareOffer::BAD_MANIFEST);
    ASSERT_TRUE(offer("v1.0.0", false, &release, R"({"schema": 2, "boards": {"pm_bitcube": []}})") ==
                PMGateway::FirmwareOffer::BAD_MANIFEST);
    ASSERT_TRUE(offer("v1.0.0", false, &release, "not json") == PMGateway::FirmwareOffer::BAD_MANIFEST);
}

TEST(running_tag_and_release_candidate_helpers)
{
    ASSERT_STREQ(PMGateway::firmwareRunningTag("bitcube@v1.2.0-rc.1"), "v1.2.0-rc.1");
    ASSERT_STREQ(PMGateway::firmwareRunningTag("nogit"), "nogit");
    ASSERT_STREQ(PMGateway::firmwareRunningTag(nullptr), "");
    ASSERT_TRUE(PMGateway::isReleaseCandidate("v1.2.0-rc.1"));
    ASSERT_FALSE(PMGateway::isReleaseCandidate("v1.2.0"));
}

TEST(nightly_check_runs_once_per_local_day_inside_the_window)
{
    const int check_minute = PMGateway::nightlyCheckMinute(37U); // 02:37
    ASSERT_EQ(check_minute, (2 * 60) + 37);
    ASSERT_TRUE(PMGateway::nightlyCheckMinute(0xFFFFFFFFU) < (5 * 60));

    const struct tm before = localTime(2026, 100, 2, 36);
    const struct tm at = localTime(2026, 100, 2, 37);
    const struct tm late = localTime(2026, 100, 4, 59);
    const struct tm after = localTime(2026, 100, 5, 0);
    ASSERT_FALSE(PMGateway::nightlyCheckDue(before, check_minute, -1));
    ASSERT_TRUE(PMGateway::nightlyCheckDue(at, check_minute, -1));
    ASSERT_TRUE(PMGateway::nightlyCheckDue(late, check_minute, -1));
    // Missed (off or offline until 05:00): wait for the next night, never a daytime check.
    ASSERT_FALSE(PMGateway::nightlyCheckDue(after, check_minute, -1));
    // Done today: not again until the next local day.
    ASSERT_FALSE(PMGateway::nightlyCheckDue(late, check_minute, PMGateway::localDayKey(at)));
    ASSERT_TRUE(PMGateway::nightlyCheckDue(localTime(2026, 101, 3, 0), check_minute, PMGateway::localDayKey(at)));
    // An unset clock (1970) never checks.
    ASSERT_FALSE(PMGateway::nightlyCheckDue(localTime(1970, 0, 3, 0), check_minute, -1));
}

TEST(auto_install_needs_the_setting_and_skips_a_version_that_rolled_back)
{
    PMGateway::FirmwareRelease release = {};
    std::strcpy(release.version, "v1.2.0");
    ASSERT_FALSE(PMGateway::shouldAutoInstall(release, false, ""));
    ASSERT_TRUE(PMGateway::shouldAutoInstall(release, true, ""));
    ASSERT_TRUE(PMGateway::shouldAutoInstall(release, true, nullptr));
    ASSERT_FALSE(PMGateway::shouldAutoInstall(release, true, "bitcube@v1.2.0"));
    ASSERT_TRUE(PMGateway::shouldAutoInstall(release, true, "bitcube@v1.1.0"));
}

PM_HOST_TEST_MAIN()
