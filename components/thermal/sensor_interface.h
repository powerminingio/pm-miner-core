// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sensor_interface.h
 * @brief Temperature Sensor Interface
 *
 * Abstract interface that all temperature sensor drivers must implement.
 * Provides standardized access to temperature sensors used in Bitcoin
 * mining hardware for thermal monitoring and protection.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstdint>

namespace PMThermal
{

/**
 * @brief Temperature Sensor Interface
 *
 * Pure capability facet: a device class additionally inherits
 * PMCore::IComponent for lifecycle, and the factory hands out the facet
 * pointers at creation time (ThermalDeviceFacets), so nothing ever downcasts.
 * The old virtual IComponent base made static_cast through the facet
 * impossible and forced concrete-pointer wiring in system_init.
 */
class ITemperatureSensor
{
  public:
    virtual ~ITemperatureSensor() = default;

    /**
     * @brief Display name for logs and telemetry
     *
     * A device that also implements IComponent satisfies this and
     * IComponent::getName() with one override.
     */
    virtual const char *getName() const = 0;

    /**
     * @brief Whether the device is started and may be polled
     *
     * The controller skips reading a sensor that is not running. Like
     * getName(), one override on a device class satisfies this and
     * IComponent::isRunning().
     */
    virtual bool isRunning() const = 0;

    // ===== Temperature Reading =====

    /**
     * @brief Get current temperature
     *
     * Reads the most recent temperature value from the sensor.
     * May return a cached value depending on the update interval.
     *
     * @return Temperature in degrees Celsius, NAN on error
     */
    virtual float getTemperature() const = 0;

    // ===== Status =====

    /**
     * @brief Check if sensor is reporting valid data
     *
     * @return true if temperature reading is valid
     */
    virtual bool isValid() const = 0;
};

} // namespace PMThermal
