// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_context.cpp
 * @brief The components the gateway reads, bound once by the composition root
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_context.h"
#include "gateway/gateway_extension.h"
#include "core/config_manager.h"
#include "pool/pool_nvs_keys.h"
#include "ota/ota_manager.h"
#include "pool/stratum_runtime.h"
#include "thermal/thermal_controller.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "voltage_regulator/vr_interface.h"
#include <cmath>
#include <cstdio>

namespace PMGateway
{

void GatewayContext::bind(const GatewayDeps &deps)
{
    deps_ = deps;
    deps_.asics = asics_;
    deps_.asic_count = 0U;
    for (size_t i = 0U; (deps.asics != nullptr) && (i < deps.asic_count) &&
                        (deps_.asic_count < (BoardConfig::kAsicConfigCount + 1U));
         i++)
    {
        if (deps.asics[i] != nullptr)
        {
            asics_[deps_.asic_count] = deps.asics[i];
            deps_.asic_count++;
        }
    }
    deps_.vrs = vrs_;
    deps_.vr_count = 0U;
    for (size_t i = 0U; (deps.vrs != nullptr) && (i < deps.vr_count) &&
                        (deps_.vr_count < (BoardConfig::kVRConfigCount + 1U));
         i++)
    {
        if (deps.vrs[i] != nullptr)
        {
            vrs_[deps_.vr_count] = deps.vrs[i];
            deps_.vr_count++;
        }
    }
}

PMPool::IPoolClient *GatewayContext::activePoolClient() const
{
    return (deps_.pool != nullptr) ? deps_.pool->activeClient() : nullptr;
}

PMPool::PoolRuntimeStatus GatewayContext::poolRuntimeStatus() const
{
    if (deps_.pool != nullptr)
    {
        return deps_.pool->status();
    }
    PMPool::PoolRuntimeStatus none = {};
    return none;
}

PMVoltageRegulator::IVoltageRegulator *GatewayContext::primaryTelemetryVr() const
{
    return PMVoltageRegulator::findPrimaryTelemetryVr(vrs_, deps_.vr_count);
}

PMVoltageRegulator::IVoltageRegulator *GatewayContext::primaryVoltageControlVr() const
{
    return PMVoltageRegulator::findPrimaryVoltageControlVr(vrs_, deps_.vr_count);
}

GatewayExtension &GatewayContext::extension() const
{
    static GatewayExtension none;
    return (extension_ != nullptr) ? *extension_ : none;
}

bool GatewayContext::otaEnabled() const
{
    const PMOta::OtaManager *ota = ota_;
    return (ota != nullptr) && ota->isEnabled();
}

PMVoltageRegulator::IVoltageRegulator *firstVoltageControlVr(const GatewayVrSpan &vrs)
{
    for (auto *vr : vrs)
    {
        if ((vr != nullptr) && vr->supportsVoltageControl())
        {
            return vr;
        }
    }
    return nullptr;
}

PMVoltageRegulator::IVoltageRegulator *findVrSwitchingFrequencyRange(const GatewayVrSpan &vrs,
                                                                     uint32_t *out_min_khz,
                                                                     uint32_t *out_max_khz)
{
    for (auto *vr : vrs)
    {
        if ((vr != nullptr) && vr->supportsVoltageControl() &&
            (vr->getSwitchingFrequencyRangeKHz(out_min_khz, out_max_khz) == ESP_OK))
        {
            return vr;
        }
    }
    return nullptr;
}

PMVoltageRegulator::IVoltageRegulator *findVrSlewRateRange(const GatewayVrSpan &vrs,
                                                           float *out_min_mv_per_us,
                                                           float *out_max_mv_per_us)
{
    for (auto *vr : vrs)
    {
        if ((vr != nullptr) && vr->supportsVoltageControl() &&
            (vr->getSlewRateRangeMvPerUs(out_min_mv_per_us, out_max_mv_per_us) == ESP_OK))
        {
            return vr;
        }
    }
    return nullptr;
}

bool boardHasVrTrimSupport(const GatewayContext &ctx)
{
    const PMVoltageRegulator::IVoltageRegulator *primary_vr = ctx.primaryVoltageControlVr();
    return primary_vr != nullptr && primary_vr->hasVoltageTrim();
}

bool boardHasVrFrequencySupport(const GatewayContext &ctx)
{
    const PMVoltageRegulator::IVoltageRegulator *primary_vr = ctx.primaryVoltageControlVr();
    return primary_vr != nullptr && primary_vr->hasSwitchingFrequencyControl();
}

bool boardHasVrSlewRateSupport(const GatewayContext &ctx)
{
    const PMVoltageRegulator::IVoltageRegulator *primary_vr = ctx.primaryVoltageControlVr();
    return primary_vr != nullptr && primary_vr->hasSlewRateControl();
}

float asicZoneTemperatureC(const PMThermal::ThermalController *thermal)
{
    if (thermal == nullptr)
    {
        return NAN;
    }
    return thermal->getZoneTemperature(PMThermal::ThermalController::kZoneAsic);
}

GatewayFanReadings readFans(const PMThermal::ThermalController &thermal, float *rpm_series,
                            size_t max_series)
{
    GatewayFanReadings readings = {NAN, 0U, NAN, 0U, 0U};
    float speed_sum = 0.0f;
    float rpm_sum = 0.0f;
    const size_t fan_count = thermal.getFanCount();
    for (size_t i = 0U; i < fan_count; i++)
    {
        const char *fan_name = nullptr;
        PMThermal::FanStatus fan_status = {};
        if (thermal.getFanStatus(i, &fan_name, &fan_status) != ESP_OK)
        {
            continue;
        }
        (void)fan_name;
        const bool has_rpm = fan_status.present && (fan_status.rpm > 0U);
        speed_sum += static_cast<float>(fan_status.speed_percent);
        readings.speed_count++;
        if (has_rpm)
        {
            rpm_sum += static_cast<float>(fan_status.rpm);
            readings.rpm_count++;
        }
        if ((rpm_series != nullptr) && (readings.series_count < max_series))
        {
            rpm_series[readings.series_count] = has_rpm ? static_cast<float>(fan_status.rpm) : NAN;
            readings.series_count++;
        }
    }
    if (readings.speed_count > 0U)
    {
        readings.speed_percent_mean = speed_sum / static_cast<float>(readings.speed_count);
    }
    if (readings.rpm_count > 0U)
    {
        readings.rpm_mean = rpm_sum / static_cast<float>(readings.rpm_count);
    }
    return readings;
}

void resolveActivePoolIdentity(const GatewayContext &ctx, char *out_url, size_t out_url_size,
                               char *out_username, size_t out_username_size)
{
    if (out_url == nullptr || out_username == nullptr || out_url_size == 0U ||
        out_username_size == 0U)
    {
        return;
    }

    out_url[0] = '\0';
    out_username[0] = '\0';

    const PMPool::PoolRuntimeStatus runtime = ctx.poolRuntimeStatus();
    if (runtime.published && (runtime.url[0] != '\0'))
    {
        std::snprintf(out_url, out_url_size, "%s", runtime.url);
        std::snprintf(out_username, out_username_size, "%s", runtime.username);
        return;
    }

    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    const char *default_url = "";
    const char *default_username = "";
    if (pool_cfg != nullptr)
    {
        if (pool_cfg->primary.url != nullptr)
        {
            default_url = pool_cfg->primary.url;
        }
        if (pool_cfg->primary.username != nullptr)
        {
            default_username = pool_cfg->primary.username;
        }
    }

    auto &cfg = PMCore::ConfigManager::instance();
    size_t url_len = out_url_size;
    size_t user_len = out_username_size;
    cfg.getString(PMPool::NVS_KEY_POOL_URL, out_url, &url_len, default_url);
    cfg.getString(PMPool::NVS_KEY_POOL_USER, out_username, &user_len, default_username);
}

} // namespace PMGateway
