// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file thermal_registry.h
 * @brief Thermal device registry: factories hand out typed facets
 *
 * A thermal device is one physical part that may carry a temperature-sensor
 * role, a fan role, or both (a combo chip such as the EMC2101). The factory
 * is the one place the concrete type is known, so it returns the facet
 * pointers right there - nobody downcasts afterwards.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/sensor_interface.h"
#include "thermal/fan_interface.h"
#include "core/component_registry.h"
#include "core/driver_registry.h"
#include "core/generated/board_config.h"

namespace PMThermal
{

/**
 * @brief The typed views of one created thermal device
 *
 * `component` is never null on success and is what lifecycle registration
 * takes. A null `sensor` or `fan` means the device does not serve that role
 * as configured - a fan-only EMC2101 must never be polled as a sensor (an
 * absent external diode reads invalid and trips a false fail-safe), which is
 * why the factory decides this, not the caller.
 */
struct ThermalDeviceFacets
{
    PMCore::IComponent *component = nullptr;
    ITemperatureSensor *sensor = nullptr;
    IFanController *fan = nullptr;

    bool operator==(const ThermalDeviceFacets &other) const
    {
        return component == other.component && sensor == other.sensor && fan == other.fan;
    }
};

/**
 * @brief One created thermal device and the zone its sensor serves
 *
 * What the composition roots keep after creation: the facets the factory handed out
 * and the board YAML zone of the sensor facet (nullptr for a fan-only device). Pointers
 * only, so an array of these stays zero-initialised.
 */
struct BoundThermalDevice
{
    ThermalDeviceFacets facets;
    const char *zone = nullptr;
};

struct ThermalRegistryTraits
{
    using Product = ThermalDeviceFacets;
    using Config = BoardConfig::ThermalDeviceConfig;
    static constexpr size_t kMaxFactories = 8U;
    static constexpr const char *kLogTag = "ThermalRegistry";
};

using ThermalRegistry = PMCore::DriverRegistry<ThermalRegistryTraits>;

using ThermalDeviceFactory = ThermalRegistry::Factory;

} // namespace PMThermal
