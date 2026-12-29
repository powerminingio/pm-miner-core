// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_metrics_history.h
 * @brief What the metrics sampler keeps: the 10-minute ring, the 24 h hashrate history
 *        and the 30 s display means
 *
 * No task, lock or component access here, so it builds on the host. GatewayMetricsSampler
 * owns one, takes the samples and serialises the callers with its mutex; the display means
 * have their own critical section so the 250 ms display tick never waits on a JSON build.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "gateway/hashrate_history.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include <cstddef>
#include <cstdint>

namespace PMGateway
{

/// Series kept per sample (GET /api/metrics temp_asicN_c / fan_rpmN).
static constexpr size_t kMetricsMaxAsicSeries = 16U;
static constexpr size_t kMetricsMaxFanSeries = 8U;

/// One sampler tick. NAN where the board has no such reading.
struct MetricsSample
{
    uint32_t timestamp_s;
    uint64_t hashrate_realtime_hs;
    float pool_tcp_errors;
    float wifi_rssi_dbm;
    float power_w;
    float primary_power_w; ///< findPrimaryTelemetryVr() only: the regulator the display shows
    float vr_temp_c;
    float fan_percent;
    float fan_rpms[kMetricsMaxFanSeries];
    uint8_t fan_series_count;
    float asic_temps_c[kMetricsMaxAsicSeries];
    uint8_t asic_series_count;
};

class GatewayMetricsHistory
{
  public:
    /// Samples in the ring: 300 x 2 s = 10 minutes.
    static constexpr size_t kMetricsRingSize = 300U;
    static constexpr size_t kMetricsHashrateAvgWindowSamples = 300U;
    static constexpr uint32_t kMetricsSampleIntervalMs = 2000U;

    /* "Current hashrate" as shown to people. The A3197 publishes one value per ~5 s
     * hash-counting window with ~4.4 % counting noise (CV); the mean over 30 s of fixed-cadence
     * samples brings that to ~1.7 %. Computed once per sampler tick, so it never walks through
     * unmeasured intermediate values the way a filter run on every display tick would. Published
     * through a tiny critical section rather than the sampler's mutex so the 250 ms display tick
     * never waits on a JSON build. Chip power (primary VR) gets the same 30 s mean, so the
     * display's power and the J/TH derived from it settle together instead of following every VR
     * reading. */
    static constexpr uint32_t kDisplayAverageWindowS = 30U;
    /// Older than this and the sampler has stalled; fall back to the raw value.
    static constexpr uint32_t kDisplayAverageMaxAgeS = 10U;

    /** Append one sample to both rings and publish the display means. Caller holds the lock. */
    void pushSampleLocked(const MetricsSample &sample);

    /** Serialise the 10-minute ring (GET /api/metrics). Caller holds the lock. */
    esp_err_t buildMetricsJsonLocked(char **out_json) const;

    /** Copy the closed one-minute buckets, oldest first. Caller holds the lock. */
    size_t copyHashrateHistoryLocked(HashrateHistoryPoint *out, size_t max_points) const;

    /**
     * @brief Hashrate for display: the 30 s mean, or @p raw_hs as a fallback.
     *
     * Zero is passed straight through (stopped, or hashing gated off) instead of being
     * averaged down over 30 s. The raw value is also used before the first sample and if
     * the sampler stalls.
     */
    uint64_t displayHashrateHs(uint64_t raw_hs) const;

    /**
     * @brief Chip power for display: the 30 s mean of the primary VR, or @p raw_w.
     *
     * Same fallback rule as displayHashrateHs(): the raw reading is used before the first
     * sample and if the sampler stalls.
     */
    float displayPowerW(float raw_w) const;

#if defined(PM_HOST_TEST)
    /** Host tests only: back to the all-zero state the firmware starts in. */
    void resetForTest();
#endif

  private:
    // PSRAM, so they are lost on reboot: static members because EXT_RAM_BSS_ATTR cannot
    // attach to a non-static member (one gateway, so one of each).
    static MetricsSample metrics_ring_[kMetricsRingSize];
    /// 24 h of one-minute hashrate means (~11.5 KB).
    static HashrateHistory hashrate_history_;
    static TrailingAverager hashrate_averager_;
    static TrailingAverager power_averager_;

    size_t metrics_ring_head_ = 0U;
    size_t metrics_ring_count_ = 0U;
    mutable portMUX_TYPE display_avg_mux_ = portMUX_INITIALIZER_UNLOCKED;
    uint64_t hashrate_avg_hs_ = 0U;
    uint32_t hashrate_avg_t_s_ = 0U;
    bool hashrate_avg_valid_ = false;
    uint64_t power_avg_mw_ = 0U;
    uint32_t power_avg_t_s_ = 0U;
    bool power_avg_valid_ = false;
};

} // namespace PMGateway
