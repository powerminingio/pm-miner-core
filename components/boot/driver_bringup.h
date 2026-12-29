// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file driver_bringup.h
 * @brief The board's drivers, created from BoardConfig through the driver registries
 *
 * The one place that turns the generated board configuration into driver instances
 * and registers them with the ComponentRegistry. Both composition roots use it: the
 * normal boot (`systemInit()`) and one that replaces it (`bootOverride()`).
 * It creates and registers only; initialising, starting and wiring the drivers into
 * product policy (DVFS, the supervisor, the input router, the gateway) is each root's
 * own business.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "asic/asic_interface.h"
#include "thermal/thermal_registry.h"
#include "ui_devices/input/button_input_router.h"
#include "ui_devices/pixel_led/pixel_led_interface.h"
#include "esp_err.h"
#include <array>
#include <cstddef>
#include <optional>
#include <utility>

namespace PMVoltageRegulator
{
class IVoltageRegulator;
}
namespace PMPowerDomain
{
class IPowerDomain;
}
namespace PMDisplay
{
class IDisplayDriver;
}
namespace PMDisplayUI
{
class GpioButtonInputDevice;
}
namespace PMWifi
{
class WiFiManager;
}
namespace PMBluetooth
{
class SetupBleService;
}

namespace PMMain
{

/// Construct @p T in the first free slot of a fixed pool; nullptr when the pool is full.
template <typename T, size_t N, typename... Args>
T *emplaceInPool(std::array<std::optional<T>, N> &pool, Args &&... args)
{
    for (auto &slot : pool)
    {
        if (!slot.has_value())
        {
            slot.emplace(std::forward<Args>(args)...);
            return &slot.value();
        }
    }
    return nullptr;
}

namespace DriverBringup
{

/// Button slots (the router's binding table).
static constexpr size_t kMaxPhysicalUiInputDevices = PMDisplayUI::ButtonInputRouter::kMaxInputs;

/**
 * @brief Everything created, as typed pointers in board order, for the root that asked
 *
 * Pointers and counts only, so a root may keep it in PSRAM .bss (all-zero constant
 * initialisation stays NOBITS). +1 on the generated capacities: a board may declare none
 * of a kind, and an array must not be empty. ASICs are the AsicCommandQueue wrappers
 * (the registry never holds the raw driver). nullptr for a part the board does not have.
 */
struct Lists
{
    PMPowerDomain::IPowerDomain *power_domains[BoardConfig::kPowerDomainConfigCount + 1U];
    size_t power_domain_count;
    /// Hash-engine regulators (type "vr").
    PMVoltageRegulator::IVoltageRegulator *hash_vrs[BoardConfig::kVRConfigCount + 1U];
    size_t hash_vr_count;
    /// Auxiliary regulators (type "vr_aux").
    PMVoltageRegulator::IVoltageRegulator *aux_vrs[BoardConfig::kVRConfigCount + 1U];
    size_t aux_vr_count;
    PMAsic::IAsicDriver *asics[BoardConfig::kAsicConfigCount + 1U];
    size_t asic_count;
    PMThermal::BoundThermalDevice thermal_devices[BoardConfig::kThermalDeviceConfigCount + 1U];
    size_t thermal_device_count;
    PMDisplay::IDisplayDriver *displays[BoardConfig::kDisplayConfigCount + 1U];
    size_t display_count;
    PMPixelLed::IPixelLedDriver *pixel_leds[PMPixelLed::kMaxPixelLedStrings];
    size_t pixel_led_count;
    PMDisplayUI::GpioButtonInputDevice *button_inputs[kMaxPhysicalUiInputDevices];
    size_t button_input_count;
    PMWifi::WiFiManager *wifi;
    PMBluetooth::SetupBleService *ble; ///< nullptr when the board disables Bluetooth
};

/// The I2C and UART buses from the board YAML, with their GPIO allocations.
esp_err_t initializeHAL();

/// USB-PD sinks, registered as "power_domain"; the first takes the persisted request.
esp_err_t createPowerDomains(Lists *lists);
/// Every regulator, registered as "vr" (hash engine) or "vr_aux" by its role.
esp_err_t createVoltageRegulators(Lists *lists);
/// Every chip, wrapped in its AsicCommandQueue and registered as "asic".
esp_err_t createASICs(Lists *lists);
/// Every thermal device as its facets plus the sensor's zone, registered as "thermal_sensor".
esp_err_t createThermalDevices(Lists *lists);
/// Every display, registered as "display".
esp_err_t createDisplay(Lists *lists);
/// Every pixel LED string, registered as "pixel_led".
esp_err_t createPixelLedStrings(Lists *lists);
/// The Wi-Fi manager, registered as "wifi".
esp_err_t createWiFiManager(Lists *lists);
/// The BLE setup service, registered as "bluetooth" and bound to the Wi-Fi manager
/// (createWiFiManager() first). ESP_OK with lists->ble == nullptr when the board disables it.
esp_err_t createBleService(Lists *lists);

/// The unconfigured button device for slot @p index; nullptr past kMaxPhysicalUiInputDevices.
/// The caller configures it (the input router, or its own press handler), then registers it.
PMDisplayUI::GpioButtonInputDevice *buttonInputSlot(size_t index);
/// Registers a configured button as "physical_ui_input".
esp_err_t registerButtonInput(PMDisplayUI::GpioButtonInputDevice *device, Lists *lists);

/// Initialize the chips whose power-sequencing contract is @p sequence.
esp_err_t initializeAsicsByPowerSequence(const PMCore::ComponentRegistry::ComponentList &asic_comps,
                                         PMAsic::PowerSequence sequence);
/// Before the hash rail first comes up: every chip parks its control pins idle.
void prepareAsicPinsBeforePower(const PMCore::ComponentRegistry::ComponentList &asic_comps);

} // namespace DriverBringup

} // namespace PMMain
