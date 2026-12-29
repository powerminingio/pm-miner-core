// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file temp_sensor_adapters.h
 * @brief Temperature sensor adapters for non-thermal components
 *
 * Wraps components that have built-in temperature sensors (e.g., voltage
 * regulators) as ITemperatureSensor so the ThermalController can monitor
 * them alongside dedicated thermal sensors.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/sensor_interface.h"
#include "core/component_registry.h"
#include "voltage_regulator/vr_interface.h"
#include "asic/asic_interface.h"
#include "esp_err.h"
#include <cmath>
#include <cstddef>

namespace PMMain
{

/**
 * @brief What both adapters share: a copied name and a lifecycle that does nothing
 *
 * The wrapped VR or ASIC is managed elsewhere, so initialize(), start() and stop()
 * succeed without acting. Subclasses answer isRunning(), getTemperature() and
 * isValid() from what they wrap.
 */
class PassiveTempSensorAdapter : public PMCore::IComponent, public PMThermal::ITemperatureSensor
{
  public:
    static constexpr size_t NAME_CAPACITY = 32U;

    // ===== IComponent (passive) and the shared getName() =====

    const char *getName() const final;
    esp_err_t initialize() final;
    esp_err_t start() final;
    esp_err_t stop() final;

  protected:
    /// @param name Copied (truncated to NAME_CAPACITY - 1); nullptr gives ""
    explicit PassiveTempSensorAdapter(const char *name);

  private:
    char name_[NAME_CAPACITY];
};

/**
 * @brief Adapter: expose a VR's internal temperature as ITemperatureSensor
 *
 * The ThermalController polls all registered ITemperatureSensor objects.
 * This adapter lets it also monitor VR die temperature without the VR
 * driver needing to know about the thermal subsystem.
 *
 * Lifecycle is passive — the adapter does not own or manage the VR.
 * The VR must outlive the adapter.
 */
class VRTempAdapter : public PassiveTempSensorAdapter
{
  public:
    /**
     * @brief Construct adapter
     *
     * @param name Display name (e.g., "vr_temp_tps546")
     * @param vr   Pointer to voltage regulator (not owned)
     */
    VRTempAdapter(const char *name, PMVoltageRegulator::IVoltageRegulator *vr);

    /// The VR is running.
    bool isRunning() const override;

    // ===== ITemperatureSensor =====

    float getTemperature() const override;
    bool isValid() const override;

  private:
    PMVoltageRegulator::IVoltageRegulator *vr_;
};

/**
 * @brief Adapter: expose an ASIC's on-die temperature as ITemperatureSensor
 *
 * This adapter lets ThermalController monitor the die temperature of an ASIC with a built-in sensor
 * without the ASIC driver needing to know about the thermal subsystem.
 *
 * Returns the maximum temperature across all chips on the chain.
 * Lifecycle is passive — the adapter does not own or manage the ASIC.
 * The ASIC must outlive the adapter.
 */
class AsicTempAdapter : public PassiveTempSensorAdapter
{
  public:
    /**
     * @brief Construct adapter
     *
     * @param name Display name (e.g., "asic_temp_a3197")
     * @param asic Pointer to ASIC driver (not owned)
     */
    AsicTempAdapter(const char *name, PMAsic::IAsicDriver *asic);

    /// The ASIC driver is running.
    bool isRunning() const override;

    // ===== ITemperatureSensor =====

    float getTemperature() const override;
    bool isValid() const override;

  private:
    PMAsic::IAsicDriver *asic_;
};

} // namespace PMMain
