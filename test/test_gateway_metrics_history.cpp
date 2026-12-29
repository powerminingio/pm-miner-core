// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_gateway_metrics_history.cpp
 * @brief Host tests for what the gateway's metrics sampler keeps (GatewayMetricsHistory)
 *
 * The sampler task pushes one MetricsSample every 2 s. These tests pin what GET
 * /api/metrics, the 24 h history and the display read back from it: the 10-minute ring
 * (oldest first, bounded, the trailing hashrate mean, null for missing readings, the
 * series padded to the widest sample) and the display's 30 s means with their fallbacks.
 */

#include "gateway/gateway_metrics_history.h"

#include "cJSON.h"
#include "esp_timer.h"
#include "host_test.h"

#include <cmath>
#include <cstdlib>
#include <string>

using PMGateway::GatewayMetricsHistory;
using PMGateway::HashrateHistoryPoint;
using PMGateway::MetricsSample;

namespace
{

GatewayMetricsHistory g_history;

MetricsSample sampleAt(uint32_t t_s, uint64_t hashrate_hs)
{
    MetricsSample sample = {};
    sample.timestamp_s = t_s;
    sample.hashrate_realtime_hs = hashrate_hs;
    sample.pool_tcp_errors = NAN;
    sample.wifi_rssi_dbm = NAN;
    sample.power_w = NAN;
    sample.primary_power_w = NAN;
    sample.vr_temp_c = NAN;
    sample.fan_percent = NAN;
    for (float &rpm : sample.fan_rpms)
    {
        rpm = NAN;
    }
    for (float &temp : sample.asic_temps_c)
    {
        temp = NAN;
    }
    return sample;
}

void reset(uint32_t now_s)
{
    g_history.resetForTest();
    test_stubs::timer::setTimeUs(static_cast<int64_t>(now_s) * 1000000LL);
}

/// Serialises the ring and parses it back; the caller deletes the tree.
cJSON *metricsJson()
{
    char *json = nullptr;
    if (g_history.buildMetricsJsonLocked(&json) != ESP_OK || json == nullptr)
    {
        return nullptr;
    }
    cJSON *root = cJSON_Parse(json);
    cJSON_free(json);
    return root;
}

cJSON *series(cJSON *root, const char *name)
{
    return cJSON_GetObjectItem(cJSON_GetObjectItem(root, "metrics"), name);
}

double numberAt(cJSON *array, int index)
{
    return cJSON_GetArrayItem(array, index)->valuedouble;
}

} // namespace

TEST(empty_ring_serialises_no_samples)
{
    reset(0U);
    cJSON *root = metricsJson();
    ASSERT_TRUE(root != nullptr);
    ASSERT_EQ(cJSON_GetObjectItem(root, "schema_version")->valueint, 1);
    ASSERT_EQ(cJSON_GetObjectItem(root, "sample_interval_ms")->valueint, 2000);
    ASSERT_EQ(cJSON_GetObjectItem(root, "sample_count")->valueint, 0);
    ASSERT_EQ(cJSON_GetArraySize(series(root, "timestamps_s")), 0);
    ASSERT_EQ(
        cJSON_GetObjectItem(cJSON_GetObjectItem(root, "metrics"), "asic_series_count")->valueint,
        0);
    cJSON_Delete(root);
}

TEST(ring_keeps_the_last_ten_minutes_oldest_first)
{
    reset(0U);
    const uint32_t pushed = static_cast<uint32_t>(GatewayMetricsHistory::kMetricsRingSize) + 5U;
    for (uint32_t i = 0U; i < pushed; i++)
    {
        g_history.pushSampleLocked(sampleAt(i * 2U, 1000U + i));
    }
    cJSON *root = metricsJson();
    ASSERT_TRUE(root != nullptr);
    ASSERT_EQ(cJSON_GetObjectItem(root, "sample_count")->valueint,
              static_cast<int>(GatewayMetricsHistory::kMetricsRingSize));
    cJSON *timestamps = series(root, "timestamps_s");
    ASSERT_EQ(cJSON_GetArraySize(timestamps),
              static_cast<int>(GatewayMetricsHistory::kMetricsRingSize));
    // The five oldest were overwritten; the rest come oldest first.
    ASSERT_NEAR(numberAt(timestamps, 0), 10.0, 0.0);
    ASSERT_NEAR(numberAt(timestamps, 299), static_cast<double>((pushed - 1U) * 2U), 0.0);
    ASSERT_NEAR(numberAt(series(root, "hashrate_realtime_hs"), 0), 1005.0, 0.0);
    cJSON_Delete(root);
}

TEST(ten_minute_hashrate_is_the_running_mean_of_the_ring)
{
    reset(0U);
    const uint64_t values[] = {100U, 200U, 600U};
    for (uint32_t i = 0U; i < 3U; i++)
    {
        g_history.pushSampleLocked(sampleAt(i * 2U, values[i]));
    }
    cJSON *root = metricsJson();
    ASSERT_TRUE(root != nullptr);
    cJSON *mean = series(root, "hashrate_10m_hs");
    ASSERT_NEAR(numberAt(mean, 0), 100.0, 1e-9);
    ASSERT_NEAR(numberAt(mean, 1), 150.0, 1e-9);
    ASSERT_NEAR(numberAt(mean, 2), 300.0, 1e-9);
    cJSON_Delete(root);
}

TEST(missing_readings_are_null_and_series_pad_to_the_widest_sample)
{
    reset(0U);
    MetricsSample first = sampleAt(0U, 1U);
    first.power_w = 12.5f;
    first.asic_series_count = 1U;
    first.asic_temps_c[0] = 55.0f;
    first.fan_series_count = 1U;
    first.fan_rpms[0] = 3000.0f;
    MetricsSample second = sampleAt(2U, 1U);
    second.asic_series_count = 2U;
    second.asic_temps_c[0] = 56.0f;
    second.asic_temps_c[1] = 57.0f;
    g_history.pushSampleLocked(first);
    g_history.pushSampleLocked(second);

    cJSON *root = metricsJson();
    ASSERT_TRUE(root != nullptr);
    cJSON *metrics = cJSON_GetObjectItem(root, "metrics");
    ASSERT_EQ(cJSON_GetObjectItem(metrics, "asic_series_count")->valueint, 2);
    ASSERT_EQ(cJSON_GetObjectItem(metrics, "fan_series_count")->valueint, 1);
    ASSERT_NEAR(numberAt(series(root, "power_w"), 0), 12.5, 1e-6);
    ASSERT_TRUE(cJSON_IsNull(cJSON_GetArrayItem(series(root, "power_w"), 1)));
    ASSERT_TRUE(cJSON_IsNull(cJSON_GetArrayItem(series(root, "pool_tcp_errors"), 0)));
    // The first sample had one ASIC series: its second column is padded with null.
    ASSERT_TRUE(cJSON_IsNull(cJSON_GetArrayItem(series(root, "temp_asic2_c"), 0)));
    ASSERT_NEAR(numberAt(series(root, "temp_asic2_c"), 1), 57.0, 1e-6);
    ASSERT_NEAR(numberAt(series(root, "fan_rpm1"), 0), 3000.0, 1e-6);
    ASSERT_TRUE(cJSON_IsNull(cJSON_GetArrayItem(series(root, "fan_rpm1"), 1)));
    cJSON_Delete(root);
}

TEST(display_hashrate_is_the_thirty_second_mean)
{
    reset(0U);
    // Samples outside the 30 s window do not count.
    g_history.pushSampleLocked(sampleAt(100U, 900U));
    g_history.pushSampleLocked(sampleAt(140U, 100U));
    g_history.pushSampleLocked(sampleAt(142U, 300U));
    test_stubs::timer::setTimeUs(145LL * 1000000LL);
    ASSERT_EQ(g_history.displayHashrateHs(1234U), 200U);
}

TEST(display_hashrate_falls_back_to_raw)
{
    // Before the first sample.
    reset(50U);
    ASSERT_EQ(g_history.displayHashrateHs(777U), 777U);
    // Zero is passed through, not averaged down.
    g_history.pushSampleLocked(sampleAt(50U, 500U));
    ASSERT_EQ(g_history.displayHashrateHs(0U), 0U);
    ASSERT_EQ(g_history.displayHashrateHs(777U), 500U);
    // A sampler that has stalled for more than 10 s.
    test_stubs::timer::setTimeUs(61LL * 1000000LL);
    ASSERT_EQ(g_history.displayHashrateHs(777U), 777U);
    test_stubs::timer::setTimeUs(60LL * 1000000LL);
    ASSERT_EQ(g_history.displayHashrateHs(777U), 500U);
    // A zero mean is never shown in place of a running hashrate.
    reset(10U);
    g_history.pushSampleLocked(sampleAt(10U, 0U));
    ASSERT_EQ(g_history.displayHashrateHs(42U), 42U);
}

TEST(display_power_is_the_mean_of_the_primary_regulator)
{
    reset(200U);
    ASSERT_NEAR(g_history.displayPowerW(9.5f), 9.5, 1e-6);
    MetricsSample a = sampleAt(196U, 1U);
    a.primary_power_w = 18.0f;
    MetricsSample b = sampleAt(198U, 1U);
    b.primary_power_w = 19.0f;
    MetricsSample c = sampleAt(200U, 1U); // no primary reading: keeps the last mean
    g_history.pushSampleLocked(a);
    g_history.pushSampleLocked(b);
    g_history.pushSampleLocked(c);
    ASSERT_NEAR(g_history.displayPowerW(9.5f), 18.5, 1e-6);
    test_stubs::timer::setTimeUs(209LL * 1000000LL);
    ASSERT_NEAR(g_history.displayPowerW(9.5f), 9.5, 1e-6);
}

TEST(hashrate_history_gets_one_bucket_per_minute)
{
    reset(0U);
    for (uint32_t t = 0U; t < 180U; t += 2U)
    {
        g_history.pushSampleLocked(sampleAt(t, (t < 60U) ? 100U : 300U));
    }
    HashrateHistoryPoint points[4] = {};
    ASSERT_EQ(g_history.copyHashrateHistoryLocked(points, 4U), 2U);
    ASSERT_EQ(points[0].bucket_start_s, 0U);
    ASSERT_NEAR(points[0].hashrate_hs, 100.0, 1e-3);
    ASSERT_EQ(points[1].bucket_start_s, 60U);
    ASSERT_NEAR(points[1].hashrate_hs, 300.0, 1e-3);
}

PM_HOST_TEST_MAIN()
