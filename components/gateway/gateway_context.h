// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_context.h
 * @brief The components the gateway reads, bound once by the composition root
 *
 * DeviceGateway owns one GatewayContext and hands a reference to each part it
 * owns (metrics sampler, status and config JSON, config validator and applier,
 * display status builder), so none of them reaches a file-level global.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/generated/board_config.h"
#include <cstddef>
#include <cstdint>

namespace PMAsic
{
class IAsicDriver;
}
namespace PMMining
{
class MiningCoordinator;
}
namespace PMThermal
{
class ThermalController;
}
namespace PMVoltageRegulator
{
class IVoltageRegulator;
}
namespace PMWifi
{
class WiFiManager;
}
namespace PMPool
{
class PoolRuntime;
class IPoolClient;
struct PoolRuntimeStatus;
} // namespace PMPool
namespace PMOta
{
class OtaManager;
}

namespace PMGateway
{

class GatewayExtension;

/**
 * @brief The components the gateway reads, injected by the composition root
 *
 * system_init calls DeviceGateway::bind() once after creating everything and
 * before the gateway initializes; the gateway then reads these typed pointers
 * instead of looking components up by string in the ComponentRegistry.
 * Nullable entries are boards without that part. The arrays are copied.
 */
struct GatewayDeps
{
    PMMining::MiningCoordinator *mining = nullptr;
    PMThermal::ThermalController *thermal = nullptr;
    PMWifi::WiFiManager *wifi = nullptr;
    const PMPool::PoolRuntime *pool = nullptr; ///< active pool client + supervisor state
    PMAsic::IAsicDriver *const *asics = nullptr;
    size_t asic_count = 0U;
    PMVoltageRegulator::IVoltageRegulator *const *vrs = nullptr; ///< hash-engine role
    size_t vr_count = 0U;
};

/// Typed view over one of the bound component arrays, so call sites iterate it without casts.
template <typename T> class GatewayComponentSpan
{
  public:
    GatewayComponentSpan(T *const *items, size_t count) : items_(items), count_(count)
    {
    }
    T *const *begin() const
    {
        return items_;
    }
    T *const *end() const
    {
        return items_ + count_;
    }
    bool empty() const
    {
        return count_ == 0U;
    }
    size_t size() const
    {
        return count_;
    }
    T *operator[](size_t index) const
    {
        return items_[index];
    }

  private:
    T *const *items_;
    size_t count_;
};

using GatewayAsicSpan = GatewayComponentSpan<PMAsic::IAsicDriver>;
using GatewayVrSpan = GatewayComponentSpan<PMVoltageRegulator::IVoltageRegulator>;

/**
 * @brief The bound components and the questions asked of them
 *
 * Holds one GatewayDeps (the single pointers as given) plus its own copies of the
 * ASIC and VR arrays, which deps_.asics / deps_.vrs point at once bound. Not
 * copyable: those two pointers refer into the object itself.
 */
class GatewayContext
{
  public:
    GatewayContext() = default;
    GatewayContext(const GatewayContext &) = delete;
    GatewayContext &operator=(const GatewayContext &) = delete;

    /** Copy @p deps; the ASIC and VR lists keep their non-null entries, up to capacity. */
    void bind(const GatewayDeps &deps);

    /** The OTA manager (bound where the gateway is created, before bind()). */
    void bindOta(PMOta::OtaManager *ota)
    {
        ota_ = ota;
    }

    /** What the product adds (bound where the gateway is created); nullptr: nothing. */
    void bindExtension(GatewayExtension *extension)
    {
        extension_ = extension;
    }
    /** The bound extension, or one that adds nothing. */
    GatewayExtension &extension() const;

    PMMining::MiningCoordinator *mining() const
    {
        return deps_.mining;
    }
    PMThermal::ThermalController *thermal() const
    {
        return deps_.thermal;
    }
    PMWifi::WiFiManager *wifi() const
    {
        return deps_.wifi;
    }
    PMOta::OtaManager *ota() const
    {
        return ota_;
    }
    GatewayAsicSpan asics() const
    {
        return GatewayAsicSpan(asics_, deps_.asic_count);
    }
    GatewayVrSpan vrs() const
    {
        return GatewayVrSpan(vrs_, deps_.vr_count);
    }

    /// The pool client driving the miner; nullptr before bind() or with no session.
    PMPool::IPoolClient *activePoolClient() const;
    /// The supervisor's last published state; `published` is false before bind().
    PMPool::PoolRuntimeStatus poolRuntimeStatus() const;
    PMVoltageRegulator::IVoltageRegulator *primaryTelemetryVr() const;
    PMVoltageRegulator::IVoltageRegulator *primaryVoltageControlVr() const;
    bool otaEnabled() const;

  private:
    GatewayDeps deps_ = {};
    PMAsic::IAsicDriver *asics_[BoardConfig::kAsicConfigCount + 1U] = {};
    PMVoltageRegulator::IVoltageRegulator *vrs_[BoardConfig::kVRConfigCount + 1U] = {};
    PMOta::OtaManager *ota_ = nullptr; ///< bindOta(), not bind()
    GatewayExtension *extension_ = nullptr;
};

/// Board capabilities from the generated board table (status and config availability).
inline bool boardHasPoolSupport()
{
    return BoardConfig::getPoolConfig() != nullptr;
}

inline bool boardHasWifiSupport()
{
    return BoardConfig::getWiFiConfig() != nullptr;
}

inline bool boardHasAsicSupport()
{
    return BoardConfig::getAsicCount() > 0U;
}

inline bool boardHasVrSupport()
{
    return BoardConfig::getVRCount() > 0U;
}

inline bool boardHasPowerDomainSupport()
{
    return BoardConfig::getPowerDomainCount() > 0U;
}

inline bool boardHasFanSupport()
{
    return BoardConfig::getFanCount() > 0U;
}

inline bool boardHasThermalThresholdSupport()
{
    return BoardConfig::getThermalZoneThresholdCount() > 0U;
}

/// The first regulator in @p vrs with voltage control; nullptr when none has it.
PMVoltageRegulator::IVoltageRegulator *firstVoltageControlVr(const GatewayVrSpan &vrs);

/// The first voltage-control regulator in @p vrs that reports a switching-frequency range,
/// with that range. nullptr, outputs untouched, when none does.
PMVoltageRegulator::IVoltageRegulator *findVrSwitchingFrequencyRange(const GatewayVrSpan &vrs,
                                                                     uint32_t *out_min_khz,
                                                                     uint32_t *out_max_khz);

/// The same for the slew-rate range (mV/us).
PMVoltageRegulator::IVoltageRegulator *findVrSlewRateRange(const GatewayVrSpan &vrs,
                                                           float *out_min_mv_per_us,
                                                           float *out_max_mv_per_us);

/// What the primary voltage-control regulator can do (its driver's own answer).
bool boardHasVrTrimSupport(const GatewayContext &ctx);
bool boardHasVrFrequencySupport(const GatewayContext &ctx);
bool boardHasVrSlewRateSupport(const GatewayContext &ctx);

/**
 * @brief ASIC-zone temperature, or NAN when there is no thermal controller
 *
 * The zone value is the max across every sensor bound to it, so it covers on-die adapters
 * and external sensors alike. Kept here rather than in asic_temperature_resolver.h so that
 * header stays free of the thermal dependency and remains usable from the C++17 host-test
 * suite.
 */
float asicZoneTemperatureC(const PMThermal::ThermalController *thermal);

/// The fans of one readFans() pass.
struct GatewayFanReadings
{
    float speed_percent_mean; ///< mean PWM duty of the fans that answered; NAN when none did
    uint32_t speed_count;     ///< fans that answered
    float rpm_mean;           ///< mean tach speed of the fans that report one; NAN when none
    uint32_t rpm_count;       ///< fans that answered with present and rpm > 0
    size_t series_count;      ///< entries written to the rpm series
};

/**
 * @brief Read every fan in order: mean duty, mean tach speed and an optional rpm series
 *
 * The first @p max_series fans that answer also get one @p rpm_series entry each: the rpm, or NAN
 * when the fan reports none (absent or 0). The display status and the metrics sampler both average
 * fans this way.
 */
GatewayFanReadings readFans(const PMThermal::ThermalController &thermal, float *rpm_series,
                            size_t max_series);

/// J/TH from @p power_w and @p hashrate_hs; false, @p out_j_th untouched, at 0 H/s.
inline bool efficiencyJth(double power_w, uint64_t hashrate_hs, double *out_j_th)
{
    if (hashrate_hs == 0U)
    {
        return false;
    }
    const double hashrate_ths = static_cast<double>(hashrate_hs) / 1.0e12;
    if (!(hashrate_ths > 0.0))
    {
        return false;
    }
    *out_j_th = power_w / hashrate_ths;
    return true;
}

/**
 * @brief URL and login of the pool in use (or being tried)
 *
 * Comes from the pool supervisor, so it names the fallback while the miner is
 * on it. Before the supervisor has published anything, the configured primary.
 */
void resolveActivePoolIdentity(const GatewayContext &ctx, char *out_url, size_t out_url_size,
                               char *out_username, size_t out_username_size);

} // namespace PMGateway
