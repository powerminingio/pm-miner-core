// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file driver_bringup.cpp
 * @brief The board's drivers, created from BoardConfig through the driver registries
 *
 * Each function creates and registers; nothing here initialises, starts or wires a
 * driver into product policy.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "driver_bringup.h"
#include "core/config_manager.h"
#include "pm_hal/i2c_bus.h"
#include "pm_hal/uart_bus.h"
#include "pm_hal/gpio_manager.h"
#include "asic/asic_registry.h"
#include "asic/asic_chip_count.h"
#include "asic/asic_command_queue.h"
#include "voltage_regulator/vr_registry.h"
#include "voltage_regulator/vr_interface.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "power_domain/power_domain_registry.h"
#include "power_domain/power_domain_interface.h"
#include "power_domain/power_domain_nvs_keys.h"
#include "wifi/wifi_manager.h"
#include "bluetooth/setup_ble_service.h"
#include "ui_devices/input/gpio_button/gpio_button_input_device.h"
#include "ui_devices/display/display_registry.h"
#include "ui_devices/pixel_led/pixel_led_registry.h"
#include "ui_devices/ui_device_types.h"
#include "esp_log.h"

static const char *TAG = "DriverBringup";

namespace PMMain
{
namespace DriverBringup
{

namespace
{

// Internal RAM, not EXT_RAM_BSS_ATTR: PSRAM .bss is only zeroed, so the vtable
// pointer the compiler emits as initial data would be lost and the first virtual
// call would crash (tools/check_ext_ram_bss.py).
static PMDisplayUI::GpioButtonInputDevice s_button_inputs[kMaxPhysicalUiInputDevices];

static constexpr size_t K_MAX_ASIC_QUEUE_INSTANCES =
    static_cast<size_t>(PMAsic::AsicCommandQueue::kMaxInstances);

EXT_RAM_BSS_ATTR static std::array<std::optional<PMAsic::AsicCommandQueue>,
                                   K_MAX_ASIC_QUEUE_INSTANCES>
    s_asic_queue_pool;

const char *getVoltageRegulatorComponentType(const BoardConfig::VRConfig &vr_cfg)
{
    return PMVoltageRegulator::isHashEngineVrConfig(vr_cfg) ? "vr" : "vr_aux";
}

} // namespace

// ===== HAL =====

esp_err_t initializeHAL()
{
    ESP_LOGI(TAG, "Initializing HAL...");

    size_t bus_count = BoardConfig::getI2CBusCount();
    const BoardConfig::I2CBusConfig *buses = BoardConfig::getI2CBuses();

    for (size_t i = 0; i < bus_count; i++)
    {
        const auto &bus_cfg = buses[i];

        PMHAL::I2CBusConfig hal_cfg = {};
        hal_cfg.sda_pin = bus_cfg.sda_pin;
        hal_cfg.scl_pin = bus_cfg.scl_pin;
        hal_cfg.frequency = bus_cfg.frequency;
        hal_cfg.pullup_enable = bus_cfg.pullup_enable;
        hal_cfg.port = bus_cfg.port;

        auto &gpio = PMHAL::GPIOManager::instance();
        esp_err_t gpio_err = gpio.allocate(bus_cfg.sda_pin, PMHAL::GPIOUsage::I2C_SDA, bus_cfg.id);
        if (gpio_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to allocate SDA pin %d for %s: %s", bus_cfg.sda_pin, bus_cfg.id,
                     esp_err_to_name(gpio_err));
            return gpio_err;
        }
        gpio_err = gpio.allocate(bus_cfg.scl_pin, PMHAL::GPIOUsage::I2C_SCL, bus_cfg.id);
        if (gpio_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to allocate SCL pin %d for %s: %s", bus_cfg.scl_pin, bus_cfg.id,
                     esp_err_to_name(gpio_err));
            return gpio_err;
        }

        PMHAL::I2CBus *bus = PMHAL::I2CBus::create(bus_cfg.id, hal_cfg);
        if (bus == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create I2C bus: %s", bus_cfg.id);
            return ESP_FAIL;
        }
    }

    // UART buses
    size_t uart_bus_count = BoardConfig::getUartBusCount();
    const BoardConfig::UartBusConfig *uart_buses = BoardConfig::getUartBuses();

    for (size_t i = 0; i < uart_bus_count; i++)
    {
        const auto &uart_cfg = uart_buses[i];

        PMHAL::UartBusConfig hal_cfg = {};
        hal_cfg.tx_pin = uart_cfg.tx_pin;
        hal_cfg.rx_pin = uart_cfg.rx_pin;
        hal_cfg.invert_tx = uart_cfg.invert_tx;
        hal_cfg.invert_rx = uart_cfg.invert_rx;
        hal_cfg.baud_rate = uart_cfg.baud_rate;
        hal_cfg.port = uart_cfg.port;

        auto &gpio = PMHAL::GPIOManager::instance();
        gpio.allocate(uart_cfg.tx_pin, PMHAL::GPIOUsage::UART_TX, uart_cfg.id);
        gpio.allocate(uart_cfg.rx_pin, PMHAL::GPIOUsage::UART_RX, uart_cfg.id);

        PMHAL::UartBus *uart_bus = PMHAL::UartBus::create(uart_cfg.id, hal_cfg);
        if (uart_bus == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create UART bus: %s", uart_cfg.id);
            return ESP_FAIL;
        }
    }

    ESP_LOGI(TAG, "HAL initialized (%zu I2C buses, %zu UART buses)", bus_count, uart_bus_count);
    return ESP_OK;
}

// ===== Voltage Regulators =====

esp_err_t createVoltageRegulators(Lists *lists)
{
    ESP_LOGI(TAG, "Creating voltage regulators...");

    size_t vr_count = BoardConfig::getVRCount();
    const BoardConfig::VRConfig *vr_configs = BoardConfig::getVRConfigs();
    auto &registry = PMCore::ComponentRegistry::instance();

    for (size_t i = 0; i < vr_count; i++)
    {
        const auto &vr_cfg = vr_configs[i];
        const char *component_type = getVoltageRegulatorComponentType(vr_cfg);

        auto *driver =
            PMVoltageRegulator::VRRegistry::instance().createDriver(vr_cfg.platform, vr_cfg);

        if (driver == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create VR driver: %s/%s", vr_cfg.platform, vr_cfg.name);
            return ESP_FAIL;
        }

        esp_err_t reg_err =
            registry.registerComponent(component_type, driver);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register %s %s: %s", component_type, vr_cfg.name,
                     esp_err_to_name(reg_err));
            return reg_err;
        }

        if (PMVoltageRegulator::isHashEngineVrConfig(vr_cfg))
        {
            if (lists->hash_vr_count < (BoardConfig::kVRConfigCount + 1U))
            {
                lists->hash_vrs[lists->hash_vr_count] = driver;
                lists->hash_vr_count++;
            }
        }
        else
        {
            if (lists->aux_vr_count < (BoardConfig::kVRConfigCount + 1U))
            {
                lists->aux_vrs[lists->aux_vr_count] = driver;
                lists->aux_vr_count++;
            }
        }
    }

    ESP_LOGI(TAG, "Voltage regulators created (%zu)", vr_count);
    return ESP_OK;
}

esp_err_t createPowerDomains(Lists *lists)
{
    ESP_LOGI(TAG, "Creating power-domain components...");

    size_t count = BoardConfig::getPowerDomainCount();
    const BoardConfig::PowerDomainConfig *configs = BoardConfig::getPowerDomainConfigs();
    auto &registry = PMCore::ComponentRegistry::instance();
    auto &cfg_mgr = PMCore::ConfigManager::instance();

    for (size_t i = 0; i < count; i++)
    {
        const auto &cfg = configs[i];
        uint32_t requested_voltage_mv = cfg.requested_voltage_mv;
        uint32_t requested_current_ma = cfg.requested_current_ma;
        if (i == 0U)
        {
            cfg_mgr.getUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_VOLTAGE_MV, &requested_voltage_mv,
                              cfg.requested_voltage_mv);
            cfg_mgr.getUint32(PMPowerDomain::NVS_KEY_PD_REQUESTED_CURRENT_MA, &requested_current_ma,
                              cfg.requested_current_ma);
        }

        BoardConfig::PowerDomainConfig domain_cfg = cfg;
        domain_cfg.requested_voltage_mv = requested_voltage_mv;
        domain_cfg.requested_current_ma = requested_current_ma;

        auto *driver =
            PMPowerDomain::PowerDomainRegistry::instance().createDriver(cfg.platform, domain_cfg);
        if (driver == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create power-domain driver: %s/%s", cfg.platform, cfg.name);
            return ESP_FAIL;
        }

        esp_err_t reg_err =
            registry.registerComponent("power_domain", driver);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register power_domain %s: %s", cfg.name,
                     esp_err_to_name(reg_err));
            return reg_err;
        }
        if (lists->power_domain_count < (BoardConfig::kPowerDomainConfigCount + 1U))
        {
            lists->power_domains[lists->power_domain_count] = driver;
            lists->power_domain_count++;
        }
    }

    ESP_LOGI(TAG, "Power-domain components created (%zu)", count);
    return ESP_OK;
}

// ===== ASICs =====

esp_err_t createASICs(Lists *lists)
{
    ESP_LOGI(TAG, "Creating ASICs...");

    size_t asic_count = BoardConfig::getAsicCount();
    const BoardConfig::AsicConfig *asic_configs = BoardConfig::getAsicConfigs();
    auto &registry = PMCore::ComponentRegistry::instance();

    for (size_t i = 0; i < asic_count; i++)
    {
        const auto &asic_cfg = asic_configs[i];

        auto *driver = PMAsic::AsicRegistry::instance().createDriver(asic_cfg.platform, asic_cfg);

        if (driver == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create ASIC driver: %s/%s", asic_cfg.platform, asic_cfg.name);
            return ESP_FAIL;
        }

        // Wrap in command queue — all ASIC access is serialized through
        // a dedicated processor task, eliminating UART bus contention.
        auto *queue = emplaceInPool(s_asic_queue_pool, driver);
        if (queue == nullptr)
        {
            ESP_LOGE(TAG, "No free ASIC queue wrappers (max=%u)",
                     static_cast<unsigned int>(K_MAX_ASIC_QUEUE_INSTANCES));
            return ESP_ERR_NO_MEM;
        }
        esp_err_t reg_err =
            registry.registerComponent("asic", queue);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register ASIC %s: %s", asic_cfg.name,
                     esp_err_to_name(reg_err));
            return reg_err;
        }
        if (lists->asic_count < (BoardConfig::kAsicConfigCount + 1U))
        {
            lists->asics[lists->asic_count] = queue;
            lists->asic_count++;
        }
    }

    ESP_LOGI(TAG, "ASICs created (%zu)", asic_count);
    return ESP_OK;
}

/**
 * @brief Initialize ASICs that match a specific VR/ASIC power sequence
 *
 * Enables mixed-ASIC boards to honor each ASIC's sequencing contract rather than forcing a single
 * global sequence.
 */
esp_err_t initializeAsicsByPowerSequence(const PMCore::ComponentRegistry::ComponentList &asic_comps,
                                         PMAsic::PowerSequence sequence)
{
    for (auto *comp : asic_comps)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic == nullptr || asic->getPowerSequence() != sequence)
        {
            continue;
        }

        ESP_LOGI(TAG, "Initializing asic/%s (%s)", asic->getName(),
                 (sequence == PMAsic::PowerSequence::VR_AFTER_INIT) ? "VR_AFTER_INIT"
                                                                    : "VR_BEFORE_INIT");

        esp_err_t err = asic->initialize();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize asic/%s: %s", asic->getName(),
                     esp_err_to_name(err));
            return err;
        }
        (void)PMAsic::reportChipCountShortfall(*asic);
    }

    return ESP_OK;
}

/// Before the hash rail first comes up: chips park their control pins idle, so none powers up
/// hashing and drops that load when its initialize() moves the pin.
void prepareAsicPinsBeforePower(const PMCore::ComponentRegistry::ComponentList &asic_comps)
{
    for (auto *comp : asic_comps)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic == nullptr)
        {
            continue;
        }
        const esp_err_t err = asic->preparePinsBeforePower();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "asic/%s: pins not parked before power: %s", asic->getName(),
                     esp_err_to_name(err));
        }
    }
}

// ===== Thermal devices =====

/// One row per physical device; the sensor/fan pairing for combo chips is
/// joined at generate time (BoardConfig::ThermalDeviceConfig). The factory
/// decides which facets the device serves - a fan-only combo chip never
/// exposes its sensor facet. The sensor's board zone travels with the facets.
esp_err_t createThermalDevices(Lists *lists)
{
    auto &registry = PMCore::ComponentRegistry::instance();
    const size_t device_count = BoardConfig::getThermalDeviceCount();
    const BoardConfig::ThermalDeviceConfig *devices = BoardConfig::getThermalDeviceConfigs();
    for (size_t i = 0; i < device_count; i++)
    {
        const auto &device_cfg = devices[i];
        PMThermal::ThermalDeviceFacets facets =
            PMThermal::ThermalRegistry::instance().createDriver(device_cfg.platform, device_cfg);
        if (facets.component == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create thermal device '%s' in createThermalDevices",
                     device_cfg.platform);
            return ESP_ERR_NOT_SUPPORTED;
        }
        registry.registerComponent("thermal_sensor", facets.component);
        if (lists->thermal_device_count < (BoardConfig::kThermalDeviceConfigCount + 1U))
        {
            PMThermal::BoundThermalDevice &entry =
                lists->thermal_devices[lists->thermal_device_count];
            entry.facets = facets;
            entry.zone = ((facets.sensor != nullptr) && (device_cfg.sensor != nullptr))
                             ? device_cfg.sensor->zone
                             : nullptr;
            lists->thermal_device_count++;
        }
    }
    return ESP_OK;
}

// ===== Wi-Fi and Bluetooth =====

esp_err_t createWiFiManager(Lists *lists)
{
    ESP_LOGI(TAG, "Creating WiFi manager...");

    auto &registry = PMCore::ComponentRegistry::instance();

    static PMWifi::WiFiManager wifi_manager;
    esp_err_t reg_err =
        registry.registerComponent("wifi", &wifi_manager);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register WiFi manager: %s", esp_err_to_name(reg_err));
        return reg_err;
    }
    lists->wifi = &wifi_manager;

    ESP_LOGI(TAG, "WiFi manager created");
    return ESP_OK;
}

esp_err_t createBleService(Lists *lists)
{
    lists->ble = nullptr;
    const BoardConfig::BluetoothConfig *bt_cfg = BoardConfig::getBluetoothConfig();
    if ((bt_cfg == nullptr) || !bt_cfg->enabled)
    {
        ESP_LOGI(TAG, "BLE setup service disabled for this board");
        return ESP_OK;
    }

    auto &registry = PMCore::ComponentRegistry::instance();

    static PMBluetooth::SetupBleService setup_ble;
    esp_err_t reg_err = registry.registerComponent("bluetooth", &setup_ble);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register BLE setup service: %s", esp_err_to_name(reg_err));
        return reg_err;
    }
    // createWiFiManager() ran first; the service initializes later, after the Wi-Fi manager.
    setup_ble.bind(lists->wifi);
    lists->ble = &setup_ble;

    ESP_LOGI(TAG, "BLE setup service created");
    return ESP_OK;
}

// ===== Display =====

esp_err_t createDisplay(Lists *lists)
{
    ESP_LOGI(TAG, "Creating display components...");

    size_t display_count = BoardConfig::getDisplayCount();
    const BoardConfig::DisplayConfig *display_configs = BoardConfig::getDisplayConfigs();

    if (display_count == 0)
    {
        ESP_LOGI(TAG, "No display configured");
        return ESP_OK;
    }

    auto &registry = PMCore::ComponentRegistry::instance();

    for (size_t i = 0; i < display_count; i++)
    {
        const auto &disp_cfg = display_configs[i];

        auto *driver =
            PMDisplay::DisplayRegistry::instance().createDriver(disp_cfg.platform, disp_cfg);

        if (driver == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create display driver: %s/%s", disp_cfg.platform,
                     disp_cfg.name);
            return ESP_FAIL;
        }

        esp_err_t reg_err =
            registry.registerComponent("display", driver);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register display %s: %s", disp_cfg.name,
                     esp_err_to_name(reg_err));
            return reg_err;
        }
        if (lists->display_count < (BoardConfig::kDisplayConfigCount + 1U))
        {
            lists->displays[lists->display_count] = driver;
            lists->display_count++;
        }
    }

    ESP_LOGI(TAG, "Display components created (%zu)", display_count);
    return ESP_OK;
}

esp_err_t createPixelLedStrings(Lists *lists)
{
    ESP_LOGI(TAG, "Creating pixel LED components...");

    size_t string_count = BoardConfig::getPixelLedStringCount();
    const BoardConfig::PixelLedStringConfig *string_configs =
        BoardConfig::getPixelLedStringConfigs();
    if (string_count == 0U)
    {
        ESP_LOGI(TAG, "No pixel LED strings configured");
        return ESP_OK;
    }

    auto &registry = PMCore::ComponentRegistry::instance();
    for (size_t i = 0U; i < string_count; i++)
    {
        const auto &string_cfg = string_configs[i];
        auto *driver =
            PMPixelLed::PixelLedRegistry::instance().createDriver(string_cfg.platform, string_cfg);
        if (driver == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create pixel LED driver: %s/%s", string_cfg.platform,
                     string_cfg.name);
            return ESP_FAIL;
        }

        esp_err_t reg_err =
            registry.registerComponent("pixel_led", driver);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register pixel LED %s: %s", string_cfg.name,
                     esp_err_to_name(reg_err));
            return reg_err;
        }
        if (lists->pixel_led_count < PMPixelLed::kMaxPixelLedStrings)
        {
            lists->pixel_leds[lists->pixel_led_count] = driver;
            lists->pixel_led_count++;
        }
    }

    ESP_LOGI(TAG, "Pixel LED components created (%zu)", string_count);
    return ESP_OK;
}

// ===== Physical UI inputs =====

PMDisplayUI::GpioButtonInputDevice *buttonInputSlot(size_t index)
{
    if (index >= kMaxPhysicalUiInputDevices)
    {
        return nullptr;
    }
    return &s_button_inputs[index];
}

esp_err_t registerButtonInput(PMDisplayUI::GpioButtonInputDevice *device, Lists *lists)
{
    if (device == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t reg_err = PMCore::ComponentRegistry::instance().registerComponent(
        PMDisplayUI::PHYSICAL_UI_INPUT_COMPONENT_TYPE, device);
    if (reg_err != ESP_OK)
    {
        return reg_err;
    }
    if (lists->button_input_count < kMaxPhysicalUiInputDevices)
    {
        lists->button_inputs[lists->button_input_count] = device;
        lists->button_input_count++;
    }
    return ESP_OK;
}

} // namespace DriverBringup
} // namespace PMMain
