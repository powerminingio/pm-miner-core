// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_metrics_history.cpp
 * @brief The metrics sampler's rings and display means (gateway_metrics_history.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_metrics_history.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace PMGateway
{

EXT_RAM_BSS_ATTR MetricsSample GatewayMetricsHistory::metrics_ring_[kMetricsRingSize] = {};
EXT_RAM_BSS_ATTR HashrateHistory GatewayMetricsHistory::hashrate_history_ = {};
EXT_RAM_BSS_ATTR TrailingAverager GatewayMetricsHistory::hashrate_averager_ = {};
EXT_RAM_BSS_ATTR TrailingAverager GatewayMetricsHistory::power_averager_ = {};

namespace
{

void addFloatOrNullToArray(cJSON *array, float value)
{
    if (array == nullptr)
    {
        return;
    }

    if (!std::isfinite(static_cast<double>(value)))
    {
        cJSON_AddItemToArray(array, cJSON_CreateNull());
        return;
    }

    cJSON_AddItemToArray(array, cJSON_CreateNumber(static_cast<double>(value)));
}

} // namespace

void GatewayMetricsHistory::pushSampleLocked(const MetricsSample &sample)
{
    metrics_ring_[metrics_ring_head_] = sample;
    metrics_ring_head_ = (metrics_ring_head_ + 1U) % kMetricsRingSize;
    if (metrics_ring_count_ < kMetricsRingSize)
    {
        metrics_ring_count_++;
    }
    PMGateway::hashrateHistoryAddSample(&hashrate_history_, sample.timestamp_s,
                                        sample.hashrate_realtime_hs);

    PMGateway::trailingAveragerAdd(&hashrate_averager_, sample.timestamp_s,
                                   sample.hashrate_realtime_hs);
    uint64_t mean_hs = 0U;
    const bool valid = PMGateway::trailingAveragerMean(hashrate_averager_, sample.timestamp_s,
                                                       kDisplayAverageWindowS, &mean_hs);

    // Power in mW: the averager is integer, and 1 mW is far below the VR's resolution.
    const bool have_power = std::isfinite(static_cast<double>(sample.primary_power_w)) &&
                            (sample.primary_power_w >= 0.0f);
    if (have_power)
    {
        PMGateway::trailingAveragerAdd(
            &power_averager_, sample.timestamp_s,
            static_cast<uint64_t>(std::lroundf(sample.primary_power_w * 1000.0f)));
    }
    uint64_t mean_mw = 0U;
    const bool power_valid = PMGateway::trailingAveragerMean(power_averager_, sample.timestamp_s,
                                                             kDisplayAverageWindowS, &mean_mw);

    taskENTER_CRITICAL(&display_avg_mux_);
    hashrate_avg_hs_ = mean_hs;
    hashrate_avg_t_s_ = sample.timestamp_s;
    hashrate_avg_valid_ = valid;
    if (have_power)
    {
        power_avg_mw_ = mean_mw;
        power_avg_t_s_ = sample.timestamp_s;
        power_avg_valid_ = power_valid;
    }
    taskEXIT_CRITICAL(&display_avg_mux_);
}

uint64_t GatewayMetricsHistory::displayHashrateHs(uint64_t raw_hs) const
{
    if (raw_hs == 0U)
    {
        return 0U;
    }

    taskENTER_CRITICAL(&display_avg_mux_);
    const uint64_t mean_hs = hashrate_avg_hs_;
    const uint32_t mean_t_s = hashrate_avg_t_s_;
    const bool valid = hashrate_avg_valid_;
    taskEXIT_CRITICAL(&display_avg_mux_);

    const uint32_t now_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);
    const bool fresh = (now_s >= mean_t_s) && ((now_s - mean_t_s) <= kDisplayAverageMaxAgeS);
    return (valid && fresh && mean_hs > 0U) ? mean_hs : raw_hs;
}

float GatewayMetricsHistory::displayPowerW(float raw_w) const
{
    taskENTER_CRITICAL(&display_avg_mux_);
    const uint64_t mean_mw = power_avg_mw_;
    const uint32_t mean_t_s = power_avg_t_s_;
    const bool valid = power_avg_valid_;
    taskEXIT_CRITICAL(&display_avg_mux_);

    const uint32_t now_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);
    const bool fresh = (now_s >= mean_t_s) && ((now_s - mean_t_s) <= kDisplayAverageMaxAgeS);
    return (valid && fresh) ? (static_cast<float>(mean_mw) / 1000.0f) : raw_w;
}

size_t GatewayMetricsHistory::copyHashrateHistoryLocked(HashrateHistoryPoint *out,
                                                        size_t max_points) const
{
    return PMGateway::hashrateHistorySnapshot(hashrate_history_, out, max_points);
}

esp_err_t GatewayMetricsHistory::buildMetricsJsonLocked(char **out_json) const
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddNumberToObject(root, "schema_version", 1);
    cJSON_AddNumberToObject(root, "sample_interval_ms", kMetricsSampleIntervalMs);
    cJSON_AddNumberToObject(root, "sample_count", metrics_ring_count_);

    cJSON *metrics = cJSON_AddObjectToObject(root, "metrics");
    cJSON *timestamps = cJSON_AddArrayToObject(metrics, "timestamps_s");
    cJSON *hashrate_realtime = cJSON_AddArrayToObject(metrics, "hashrate_realtime_hs");
    cJSON *hashrate_10m = cJSON_AddArrayToObject(metrics, "hashrate_10m_hs");
    cJSON *pool_tcp_errors = cJSON_AddArrayToObject(metrics, "pool_tcp_errors");
    cJSON *wifi_rssi_dbm = cJSON_AddArrayToObject(metrics, "wifi_rssi_dbm");
    cJSON *power_w = cJSON_AddArrayToObject(metrics, "power_w");
    cJSON *vr_temp_c = cJSON_AddArrayToObject(metrics, "vr_temp_c");
    cJSON *fan_percent = cJSON_AddArrayToObject(metrics, "fan_percent");

    size_t oldest_index =
        (metrics_ring_head_ + kMetricsRingSize - metrics_ring_count_) % kMetricsRingSize;
    size_t asic_series_count = 0U;
    size_t fan_series_count = 0U;
    for (size_t i = 0; i < metrics_ring_count_; i++)
    {
        size_t ring_index = (oldest_index + i) % kMetricsRingSize;
        asic_series_count = std::max(
            asic_series_count, static_cast<size_t>(metrics_ring_[ring_index].asic_series_count));
        fan_series_count = std::max(
            fan_series_count, static_cast<size_t>(metrics_ring_[ring_index].fan_series_count));
    }
    if (asic_series_count > kMetricsMaxAsicSeries)
    {
        asic_series_count = kMetricsMaxAsicSeries;
    }
    if (fan_series_count > kMetricsMaxFanSeries)
    {
        fan_series_count = kMetricsMaxFanSeries;
    }

    cJSON_AddNumberToObject(metrics, "asic_series_count", asic_series_count);
    cJSON *temp_asic_arrays[kMetricsMaxAsicSeries] = {};
    for (size_t series = 0; series < asic_series_count; series++)
    {
        char key[24] = {};
        std::snprintf(key, sizeof(key), "temp_asic%lu_c", static_cast<unsigned long>(series + 1U));
        temp_asic_arrays[series] = cJSON_AddArrayToObject(metrics, key);
    }

    cJSON_AddNumberToObject(metrics, "fan_series_count", fan_series_count);
    cJSON *fan_rpm_arrays[kMetricsMaxFanSeries] = {};
    for (size_t series = 0; series < fan_series_count; series++)
    {
        char key[16] = {};
        std::snprintf(key, sizeof(key), "fan_rpm%lu", static_cast<unsigned long>(series + 1U));
        fan_rpm_arrays[series] = cJSON_AddArrayToObject(metrics, key);
    }

    for (size_t i = 0; i < metrics_ring_count_; i++)
    {
        size_t ring_index = (oldest_index + i) % kMetricsRingSize;
        const MetricsSample &sample = metrics_ring_[ring_index];

        cJSON_AddItemToArray(timestamps,
                             cJSON_CreateNumber(static_cast<double>(sample.timestamp_s)));
        cJSON_AddItemToArray(hashrate_realtime,
                             cJSON_CreateNumber(static_cast<double>(sample.hashrate_realtime_hs)));

        size_t window_start = 0U;
        if ((i + 1U) > kMetricsHashrateAvgWindowSamples)
        {
            window_start = (i + 1U) - kMetricsHashrateAvgWindowSamples;
        }
        uint64_t window_sum = 0U;
        size_t window_count = 0U;
        for (size_t j = window_start; j <= i; j++)
        {
            size_t window_index = (oldest_index + j) % kMetricsRingSize;
            window_sum += metrics_ring_[window_index].hashrate_realtime_hs;
            window_count++;
        }
        double avg_hashrate_hs =
            (window_count > 0U)
                ? (static_cast<double>(window_sum) / static_cast<double>(window_count))
                : 0.0;
        cJSON_AddItemToArray(hashrate_10m, cJSON_CreateNumber(avg_hashrate_hs));

        addFloatOrNullToArray(pool_tcp_errors, sample.pool_tcp_errors);
        addFloatOrNullToArray(wifi_rssi_dbm, sample.wifi_rssi_dbm);
        addFloatOrNullToArray(power_w, sample.power_w);
        addFloatOrNullToArray(vr_temp_c, sample.vr_temp_c);
        addFloatOrNullToArray(fan_percent, sample.fan_percent);

        for (size_t series = 0; series < asic_series_count; series++)
        {
            if (series < sample.asic_series_count)
            {
                addFloatOrNullToArray(temp_asic_arrays[series], sample.asic_temps_c[series]);
            }
            else
            {
                addFloatOrNullToArray(temp_asic_arrays[series], NAN);
            }
        }

        for (size_t series = 0; series < fan_series_count; series++)
        {
            if (series < sample.fan_series_count)
            {
                addFloatOrNullToArray(fan_rpm_arrays[series], sample.fan_rpms[series]);
            }
            else
            {
                addFloatOrNullToArray(fan_rpm_arrays[series], NAN);
            }
        }
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr)
    {
        return ESP_FAIL;
    }

    *out_json = json_str;
    return ESP_OK;
}

#if defined(PM_HOST_TEST)
void GatewayMetricsHistory::resetForTest()
{
    std::memset(metrics_ring_, 0, sizeof(metrics_ring_));
    std::memset(&hashrate_history_, 0, sizeof(hashrate_history_));
    std::memset(&hashrate_averager_, 0, sizeof(hashrate_averager_));
    std::memset(&power_averager_, 0, sizeof(power_averager_));
    metrics_ring_head_ = 0U;
    metrics_ring_count_ = 0U;
    hashrate_avg_hs_ = 0U;
    hashrate_avg_t_s_ = 0U;
    hashrate_avg_valid_ = false;
    power_avg_mw_ = 0U;
    power_avg_t_s_ = 0U;
    power_avg_valid_ = false;
}
#endif

} // namespace PMGateway
