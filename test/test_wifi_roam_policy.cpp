// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_wifi_roam_policy.cpp
 * @brief Host tests for the Wi-Fi roaming policy
 *
 * The policy is a pure state machine with time passed in, so these tests play
 * WiFiManager: they feed one signal sample a second, run the scan it asks for by
 * reporting a result, and step a fake clock. Every rule in docs/ERROR_HANDLING.md
 * "Wi-Fi roaming" has a test here.
 */

#include "wifi/wifi_roam_policy.h"

#include "host_test.h"

#include <cstring>

using namespace PMWifi;

namespace
{

constexpr uint32_t kStart = 1000U;

/// Fills the window with @p rssi and returns the tick's action at @p now.
RoamAction fillAndTick(WifiRoamPolicy &policy, int8_t rssi, uint32_t now)
{
    for (uint8_t i = 0U; i < kRoamWindowSamples; i++)
    {
        policy.sample(rssi);
    }
    return policy.tick(now);
}

/// A policy whose window is full at -78 dBm and that has just asked for a scan.
WifiRoamPolicy scanningPolicy(uint32_t now)
{
    WifiRoamPolicy policy;
    (void)fillAndTick(policy, -78, now);
    return policy;
}

} // namespace

TEST(nothing_happens_until_the_window_is_full)
{
    WifiRoamPolicy policy;
    for (uint8_t i = 0U; i + 1U < kRoamWindowSamples; i++)
    {
        policy.sample(-90);
        ASSERT_TRUE(policy.tick(kStart + (i * 1000U)) == RoamAction::NONE);
    }
    policy.sample(-90);
    ASSERT_TRUE(policy.tick(kStart + 10000U) == RoamAction::SCAN);
    ASSERT_TRUE(policy.scanPending());
}

TEST(a_weak_mean_asks_for_a_scan_and_the_threshold_itself_does_not)
{
    WifiRoamPolicy at_threshold;
    ASSERT_TRUE(fillAndTick(at_threshold, -70, kStart) == RoamAction::NONE);

    WifiRoamPolicy below;
    ASSERT_TRUE(fillAndTick(below, -71, kStart) == RoamAction::SCAN);
}

TEST(the_mean_is_exact_not_rounded)
{
    // Nine samples at -70 and one at -71: mean -70.1, below the threshold.
    WifiRoamPolicy policy;
    for (uint8_t i = 0U; i + 1U < kRoamWindowSamples; i++)
    {
        policy.sample(-70);
    }
    policy.sample(-71);
    ASSERT_TRUE(policy.tick(kStart) == RoamAction::SCAN);
    ASSERT_EQ(policy.meanRssi(), -70);
}

TEST(the_window_slides)
{
    WifiRoamPolicy policy;
    ASSERT_TRUE(fillAndTick(policy, -60, kStart) == RoamAction::NONE);
    // Ten new weak samples push the strong ones out.
    ASSERT_TRUE(fillAndTick(policy, -80, kStart + 10000U) == RoamAction::SCAN);
    ASSERT_EQ(policy.meanRssi(), -80);
}

TEST(no_second_scan_while_one_is_pending)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    policy.sample(-78);
    ASSERT_TRUE(policy.tick(kStart + 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.scanPending());
}

TEST(another_access_point_ten_db_stronger_moves_the_station)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    ASSERT_TRUE(policy.onScanResult(true, -68, false, kStart + 3000U) == RoamAction::ROAM);
    ASSERT_FALSE(policy.scanPending());
}

TEST(nine_db_is_not_enough)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    ASSERT_TRUE(policy.onScanResult(true, -69, false, kStart + 3000U) == RoamAction::NONE);
}

TEST(the_current_access_point_is_never_a_candidate)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    ASSERT_TRUE(policy.onScanResult(true, -40, true, kStart + 3000U) == RoamAction::NONE);
}

TEST(a_network_missing_from_the_scan_moves_nothing)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    ASSERT_TRUE(policy.onScanResult(false, 0, false, kStart + 3000U) == RoamAction::NONE);
}

TEST(a_result_nobody_asked_for_is_ignored)
{
    WifiRoamPolicy policy;
    (void)fillAndTick(policy, -60, kStart);
    ASSERT_TRUE(policy.onScanResult(true, -30, false, kStart) == RoamAction::NONE);
}

TEST(a_fruitless_scan_waits_five_minutes_before_the_next)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    const uint32_t done = kStart + 3000U;
    (void)policy.onScanResult(true, -75, false, done);
    policy.sample(-78);
    ASSERT_TRUE(policy.tick(done + kRoamRescanMs - 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.tick(done + kRoamRescanMs) == RoamAction::SCAN);
}

TEST(a_lost_scan_is_given_up_and_waits_like_a_fruitless_one)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    ASSERT_TRUE(policy.tick(kStart + kRoamScanTimeoutMs - 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.scanPending());
    const uint32_t gave_up = kStart + kRoamScanTimeoutMs;
    ASSERT_TRUE(policy.tick(gave_up) == RoamAction::NONE);
    ASSERT_FALSE(policy.scanPending());
    ASSERT_TRUE(policy.tick(gave_up + kRoamRescanMs - 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.tick(gave_up + kRoamRescanMs) == RoamAction::SCAN);
}

TEST(after_our_roam_nothing_for_ten_minutes)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    const uint32_t roamed = kStart + 3000U;
    ASSERT_TRUE(policy.onScanResult(true, -50, false, roamed) == RoamAction::ROAM);
    policy.onOffline();
    ASSERT_TRUE(fillAndTick(policy, -80, roamed + kRoamHoldoffMs - 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.tick(roamed + kRoamHoldoffMs) == RoamAction::SCAN);
}

TEST(after_a_roam_the_access_point_asked_for_nothing_for_ten_minutes)
{
    WifiRoamPolicy policy;
    policy.onRoamed(kStart);
    ASSERT_TRUE(fillAndTick(policy, -80, kStart + kRoamHoldoffMs - 1000U) == RoamAction::NONE);
    ASSERT_TRUE(policy.tick(kStart + kRoamHoldoffMs) == RoamAction::SCAN);
}

TEST(going_offline_clears_the_window_and_a_pending_scan)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    policy.onOffline();
    ASSERT_FALSE(policy.scanPending());
    ASSERT_EQ(policy.meanRssi(), 0);
    ASSERT_TRUE(policy.onScanResult(true, -40, false, kStart + 3000U) == RoamAction::NONE);
    // The window has to fill again before anything happens.
    policy.sample(-90);
    ASSERT_TRUE(policy.tick(kStart + 4000U) == RoamAction::NONE);
}

TEST(timers_survive_going_offline)
{
    WifiRoamPolicy policy = scanningPolicy(kStart);
    const uint32_t done = kStart + 3000U;
    (void)policy.onScanResult(true, -75, false, done);
    policy.onOffline();
    ASSERT_TRUE(fillAndTick(policy, -80, done + 60000U) == RoamAction::NONE);
}

namespace
{

/// An access point address that differs in its last byte.
struct Bssid
{
    uint8_t bytes[6];
    explicit Bssid(uint8_t last) : bytes{0x02U, 0U, 0U, 0U, 0U, last} {}
};

bool isAvoided(const WifiRoamPolicy &policy, uint8_t last, uint32_t now)
{
    const Bssid bssid(last);
    const AvoidedAccessPoints avoided = policy.avoided(now);
    for (size_t i = 0U; i < avoided.count; i++)
    {
        if (std::memcmp(avoided.bssid[i], bssid.bytes, sizeof(bssid.bytes)) == 0)
        {
            return true;
        }
    }
    return false;
}

} // namespace

TEST(an_access_point_without_an_address_is_avoided_for_thirty_minutes)
{
    WifiRoamPolicy policy;
    ASSERT_EQ(policy.avoided(kStart).count, 0U);
    policy.avoid(Bssid(1U).bytes, kStart);
    ASSERT_TRUE(isAvoided(policy, 1U, kStart + kRoamAvoidMs - 1U));
    ASSERT_TRUE(!isAvoided(policy, 2U, kStart));
    ASSERT_EQ(policy.avoided(kStart + kRoamAvoidMs).count, 0U);
}

TEST(avoiding_it_again_restarts_the_wait_and_takes_no_second_entry)
{
    WifiRoamPolicy policy;
    policy.avoid(Bssid(1U).bytes, kStart);
    policy.avoid(Bssid(1U).bytes, kStart + 60000U);
    ASSERT_EQ(policy.avoided(kStart + 60000U).count, 1U);
    ASSERT_TRUE(isAvoided(policy, 1U, kStart + kRoamAvoidMs + 1000U));
}

TEST(an_address_or_a_fresh_attempt_ends_the_avoidance)
{
    WifiRoamPolicy policy;
    policy.avoid(Bssid(1U).bytes, kStart);
    policy.avoid(Bssid(2U).bytes, kStart);
    policy.onAddress(Bssid(1U).bytes);
    ASSERT_TRUE(!isAvoided(policy, 1U, kStart));
    ASSERT_TRUE(isAvoided(policy, 2U, kStart));
    policy.clearAvoided();
    ASSERT_EQ(policy.avoided(kStart).count, 0U);
}

TEST(a_fifth_avoided_access_point_replaces_the_oldest)
{
    WifiRoamPolicy policy;
    for (uint8_t i = 0U; i <= kRoamMaxAvoided; i++)
    {
        // The second one is the oldest.
        policy.avoid(Bssid(i).bytes, (i == 1U) ? kStart : (kStart + 1000U + i));
    }
    const uint32_t now = kStart + 5000U;
    ASSERT_EQ(policy.avoided(now).count, kRoamMaxAvoided);
    ASSERT_TRUE(!isAvoided(policy, 1U, now));
    ASSERT_TRUE(isAvoided(policy, 0U, now));
    ASSERT_TRUE(isAvoided(policy, static_cast<uint8_t>(kRoamMaxAvoided), now));
}

PM_HOST_TEST_MAIN()
