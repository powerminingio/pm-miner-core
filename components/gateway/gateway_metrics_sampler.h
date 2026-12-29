// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_metrics_sampler.h
 * @brief The gateway's background metrics sampler: one sample every 2 s, kept for
 *        GET /api/metrics, the 24 h hashrate history and the display's 30 s means
 *
 * A dedicated task samples every kMetricsSampleIntervalMs regardless of clients, so the history has
 * no gaps while nobody is watching.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "gateway/gateway_metrics_history.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <cstddef>
#include <cstdint>

namespace PMMining
{
class MiningCoordinator;
}
namespace PMPool
{
class IPoolClient;
}

namespace PMGateway
{

class GatewayContext;

class GatewayMetricsSampler
{
  public:
    explicit GatewayMetricsSampler(const GatewayContext &context) : context_(context)
    {
    }
    GatewayMetricsSampler(const GatewayMetricsSampler &) = delete;
    GatewayMetricsSampler &operator=(const GatewayMetricsSampler &) = delete;

    /* PSRAM stack: the sample path (component getters, pool statistics, Wi-Fi RSSI,
     * PMBus/I2C telemetry, thermal and ASIC getters) makes no flash or NVS call, so the
     * stack never has to be readable with the cache disabled. Like every PSRAM stack,
     * this holds only while no interrupt is registered ESP_INTR_FLAG_IRAM
     * (PsramStackInvariantTests). The TCB and the mutex stay internal (~0.4 KB). */
    static constexpr uint32_t kMetricsTaskStackBytes = 4096U;
    static constexpr UBaseType_t kMetricsTaskPriority = 2U;
    static constexpr uint32_t kMetricsLockTimeoutMs = 1000U;

    /** Create the mutex and the "metrics_hist" task (once; a second call is a no-op). */
    esp_err_t start();

    /** Delete the task, never while it holds the lock. */
    void stop();

    /** GET /api/metrics. ESP_ERR_TIMEOUT when the lock is not free within 1 s. */
    esp_err_t buildMetricsJson(char **out_json) const;

    /** The 24 h per-minute history, oldest first (DeviceGateway::copyHashrateHistory). */
    esp_err_t copyHashrateHistory(HashrateHistoryPoint *out, size_t max_points, size_t *out_count,
                                  uint32_t *out_now_s) const;

    /**
     * @brief Hashrate for display: the sampler's 30 s mean, or the raw value as a fallback.
     *
     * Zero is passed straight through (stopped, or hashing gated off) instead of being
     * averaged down over 30 s. The raw value is also used before the first sample and if
     * the sampler stalls.
     */
    uint64_t averagedHashrateHs(const PMMining::MiningCoordinator *coordinator) const;

    /**
     * @brief Chip power for display: the sampler's 30 s mean of the primary VR, or @p raw_w.
     *
     * Same fallback rule as averagedHashrateHs(): the raw reading is used before the first
     * sample and if the sampler stalls.
     */
    float averagedPowerW(float raw_w) const;

  private:
    static void metricsSamplerTask(void *arg);
    MetricsSample collectMetricsSample();
    /// Pool TCP errors since the last sample (0 on the first, or after the client changed).
    void samplePoolErrors(MetricsSample *sample);

    /// PSRAM, like the rings (static: EXT_RAM_BSS_ATTR cannot attach to a member).
    static StackType_t metrics_task_stack_[kMetricsTaskStackBytes];

    const GatewayContext &context_;
    GatewayMetricsHistory history_;
    StaticTask_t metrics_task_storage_ = {};
    TaskHandle_t metrics_task_ = nullptr;
    // Serialises the rings between the sampler task and HTTP readers.
    StaticSemaphore_t metrics_mutex_storage_ = {};
    SemaphoreHandle_t metrics_mutex_ = nullptr;
    // Pool TCP errors are reported per sample: the client's count at the last sample.
    PMPool::IPoolClient *metrics_last_stratum_client_ = nullptr;
    uint32_t metrics_last_pool_tcp_error_count_ = 0U;
    bool metrics_has_pool_tcp_error_baseline_ = false;
};

} // namespace PMGateway
