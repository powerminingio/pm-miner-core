// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_interface.h
 * @brief Fan Controller Interface
 *
 * Abstract interface that all fan controller drivers must implement.
 * Provides standardized access to fan speed control and tachometer
 * readback for cooling management.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstdint>

namespace PMThermal
{

/**
 * @brief Fan status information
 */
struct FanStatus
{
    uint8_t speed_percent; ///< Current fan speed (0-100%)
    uint16_t rpm;          ///< Measured fan RPM (from tachometer)
    bool stalled;          ///< Fan stall detected (RPM below minimum)
    bool present;          ///< Fan detected (tachometer signal present)
    bool has_tach = true;  ///< A tach line is wired; false: rpm, stalled and present mean nothing
};

/**
 * @brief Fan Controller Interface
 *
 * Pure capability facet: a device class additionally inherits
 * PMCore::IComponent for lifecycle, and the factory hands out the facet
 * pointers at creation time (ThermalDeviceFacets), so nothing ever downcasts.
 */
class IFanController
{
  public:
    virtual ~IFanController() = default;

    /**
     * @brief Display name for logs and telemetry
     *
     * A device that also implements IComponent satisfies this and
     * IComponent::getName() with one override.
     */
    virtual const char *getName() const = 0;

    // ===== Speed Control =====

    /**
     * @brief Set fan speed
     *
     * Sets the fan speed as a percentage of maximum (every fan is driven directly;
     * no driver runs a chip's own temperature-to-speed table).
     *
     * @param speed_percent Fan speed (0-100%)
     * @return ESP_OK on success, ESP_ERR_INVALID_ARG if out of range
     */
    virtual esp_err_t setSpeed(uint8_t speed_percent) = 0;

    /**
     * @brief Get the fan's own name
     *
     * Defaults to the component name, which is right for every driver that represents a
     * single fan. A combo part that also implements ITemperatureSensor registers under the
     * temperature sensor's name, so it overrides this to report the name the board gave
     * the fan instead -- otherwise fan telemetry is labelled with the sensor's name.
     *
     * @return Fan name, never null
     */
    virtual const char *getFanName() const
    {
        return getName();
    }

    // ===== Status =====

    /**
     * @brief Get full fan status
     *
     * @param status Output fan status structure
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t getStatus(FanStatus *status) const = 0;
};

} // namespace PMThermal
