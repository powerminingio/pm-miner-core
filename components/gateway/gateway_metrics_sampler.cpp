// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_metrics_sampler.cpp
 * @brief The gateway's background metrics sampler (gateway_metrics_sampler.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_metrics_sampler.h"
#include "gateway/asic_temperature_resolver.h"
#include "gateway/gateway_context.h"
#include "asic/asic_interface.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mining/mining_coordinator.h"
#include "pool/stratum_runtime.h"
#include "thermal/thermal_controller.h"
#include "voltage_regulator/vr_interface.h"
#include "wifi/wifi_manager.h"
#include <cmath>

namespace PMGateway
{

namespace
{
const char *TAG = "DeviceGateway";

/// Mean output power over every regulator that reads one (and the primary's own), mean
/// temperature over those that read one.
void sampleVrs(const GatewayContext &ctx, MetricsSample *sample)
{
    const GatewayVrSpan vr_comps = ctx.vrs();
    const PMVoltageRegulator::IVoltageRegulator *primary_vr = ctx.primaryTelemetryVr();
    float vr_power_sum = 0.0f;
    float vr_temp_sum = 0.0f;
    uint32_t vr_power_count = 0U;
    uint32_t vr_temp_count = 0U;
    for (auto *vr : vr_comps)
    {
        if (vr == nullptr)
        {
            continue;
        }

        float power_w = vr->getOutputPower();
        if (std::isfinite(static_cast<double>(power_w)) && power_w >= 0.0f)
        {
            vr_power_sum += power_w;
            vr_power_count++;
            if (vr == primary_vr)
            {
                sample->primary_power_w = power_w;
            }
        }

        float temp_c = vr->getTemperature();
        if (std::isfinite(static_cast<double>(temp_c)) && temp_c > -100.0f)
        {
            vr_temp_sum += temp_c;
            vr_temp_count++;
        }
    }
    if (vr_power_count > 0U)
    {
        sample->power_w = vr_power_sum / static_cast<float>(vr_power_count);
    }
    if (vr_temp_count > 0U)
    {
        sample->vr_temp_c = vr_temp_sum / static_cast<float>(vr_temp_count);
    }
}

/// Mean fan duty and one rpm series per fan (NAN without a tach reading).
void sampleFans(const PMThermal::ThermalController &thermal, MetricsSample *sample)
{
    const GatewayFanReadings fans = readFans(thermal, sample->fan_rpms, kMetricsMaxFanSeries);
    sample->fan_series_count = static_cast<uint8_t>(fans.series_count);
    if (fans.speed_count > 0U)
    {
        sample->fan_percent = fans.speed_percent_mean;
    }
}

/// One temperature series per chip, across every ASIC driver, up to kMetricsMaxAsicSeries.
void sampleAsicTemps(const GatewayContext &ctx, const PMThermal::ThermalController *thermal,
                     MetricsSample *sample)
{
    const float asic_zone_temp_c = asicZoneTemperatureC(thermal);
    const GatewayAsicSpan asic_comps = ctx.asics();
    size_t asic_series_count = 0U;
    for (auto *asic : asic_comps)
    {
        if (asic == nullptr)
        {
            continue;
        }

        uint8_t chip_count = asic->getChipCount();
        for (uint8_t chip = 0U; chip < chip_count; chip++)
        {
            if (asic_series_count >= kMetricsMaxAsicSeries)
            {
                break;
            }

            // Guard matches every other consumer: >= 0 C only. The old > -100.0f bound let
            // the -1 "no on-die sensor" sentinel through, which drew a flat -1 C line in the
            // ASIC temperature history graph on BM13xx boards.
            float chip_temp_c = PMGateway::resolveAsicTemperatureC(asic, chip, asic_zone_temp_c);
            if (std::isfinite(static_cast<double>(chip_temp_c)) && chip_temp_c >= 0.0f)
            {
                sample->asic_temps_c[asic_series_count] = chip_temp_c;
            }
            asic_series_count++;
        }

        if (asic_series_count >= kMetricsMaxAsicSeries)
        {
            break;
        }
    }
    sample->asic_series_count = static_cast<uint8_t>(asic_series_count);
}
} // namespace

EXT_RAM_BSS_ATTR StackType_t
    GatewayMetricsSampler::metrics_task_stack_[GatewayMetricsSampler::kMetricsTaskStackBytes] = {};

void GatewayMetricsSampler::samplePoolErrors(MetricsSample *sample)
{
    PMPool::IPoolClient *stratum_client = context_.activePoolClient();
    if (stratum_client != metrics_last_stratum_client_)
    {
        metrics_last_stratum_client_ = stratum_client;
        metrics_has_pool_tcp_error_baseline_ = false;
    }
    if (stratum_client != nullptr)
    {
        PMPool::PoolStats stats = {};
        if (stratum_client->getStatistics(&stats) == ESP_OK)
        {
            if (metrics_has_pool_tcp_error_baseline_)
            {
                sample->pool_tcp_errors = static_cast<float>(stats.transport_error_count -
                                                             metrics_last_pool_tcp_error_count_);
            }
            else
            {
                sample->pool_tcp_errors = 0.0f;
                metrics_has_pool_tcp_error_baseline_ = true;
            }
            metrics_last_pool_tcp_error_count_ = stats.transport_error_count;
        }
        else
        {
            metrics_has_pool_tcp_error_baseline_ = false;
        }
    }
}

MetricsSample GatewayMetricsSampler::collectMetricsSample()
{
    const GatewayContext &ctx = context_;
    MetricsSample sample = {};
    sample.timestamp_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);
    sample.hashrate_realtime_hs = 0U;
    sample.pool_tcp_errors = NAN;
    sample.wifi_rssi_dbm = NAN;
    sample.power_w = NAN;
    sample.primary_power_w = NAN;
    sample.vr_temp_c = NAN;
    sample.fan_percent = NAN;
    sample.fan_series_count = 0U;
    sample.asic_series_count = 0U;
    for (size_t i = 0; i < kMetricsMaxFanSeries; i++)
    {
        sample.fan_rpms[i] = NAN;
    }
    for (size_t i = 0; i < kMetricsMaxAsicSeries; i++)
    {
        sample.asic_temps_c[i] = NAN;
    }

    auto *coordinator = ctx.mining();
    if (coordinator != nullptr)
    {
        sample.hashrate_realtime_hs = coordinator->getTotalHashrate();
    }

    samplePoolErrors(&sample);

    PMWifi::WiFiManager *wifi = ctx.wifi();
    if (wifi != nullptr && wifi->hasIP())
    {
        const int8_t rssi_dbm = wifi->getRSSI();
        if (rssi_dbm < 0)
        {
            sample.wifi_rssi_dbm = static_cast<float>(rssi_dbm);
        }
    }

    sampleVrs(ctx, &sample);

    auto *thermal = ctx.thermal();
    if (thermal != nullptr)
    {
        sampleFans(*thermal, &sample);
    }

    sampleAsicTemps(ctx, thermal, &sample);

    return sample;
}

void GatewayMetricsSampler::metricsSamplerTask(void *arg)
{
    GatewayMetricsSampler &self = *static_cast<GatewayMetricsSampler *>(arg);
    TickType_t last_wake = xTaskGetTickCount();

    while (true)
    {
        // Collected outside the lock: the VR getters may run a PMBus transaction,
        // and an HTTP reader should not wait on the bus.
        const MetricsSample sample = self.collectMetricsSample();
        if (xSemaphoreTake(self.metrics_mutex_, pdMS_TO_TICKS(kMetricsLockTimeoutMs)) == pdTRUE)
        {
            self.history_.pushSampleLocked(sample);
            (void)xSemaphoreGive(self.metrics_mutex_);
        }
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(GatewayMetricsHistory::kMetricsSampleIntervalMs));
    }
}

esp_err_t GatewayMetricsSampler::start()
{
    if (metrics_mutex_ == nullptr)
    {
        metrics_mutex_ = xSemaphoreCreateMutexStatic(&metrics_mutex_storage_);
    }
    if (metrics_task_ == nullptr)
    {
        metrics_task_ =
            xTaskCreateStatic(metricsSamplerTask, "metrics_hist", kMetricsTaskStackBytes, this,
                              kMetricsTaskPriority, metrics_task_stack_, &metrics_task_storage_);
        if (metrics_task_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create metrics sampler task");
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

void GatewayMetricsSampler::stop()
{
    if (metrics_task_ != nullptr)
    {
        // Never delete the sampler while it holds the lock.
        const bool locked = (xSemaphoreTake(metrics_mutex_, portMAX_DELAY) == pdTRUE);
        vTaskDelete(metrics_task_);
        metrics_task_ = nullptr;
        if (locked)
        {
            (void)xSemaphoreGive(metrics_mutex_);
        }
    }
}

esp_err_t GatewayMetricsSampler::buildMetricsJson(char **out_json) const
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    if (metrics_mutex_ == nullptr ||
        xSemaphoreTake(metrics_mutex_, pdMS_TO_TICKS(kMetricsLockTimeoutMs)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t err = history_.buildMetricsJsonLocked(out_json);
    (void)xSemaphoreGive(metrics_mutex_);
    return err;
}

esp_err_t GatewayMetricsSampler::copyHashrateHistory(HashrateHistoryPoint *out, size_t max_points,
                                                     size_t *out_count, uint32_t *out_now_s) const
{
    if (out == nullptr || out_count == nullptr || out_now_s == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0U;
    *out_now_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);

    if (metrics_mutex_ == nullptr ||
        xSemaphoreTake(metrics_mutex_, pdMS_TO_TICKS(kMetricsLockTimeoutMs)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    *out_count = history_.copyHashrateHistoryLocked(out, max_points);
    (void)xSemaphoreGive(metrics_mutex_);
    return ESP_OK;
}

uint64_t
GatewayMetricsSampler::averagedHashrateHs(const PMMining::MiningCoordinator *coordinator) const
{
    if (coordinator == nullptr)
    {
        return 0U;
    }

    return history_.displayHashrateHs(coordinator->getTotalHashrate());
}

float GatewayMetricsSampler::averagedPowerW(float raw_w) const
{
    return history_.displayPowerW(raw_w);
}

} // namespace PMGateway
