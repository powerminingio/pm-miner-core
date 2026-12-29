// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file system_init.cpp
 * @brief System Initialization implementation
 *
 * Initializes all hardware and software components in deterministic
 * dependency order:
 *   1. Config → 2. HAL → 3. Create components → 4. Init+Start → 5. Self-Test
 *
 * Pool/Stratum connection is deferred until network connectivity is up.
 * A global connectivity notifier propagates network/pool transitions to
 * consumers that pause/reset/resume network-dependent logic.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "system_init.h"
#include "boot/driver_bringup.h"
#include "boot/optional_bringup.h"
#include "boot/product_module.h"
#include "core/generated/board_config.h"
#include "core/component_registry.h"
#include "core/connectivity_notifier.h"
#include "core/boot_record.h"
#include "core/frequency_governor.h"
#include "voltage_regulator/vr_supervision_policy.h"
#include "core/config_manager.h"
#include "core/factory_reset.h"
#include "core/fault_actions.h"
#include "core/fault_injection.h"
#include "core/fault_registry.h"
#include "core/power_hold_policy.h"
#include "core/power_sample_filter.h"
#include "gateway/timezone_service.h"
#include "gateway/timezone_service_parse.h"
#include "core/input_validation.h"
#include "core/mining_mode_settings.h"
#include "helpers/memory/heap_caps_helper.h"
#include "asic/asic_interface.h"
#include "asic/asic_command_queue.h"
#include "voltage_regulator/vr_interface.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "power_domain/power_domain_interface.h"
#include "supervision/power_supervisor.h"
#include "thermal/thermal_registry.h"
#include "thermal/thermal_controller.h"
#include "thermal/thermal_settings.h"
#include "mining/mining_coordinator.h"
#include "mining/dvfs_controller.h"
#include "wifi/wifi_manager.h"
#include "wifi/wifi_nvs_keys.h"
#include "gateway/device_gateway.h"
#include "ui_devices/input/gpio_button/gpio_button_input_device.h"
#include "ui_devices/input/button_input_router.h"
#include "ui_devices/ui_device_types.h"
#include "http_api/http_server.h"
#include "ota/ota_manager.h"
#include "logging/tcp_log_mirror.h"
#include "pool/pool_controller.h"
#include "pool/pool_transport.h"
#include "pool/work_queue.h"
#include "temp_sensor_adapters.h"
#include "self_test.h"
#include "task_manager.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <cmath>
#include <cctype>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

#include <utility>

static const char *TAG = "SystemInit";
EXT_RAM_BSS_ATTR static PMDisplayUI::ButtonInputRouter s_button_router;

static bool equalsIgnoreCase(const char *left, const char *right)
{
    if (left == nullptr || right == nullptr)
    {
        return false;
    }

    while (*left != '\0' && *right != '\0')
    {
        const unsigned char lch = static_cast<unsigned char>(*left);
        const unsigned char rch = static_cast<unsigned char>(*right);
        if (std::tolower(lch) != std::tolower(rch))
        {
            return false;
        }
        left++;
        right++;
    }
    return (*left == '\0') && (*right == '\0');
}

static esp_log_level_t parseLogLevel(const char *level_name)
{
    if (equalsIgnoreCase(level_name, "NONE"))
    {
        return ESP_LOG_NONE;
    }
    if (equalsIgnoreCase(level_name, "ERROR"))
    {
        return ESP_LOG_ERROR;
    }
    if (equalsIgnoreCase(level_name, "WARN"))
    {
        return ESP_LOG_WARN;
    }
    if (equalsIgnoreCase(level_name, "INFO"))
    {
        return ESP_LOG_INFO;
    }
    if (equalsIgnoreCase(level_name, "DEBUG"))
    {
        return ESP_LOG_DEBUG;
    }
    if (equalsIgnoreCase(level_name, "VERBOSE"))
    {
        return ESP_LOG_VERBOSE;
    }
    return ESP_LOG_INFO;
}

static void applyBoardLogPolicy()
{
    const BoardConfig::LoggingConfig *logging_cfg = BoardConfig::getLoggingConfig();
    esp_log_level_t global_level = ESP_LOG_INFO;
    if (logging_cfg != nullptr)
    {
        global_level = parseLogLevel(logging_cfg->level);
    }

    // No per-driver overrides: the compile-time maximum equals this level, so a tag
    // raised above it would print nothing. Driver DEBUG needs logging.level: DEBUG.
    esp_log_level_set("*", global_level);

    // ESP-IDF prints "Certificate validated" at INFO on every HTTPS fetch.
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
}

extern "C" void *cjsonMallocExternal(size_t size)
{
    return PMHelpers::heapCapsMallocPreferExternal(size, false);
}

extern "C" void cjsonFreeExternal(void *ptr)
{
    // heap_caps allocations are released through the ordinary free(), which
    // dispatches on the region the pointer belongs to.
    free(ptr);
}

/**
 * @brief Build every JSON document in PSRAM instead of internal DRAM.
 *
 * cJSON allocates with plain malloc(), and CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL makes every
 * allocation below its threshold *prefer internal DRAM*. A single /api/gateway response is ~7.4 KB
 * of print buffer on top of several hundred ~64-byte tree nodes, so each in-flight request would
 * camp on the scarcest pool on the board.
 *
 * A few concurrent /api/gateway pollers would then use up internal DRAM. Wi-Fi's allocations
 * request MALLOC_CAP_INTERNAL and have no external fallback, so they are what fails first: "wifi:m
 * f null", then ESP_ERROR_CHECK inside phy_track_pll_init and an abort.
 *
 * cJSON only ever backs HTTP request/response bodies here (gateway, web UI,
 * timezone and BTC parsing). Nothing DMA-facing, ISR-facing, or accessed while
 * the flash cache is disabled goes through it, so PSRAM is safe.
 *
 * Note cJSON disables its realloc path whenever custom hooks are installed, so
 * the print buffer grows by allocate/copy/deallocate instead. That costs a copy
 * per growth step on a path that is not hot, and it keeps both buffers external.
 */
static void routeCjsonToExternalRam()
{
    if (!PMHelpers::hasExternalRam())
    {
        ESP_LOGW(TAG, "No PSRAM: JSON stays in internal DRAM");
        return;
    }

    cJSON_Hooks hooks = {};
    hooks.malloc_fn = &cjsonMallocExternal;
    hooks.free_fn = &cjsonFreeExternal;
    cJSON_InitHooks(&hooks);
    ESP_LOGI(TAG, "JSON allocations routed to PSRAM");
}

static PMCore::ComponentRegistry::ComponentList
getAllVoltageRegulatorComponents(PMCore::ComponentRegistry &registry)
{
    PMCore::ComponentRegistry::ComponentList vr_components = registry.getComponentsByType("vr");
    auto aux_components = registry.getComponentsByType("vr_aux");
    for (auto *component : aux_components)
    {
        if (!vr_components.pushBack(component))
        {
            ESP_LOGE(TAG, "Voltage regulator component list full: kComponentRegistryMaxEntries=%zu",
                     BoardConfig::kComponentRegistryMaxEntries);
            break;
        }
    }
    return vr_components;
}

// ===== Collaborators of the run-time paths below, resolved once at boot =====
// Each is set where its component is created and registered (createMining(),
// createWiFi(), createGateway(); the driver lists come from
// DriverBringup), so nothing in this file looks a
// component up after boot. nullptr (or empty) until then, as the registry
// lookups they replace found nothing before registration.
EXT_RAM_BSS_ATTR static PMMining::MiningCoordinator *s_mining_coordinator;
EXT_RAM_BSS_ATTR static PMWifi::WiFiManager *s_wifi_manager;
EXT_RAM_BSS_ATTR static PMGateway::DeviceGateway *s_device_gateway;
/// The drivers DriverBringup created (Phase 2 HAL, Phase 2b power domains, Phase 3), as
/// typed lists in board order: displays, pixel LED strings, inputs, Wi-Fi, BLE. Pointers
/// and counts only, so PSRAM .bss holds it.
EXT_RAM_BSS_ATTR static PMMain::DriverBringup::Lists s_drivers;

/// FactoryReset's network step: leave the network and forget its credentials.
static void forgetWifiNetwork(void *ctx)
{
    auto *wifi_mgr = static_cast<PMWifi::WiFiManager *>(ctx);
    (void)wifi_mgr->stop();
    esp_err_t clear_err = wifi_mgr->clearPersistedCredentials();
    if (clear_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to clear WiFi credentials before factory reset: %s",
                 esp_err_to_name(clear_err));
    }
}

/**
 * @brief The 3 s button press: open the setup hotspot, or close it if the user opened it
 *
 * Works online too (the station leaves its network while the hotspot is up),
 * so a headless miner can always be re-pointed at a new network without a
 * factory reset. The hotspot closes on its own after 10 min unused or 30 min.
 */
static void toggleWifiSetupHotspot()
{
    PMWifi::WiFiManager *wifi_mgr = s_wifi_manager;
    if (wifi_mgr == nullptr)
    {
        ESP_LOGW(TAG, "Wi-Fi setup button: no Wi-Fi manager");
        return;
    }

    const esp_err_t err = wifi_mgr->isSetupHotspotOnRequest() ? wifi_mgr->closeSetupHotspot()
                                                              : wifi_mgr->openSetupHotspot();
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Wi-Fi setup button ignored: %s", esp_err_to_name(err));
    }
}

/* The pool runtime: both clients, the supervisor and the stratum_ctl task. The part
 * nothing on an ISR or cache-disabled path reads (the V2 client's job cache, the
 * supervisor, the resolved settings) lives in PSRAM; the rest stays internal. */
EXT_RAM_BSS_ATTR static PMPool::PoolController::ExtState s_pool_ext;
static PMPool::PoolController s_pool_controller(s_pool_ext);

/* The OTA domain (image apply, board lock, rollback, status). Bound into the gateway and the
 * web server at their creation and into the stats task; boot and safe mode call it here. Its
 * upload state (the 288-byte image prefix) is touched only by task code. Emplaced on first
 * use (boot, on the main task): its member initialisers would be lost in PSRAM .bss. */
EXT_RAM_BSS_ATTR static std::optional<PMOta::OtaManager> s_ota_manager;

static PMOta::OtaManager &otaManager()
{
    if (!s_ota_manager.has_value())
    {
        s_ota_manager.emplace();
    }
    return s_ota_manager.value();
}

static PMCore::ConnectivityNotifier::ListenerId s_mining_network_listener = 0U;
static PMCore::ConnectivityNotifier::ListenerId s_mining_pool_listener = 0U;

static constexpr size_t K_MAX_VR_TEMP_ADAPTERS = 8U;
static constexpr size_t K_MAX_ASIC_TEMP_ADAPTERS = 8U;

EXT_RAM_BSS_ATTR static std::optional<PMThermal::ThermalController> s_thermal_controller;
/// Regulators that took the power-good recovery callback (createMining());
/// the supervisor leaves power-good to them (bindPowerSupervisor()).
EXT_RAM_BSS_ATTR static std::array<const PMVoltageRegulator::IVoltageRegulator *,
                                   BoardConfig::kVRConfigCount + 1U>
    s_self_monitored_vrs;
static size_t s_self_monitored_vr_count = 0U;
EXT_RAM_BSS_ATTR static std::array<std::optional<PMMain::VRTempAdapter>, K_MAX_VR_TEMP_ADAPTERS>
    s_vr_temp_adapter_pool;
EXT_RAM_BSS_ATTR static std::array<std::optional<PMMain::AsicTempAdapter>, K_MAX_ASIC_TEMP_ADAPTERS>
    s_asic_temp_adapter_pool;

namespace PMMain
{

/// DvfsController's rail start on a hash-power re-arm: the boot call verbatim,
/// which for the SiC450 replays default voltage, trim, current limit,
/// switching frequency, enable and power-good. @p ctx is the registry.
static esp_err_t startHashRails(void *ctx)
{
    auto *registry = static_cast<PMCore::ComponentRegistry *>(ctx);
    if (registry == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return registry->startByType("vr");
}

/// The ASIC drivers and hash regulators, collected from the registry once and
/// handed to everything that acts on them (DvfsController, the hash-power gate, the
/// power supervisor, the gateway, the self-test, the stats task), so all bind the same list.
/// +1: a board may declare no ASIC or no VR, and an array must not be empty.
struct HashEngineLists
{
    PMAsic::IAsicDriver *asics[BoardConfig::kAsicConfigCount + 1U];
    size_t asic_count;
    PMVoltageRegulator::IVoltageRegulator *vrs[BoardConfig::kVRConfigCount + 1U];
    size_t vr_count;
};
/* Filled once in Phase 3 (createComponents()) and never changed. PSRAM. */
EXT_RAM_BSS_ATTR static HashEngineLists s_hash_engines = {};

/**
 * @brief The components of @p type as @p T pointers, in registration order
 *
 * The one registry-list-to-typed-array adapter of the composition root: each component registered
 * under @p type implements @p T.
 *
 * @return how many were written to @p out, at most @p capacity
 */
template <typename T>
static size_t collectComponentsOfType(PMCore::ComponentRegistry &registry, const char *type,
                                      T **out, size_t capacity)
{
    size_t count = 0U;
    for (auto *comp : registry.getComponentsByType(type))
    {
        if (count >= capacity)
        {
            break;
        }
        out[count] = static_cast<T *>(comp);
        count++;
    }
    return count;
}

/// Fills s_hash_engines, right after createASICs(): every hash regulator and chip is
/// registered by then (createVoltageRegulators(), createASICs()) and nothing registers more.
static void collectHashEngines(PMCore::ComponentRegistry &registry)
{
    s_hash_engines = {};
    s_hash_engines.asic_count = collectComponentsOfType(registry, "asic", s_hash_engines.asics,
                                                        BoardConfig::kAsicConfigCount + 1U);
    s_hash_engines.vr_count = collectComponentsOfType(registry, "vr", s_hash_engines.vrs,
                                                      BoardConfig::kVRConfigCount + 1U);
}

/**
 * @brief Bind the DVFS controller to the hash-engine regulators and the chips
 *
 * Called before VR init: boot, the re-arm and the gateway all apply DVFS
 * through it. The coordinator is attached later (bindGatewayDeps()).
 */
static void bindDvfsController(PMCore::ComponentRegistry &registry)
{
    PMMining::DvfsController::Deps deps = {};
    deps.asics = s_hash_engines.asics;
    deps.asic_count = s_hash_engines.asic_count;
    deps.vrs = s_hash_engines.vrs;
    deps.vr_count = s_hash_engines.vr_count;
    deps.trim_only_rail = PMVoltageRegulator::isTrimOnlyHashVoltageBoard();
    deps.start_hash_rails = startHashRails;
    deps.start_hash_rails_ctx = &registry;
    PMMining::DvfsController::instance().bind(deps);
}

// ===== Pool runtime: the mining side =====

static void submitShareToStratum(const PMAsic::MiningResult &result, void *ctx)
{
    auto *client = static_cast<PMPool::IPoolClient *>(ctx);
    if (client != nullptr)
    {
        (void)client->submitShare(result);
    }
}

static esp_err_t refreshWorkFromStratum(PMAsic::MiningWork *out_work, void *ctx)
{
    auto *client = static_cast<PMPool::IPoolClient *>(ctx);
    if (client == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return client->generateNextWork(out_work);
}

/// The mining coordinator as PoolController sees it (PMPool::IPoolMiningPort).
class CoordinatorPoolPort final : public PMPool::IPoolMiningPort
{
  public:
    explicit CoordinatorPoolPort(PMMining::MiningCoordinator &coordinator)
        : coordinator_(coordinator)
    {
    }

    void setHitDifficulty(uint32_t difficulty) override
    {
        coordinator_.setAsicHitDifficulty(difficulty);
    }

    void routeSharesTo(PMPool::IPoolClient *client) override
    {
        if (client == nullptr)
        {
            coordinator_.setShareCallback(nullptr, nullptr);
            coordinator_.setWorkRefreshCallback(nullptr, nullptr);
            return;
        }
        coordinator_.setShareCallback(submitShareToStratum, client);
        coordinator_.setWorkRefreshCallback(refreshWorkFromStratum, client);
    }

    void onNewWork(const PMAsic::MiningWork &work, bool clean_jobs) override
    {
        (void)coordinator_.onNewWork(work, clean_jobs);
    }

    uint64_t totalHashrate() const override
    {
        return coordinator_.getTotalHashrate();
    }

    bool wantsHostWorkQueue() const override
    {
        return coordinator_.wantsHostWorkQueue();
    }

    void onDifficultyChange(double difficulty) override
    {
        coordinator_.onDifficultyChange(difficulty);
    }

    void onShareResult(bool accepted, bool stale) override
    {
        if (accepted)
        {
            coordinator_.onShareAccepted();
        }
        else
        {
            coordinator_.onShareRejected(stale);
        }
    }

    bool isHashGatedForNoWork() const override
    {
        return coordinator_.isHashGatedForNoWork();
    }

  private:
    PMMining::MiningCoordinator &coordinator_;
};

// ===== Connectivity Callback =====

static void onMiningNetworkConnectivityChange(PMCore::NetworkConnectivityState state, void *ctx)
{
    auto *coordinator = static_cast<PMMining::MiningCoordinator *>(ctx);
    if (coordinator != nullptr)
    {
        coordinator->onNetworkConnectivityChange(state);
    }
}

static void onMiningPoolConnectivityChange(PMCore::PoolConnectivityState state, void *ctx)
{
    auto *coordinator = static_cast<PMMining::MiningCoordinator *>(ctx);
    if (coordinator != nullptr)
    {
        coordinator->onPoolConnectivityChange(state);
    }
}

// ===== Thermal =====

// The thermal/power/USB-PD supervisor lives in components/supervision/power_supervisor.{h,cpp};
// system_init only wires it up and reports boot facts to it.

/// The systemInit() phase in progress, for the safe-mode fault detail.
static const char *s_boot_stage = "start";

/// What the product module held back on a self-test boot: after Phase 5, or in safe mode
/// when the boot fails first.
static void startDeferredProduct()
{
    if (productModule() != nullptr)
    {
        productModule()->startDeferred();
    }
}

static esp_err_t restartMiningActionHandler(void * /*ctx*/)
{
    // Applied by thermal_mon within a second, so the policy stays single-task.
    PMSupervision::PowerSupervisor::instance().requestRestartMining();
    return ESP_OK;
}

/// The board's zone thresholds, with the saved ones over them; an invalid saved set falls
/// back to the board's and is rewritten. An invalid board set ends the boot.
static esp_err_t applyZoneThresholds(PMThermal::ThermalController *controller,
                                     PMCore::ConfigManager &cfg_mgr)
{
    size_t threshold_count = BoardConfig::getThermalZoneThresholdCount();
    const BoardConfig::ThermalZoneThresholdConfig *zone_thresholds =
        BoardConfig::getThermalZoneThresholds();
    for (size_t i = 0; i < threshold_count; i++)
    {
        const auto &entry = zone_thresholds[i];
        const PMThermal::ZoneThresholdConfig board_zone_cfg = {
            .warning_temp_c = entry.warning_temp_c,
            .critical_temp_c = entry.critical_temp_c,
            .shutdown_temp_c = entry.shutdown_temp_c,
        };
        PMThermal::ZoneThresholdConfig zone_cfg = PMThermal::loadZoneThreshold(cfg_mgr, entry);
        esp_err_t z_err = controller->setZoneThreshold(entry.zone, zone_cfg);
        if (z_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Invalid persisted thresholds for zone '%s', using board defaults: %s",
                     entry.zone, esp_err_to_name(z_err));
            z_err = controller->setZoneThreshold(entry.zone, board_zone_cfg);
            if (z_err != ESP_OK)
            {
                ESP_LOGE(TAG, "Invalid thresholds for zone '%s': %s", entry.zone,
                         esp_err_to_name(z_err));
                return z_err;
            }
            PMThermal::persistZoneThresholds(cfg_mgr, entry.zone, board_zone_cfg);
        }
    }
    return ESP_OK;
}

/// The devices DriverBringup::createThermalDevices() made, given to the controller:
/// each sensor facet in its board zone, each fan facet.
static void attachThermalDevices(PMThermal::ThermalController *controller,
                                 const DriverBringup::Lists &lists)
{
    for (size_t i = 0U; i < lists.thermal_device_count; i++)
    {
        const PMThermal::BoundThermalDevice &entry = lists.thermal_devices[i];
        if (entry.facets.sensor != nullptr)
        {
            controller->addSensor(entry.facets.sensor, entry.zone);
        }
        if (entry.facets.fan != nullptr)
        {
            controller->addFan(entry.facets.fan);
        }
    }
}

/// Wrap VR internal temperature sensors so ThermalController can monitor them.
/// @param[out] vr_count the regulators seen, for the summary line
static esp_err_t addVrTempAdapters(PMThermal::ThermalController *controller,
                                   PMCore::ComponentRegistry &registry, size_t *vr_count)
{
    auto vr_comps = getAllVoltageRegulatorComponents(registry);
    *vr_count = vr_comps.size();
    for (auto *comp : vr_comps)
    {
        auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(comp);
        if (vr == nullptr)
        {
            continue;
        }

        // Build adapter name: "vr_temp_<driver_name>".
        char name_buf[PMMain::VRTempAdapter::NAME_CAPACITY] = {};
        (void)snprintf(name_buf, sizeof(name_buf), "vr_temp_%s", vr->getName());

        auto *adapter = emplaceInPool(s_vr_temp_adapter_pool, name_buf, vr);
        if (adapter == nullptr)
        {
            ESP_LOGE(TAG, "No free VR temp adapter slots (max=%u)",
                     static_cast<unsigned int>(K_MAX_VR_TEMP_ADAPTERS));
            return ESP_ERR_NO_MEM;
        }
        controller->addSensor(adapter, PMThermal::ThermalController::kZoneVoltageRegulator);
        registry.registerComponent("thermal_sensor", adapter);
    }
    return ESP_OK;
}

/// Wrap ASIC on-die temperature sensors so ThermalController can monitor them: a sensor read
/// through the ASIC driver isn't visible to the thermal subsystem without an adapter. Only an ASIC
/// whose hasOnDieTemperatureSensor() is true gets an adapter; the others (BM13xx, read through a
/// board sensor registered above) get none. @param[out] asic_adapter_count the adapters added, for
/// the summary line
static esp_err_t addAsicTempAdapters(PMThermal::ThermalController *controller,
                                     PMCore::ComponentRegistry &registry,
                                     size_t *asic_adapter_count)
{
    auto asic_comps = registry.getComponentsByType("asic");
    for (auto *comp : asic_comps)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic == nullptr)
        {
            continue;
        }
        // A chip that can never report a temperature (BM13xx) gets no sensor:
        // tracked per sensor, it would read as failed for ever.
        if (!asic->hasOnDieTemperatureSensor())
        {
            ESP_LOGI(TAG, "%s has no on-die temperature readout; no ASIC sensor registered",
                     asic->getName());
            continue;
        }

        // Build adapter name: "asic_temp_<driver_name>".
        char name_buf[PMMain::AsicTempAdapter::NAME_CAPACITY] = {};
        (void)snprintf(name_buf, sizeof(name_buf), "asic_temp_%s", asic->getName());

        auto *adapter = emplaceInPool(s_asic_temp_adapter_pool, name_buf, asic);
        if (adapter == nullptr)
        {
            ESP_LOGE(TAG, "No free ASIC temp adapter slots (max=%u)",
                     static_cast<unsigned int>(K_MAX_ASIC_TEMP_ADAPTERS));
            return ESP_ERR_NO_MEM;
        }
        controller->addSensor(adapter, PMThermal::ThermalController::kZoneAsic);
        esp_err_t reg_err =
            registry.registerComponent("thermal_sensor", adapter);
        if (reg_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to register thermal sensor %s: %s", name_buf,
                     esp_err_to_name(reg_err));
        }
        (*asic_adapter_count)++;
    }
    return ESP_OK;
}

static esp_err_t createThermal()
{
    ESP_LOGI(TAG, "Creating thermal components...");

    auto &registry = PMCore::ComponentRegistry::instance();

    // Create thermal sensor and fan driver instances from board config.
    // EMC2101 is a combo chip (sensor + fan); EMC2302 and PWM are fan-only.
    size_t sensor_count = BoardConfig::getTempSensorCount();
    size_t fan_count = BoardConfig::getFanCount();
    auto &cfg_mgr = PMCore::ConfigManager::instance();

    // Defaults, then board config, then NVS (PMThermal::loadThermalConfig); boot
    // repairs an invalid saved PID target or gain in NVS.
    const PMThermal::ThermalConfig thermal_cfg = PMThermal::loadThermalConfig(cfg_mgr, true);

    s_thermal_controller.reset();
    s_thermal_controller.emplace(thermal_cfg);
    PMThermal::ThermalController *controller = &s_thermal_controller.value();
    esp_err_t err = applyZoneThresholds(controller, cfg_mgr);
    if (err != ESP_OK)
    {
        return err;
    }

    err = DriverBringup::createThermalDevices(&s_drivers);
    if (err != ESP_OK)
    {
        return err;
    }
    attachThermalDevices(controller, s_drivers);

    // The supervisor runs on the controller's callbacks: state at 1 Hz
    // (faults, holds, governor) and the shutdown fail-safe.
    controller->registerStateCallback(&PMSupervision::PowerSupervisor::thermalStateTrampoline,
                                      nullptr);
    controller->registerShutdownCallback(
        &PMSupervision::PowerSupervisor::thermalShutdownTrampoline, nullptr);

    size_t vr_count = 0U;
    err = addVrTempAdapters(controller, registry, &vr_count);
    if (err != ESP_OK)
    {
        return err;
    }

    size_t asic_adapter_count = 0U;
    err = addAsicTempAdapters(controller, registry, &asic_adapter_count);
    if (err != ESP_OK)
    {
        return err;
    }

    esp_err_t reg_err =
        registry.registerComponent("thermal", controller);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register thermal controller: %s", esp_err_to_name(reg_err));
        return reg_err;
    }

    ESP_LOGI(TAG, "Thermal components created (%zu sensors + %zu VR + %zu ASIC adapters, %zu fans)",
             sensor_count, vr_count, asic_adapter_count, fan_count);
    return ESP_OK;
}

/**
 * @brief VR disable callback for power-cycle frequency changes
 *
 * Disables VR output so hash cores lose power while ASIC PLL
 * is reconfigured. The ASIC IO domain remains powered.
 */
static esp_err_t vrDisableCallback(void *ctx)
{
    // ctx: the primary voltage-control regulator, resolved by createMining().
    auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(ctx);
    if (vr == nullptr)
    {
        return ESP_ERR_NOT_FOUND;
    }
    return vr->disable();
}

/**
 * @brief VR enable callback for power-cycle frequency changes
 *
 * Sets target voltage, enables VR output, and waits for power good
 * after ASIC PLL reconfiguration is complete.
 */
static esp_err_t vrEnableCallback(uint32_t voltage_mv, void *ctx)
{
    // ctx: the primary voltage-control regulator, resolved by createMining().
    auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(ctx);
    if (vr == nullptr)
    {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = vr->setVoltage(voltage_mv);
    if (err != ESP_OK)
    {
        return err;
    }
    err = vr->enable();
    if (err != ESP_OK)
    {
        return err;
    }
    return vr->waitForPowerGood(5000);
}

/// True when at least one hash-engine regulator can actually remove output power.
static bool hashPowerGateAvailable(PMCore::ComponentRegistry &registry)
{
    for (auto *comp : registry.getComponentsByType("vr"))
    {
        auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(comp);
        if (vr != nullptr && vr->supportsOutputGating())
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief Drop every hash-engine rail that can actually be gated
 *
 * Only component type "vr" (VRRole::HashEngine). Unlike the thermal shutdown
 * path this deliberately does not use getAllVoltageRegulatorComponents():
 * that merges "vr_aux", and auxiliary rails feed fans, the display and the
 * ASIC IO domain. This is a routine pause, not an emergency.
 *
 * Uses disable(), never stop(): stop() clears the driver's running_ flag,
 * which makes VRTempAdapter::isValid() false. On boards where the VR die
 * sensor is the last valid reading after quiesce, that would drop the thermal
 * controller to zero valid sensors and trip its all-sensors-invalid fail-safe,
 * which stops mining permanently until reboot. Same reason the EMC2101 is
 * registered fan-only on boards with no external diode.
 */
static esp_err_t hashPowerGateDisableCallback(void *ctx)
{
    // ctx: s_hash_engines, whose rails are component type "vr" only (collectHashEngines()).
    const auto *rails = static_cast<const HashEngineLists *>(ctx);
    esp_err_t first_err = ESP_OK;
    bool gated_any = false;
    const size_t rail_count = (rails != nullptr) ? rails->vr_count : 0U;
    for (size_t i = 0U; i < rail_count; i++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = rails->vrs[i];
        if (vr == nullptr || !vr->supportsOutputGating())
        {
            continue;
        }
        const esp_err_t err = vr->disable();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Hash-power gate: %s disable failed: %s", vr->getName(),
                     esp_err_to_name(err));
            if (first_err == ESP_OK)
            {
                first_err = err;
            }
            continue;
        }
        gated_any = true;
    }
    return gated_any ? first_err : ESP_ERR_NOT_SUPPORTED;
}

/**
 * @brief Restore the hash rails the way boot does
 *
 * DvfsController::rearmHashRail() owns the sequence (clear faults, persisted
 * switching frequency and slew, rail start, persisted voltage and trim); this
 * only wires it to the coordinator's gate. The ASIC frequency is deliberately
 * not applied here: the chain is not initialised yet, and armHashEngines()
 * restores it.
 */
static esp_err_t hashPowerGateEnableCallback(uint32_t /*voltage_mv*/, void * /*ctx*/)
{
    return PMMining::DvfsController::instance().rearmHashRail();
}

/**
 * @brief Hold hash power off until the network exists
 *
 * Boot, enumerate, then quiesce: the chips are brought all the way up first so chip count, per-chip
 * telemetry and the boot log stay truthful. What is not worth anything is holding a locked PLL with
 * no network: tens of watts for no hash, enough to put the ASIC zone in thermal WARNING and, on a
 * small PD contract, to add to a brownout.
 *
 * MiningCoordinator re-arms when the network comes up.
 */
static void applyBootHashPowerGate(PMCore::ComponentRegistry &registry)
{
    auto *mining_comp = registry.getComponent("mining", "mining_coordinator");
    auto *coordinator = static_cast<PMMining::MiningCoordinator *>(mining_comp);
    if (coordinator == nullptr || coordinator->isHashPowerGated())
    {
        return;
    }

    if (!hashPowerGateAvailable(registry))
    {
        ESP_LOGW(TAG, "No gateable hash rail: hash power stays on while offline");
        return;
    }

    // Rail off before the chips stop: a stop on a live rail drops their whole load at once and
    // trips the regulator's over-voltage protection.
    const esp_err_t err = hashPowerGateDisableCallback(&s_hash_engines);
    if (err != ESP_OK)
    {
        // Keep the coordinator's view matching the hardware: a rail it believes
        // is off but which is actually live would never be re-armed.
        ESP_LOGE(TAG, "Boot hash-power gate failed (%s); leaving hash power armed",
                 esp_err_to_name(err));
        return;
    }
    for (auto *comp : registry.getComponentsByType("asic"))
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic != nullptr)
        {
            (void)asic->stop();
        }
    }

    coordinator->notifyHashPowerGatedAtBoot();
    ESP_LOGW(TAG, "Hash power gated at boot; waiting for network");
}

/**
 * @brief Degraded boot (docs/ERROR_HANDLING.md, "Boot and system"): the hash rail or the chain failed to come up
 *
 * On a board with a gateable hash rail, a failed VR start or ASIC bring-up does not end the boot in
 * safe mode. The cause is raised, the chips are stopped, the rail is gated, and the boot carries on
 * with fans, UI, network and web. The coordinator's arm is the boot bring-up verbatim (rail start,
 * chip init, frequency), so it retries with its 5/30/120 s backoff and latches `hash_rearm_failed`
 * after 4 tries. The chips' ladder takes over if the rail comes up but they do not hash.
 *
 * @param rail_started false when the failure was the rail itself: a regulator
 *                     that did not start is treated as off even if it cannot be
 *                     told so (a hung PMBus)
 * @return true when degraded; false when this board cannot gate (then fatal)
 */
static bool degradeHashBoot(PMCore::ComponentRegistry &registry, esp_err_t err, const char *stage,
                            bool rail_started, uint32_t persisted_freq_mhz)
{
    auto *coordinator =
        static_cast<PMMining::MiningCoordinator *>(registry.getComponent("mining", "mining_coordinator"));
    if ((coordinator == nullptr) || !hashPowerGateAvailable(registry))
    {
        return false;
    }

    // Rail off first, then the chips: see applyBootHashPowerGate().
    const esp_err_t off_err = hashPowerGateDisableCallback(&s_hash_engines);
    for (auto *comp : registry.getComponentsByType("asic"))
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic != nullptr)
        {
            (void)asic->stop();
        }
    }
    if ((off_err != ESP_OK) && rail_started)
    {
        // A live rail under chips that are not hashing: nothing here can hold it.
        ESP_LOGE(TAG, "Degraded boot impossible: rail did not switch off (%s)",
                 esp_err_to_name(off_err));
        return false;
    }

    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "boot %s: %s", stage, esp_err_to_name(err));
    (void)PMCore::FaultRegistry::instance().raise(rail_started ? PMCore::FaultCode::ASIC_NO_CHIPS
                                                               : PMCore::FaultCode::VR_ENABLE_FAILED,
                                                  detail);
    if (persisted_freq_mhz != 0U)
    {
        coordinator->setIntendedFrequency(persisted_freq_mhz);
    }
    coordinator->notifyHashPowerGatedAtBoot();
    ESP_LOGE(TAG, "DEGRADED BOOT: %s; hashing held, the coordinator retries the bring-up", detail);
    return true;
}

/// True when NVS holds a non-empty WiFi SSID, i.e. this board expects to join.
static bool nvsHasWifiCredentials()
{
    auto &cfg = PMCore::ConfigManager::instance();
    char ssid[64] = {};
    size_t ssid_len = sizeof(ssid);
    if (cfg.getString(PMWifi::NVS_KEY_WIFI_SSID, ssid, &ssid_len) != ESP_OK)
    {
        return false;
    }
    return ssid[0] != '\0';
}

static esp_err_t powerGoodRecoveryCallback(void *ctx)
{
    // ctx: the mining coordinator, wired by createMining().
    auto *coordinator = static_cast<PMMining::MiningCoordinator *>(ctx);
    if (coordinator == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return coordinator->requestPowerGoodRecoveryReset();
}

// ===== Mining Coordinator =====

static esp_err_t createMining()
{
    ESP_LOGI(TAG, "Creating mining coordinator...");

    auto &registry = PMCore::ComponentRegistry::instance();

    static PMMining::MiningCoordinator coordinator;

    // Wire all registered ASICs into the coordinator
    auto asics = registry.getComponentsByType("asic");
    for (auto *comp : asics)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic != nullptr)
        {
            coordinator.addAsic(asic);
        }
    }

    // Create work queue early — coordinator requires it before start()
    static PMPool::WorkQueue work_queue;
    esp_err_t q_err = work_queue.initialize(PMPool::kDefaultMaxQueueDepth);
    if (q_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize work queue: %s", esp_err_to_name(q_err));
        return q_err;
    }
    coordinator.setWorkQueue(&work_queue);

    // The shared receive task, created once and parked until a link opens, so stack
    // failures surface before the first pool connect.
    esp_err_t recv_err = PMPool::PoolTransport::instance().prepareReceiveTask();
    if (recv_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to prepare stratum receive task: %s", esp_err_to_name(recv_err));
        return recv_err;
    }

    PMVoltageRegulator::IVoltageRegulator *primary_vr =
        PMVoltageRegulator::findPrimaryVoltageControlVr(s_hash_engines.vrs, s_hash_engines.vr_count);
    if (primary_vr != nullptr)
    {
        if (!PMVoltageRegulator::isTrimOnlyHashVoltageBoard())
        {
            // Wire VR power cycle callbacks for ASICs that need VR disable/enable on freq change.
            coordinator.setVrPowerCycleCallbacks(vrDisableCallback, vrEnableCallback, primary_vr);
        }
        else
        {
            ESP_LOGI(TAG, "Trim-only hash VR board: skipping runtime VR voltage callbacks");
        }
    }
    else
    {
        ESP_LOGW(TAG, "No voltage-adjustable VR found; mining DVFS VR callbacks are disabled");
    }

    // Wired independently of the DVFS pair above, and of
    // PMVoltageRegulator::isTrimOnlyHashVoltageBoard(): on a trim-only board the voltage-adjustable
    // regulator is a feedback DAC that cannot gate power, while the enable-pin
    // rail beside it can. supportsOutputGating() is the predicate that tells
    // them apart.
    if (hashPowerGateAvailable(registry))
    {
        coordinator.setHashPowerGateCallbacks(hashPowerGateDisableCallback,
                                              hashPowerGateEnableCallback, &s_hash_engines);
        (void)PMCore::registerFaultActionHandler(PMCore::FaultAction::RESTART_MINING,
                                                 restartMiningActionHandler, nullptr);
    }
    else
    {
        ESP_LOGW(TAG, "No gateable hash rail: hash power will stay on while offline");
    }

    PMMining::MiningCoordinator *coordinator_ptr = &coordinator;

    // Regulators that monitor their own PGOOD and recover the chain themselves
    // (TPS53679 with a PGOOD GPIO) call the coordinator back; the supervisor
    // leaves power-good to them (bindPowerSupervisor()).
    for (auto *comp : getAllVoltageRegulatorComponents(registry))
    {
        auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(comp);
        if ((vr != nullptr) &&
            (vr->setPowerGoodRecoveryCallback(powerGoodRecoveryCallback, coordinator_ptr) ==
             ESP_OK) &&
            (s_self_monitored_vr_count < s_self_monitored_vrs.size()))
        {
            s_self_monitored_vrs[s_self_monitored_vr_count] = vr;
            s_self_monitored_vr_count++;
        }
    }

    auto &notifier = PMCore::ConnectivityNotifier::instance();
    if (s_mining_network_listener == 0U)
    {
        s_mining_network_listener =
            notifier.subscribeNetwork(onMiningNetworkConnectivityChange, coordinator_ptr);
        if (s_mining_network_listener == 0U)
        {
            ESP_LOGE(TAG, "Failed to subscribe mining coordinator to network connectivity");
            return ESP_FAIL;
        }
    }
    if (s_mining_pool_listener == 0U)
    {
        s_mining_pool_listener =
            notifier.subscribePool(onMiningPoolConnectivityChange, coordinator_ptr);
        if (s_mining_pool_listener == 0U)
        {
            ESP_LOGE(TAG, "Failed to subscribe mining coordinator to pool connectivity");
            return ESP_FAIL;
        }
    }
    coordinator_ptr->onNetworkConnectivityChange(notifier.getNetworkState());
    coordinator_ptr->onPoolConnectivityChange(notifier.getPoolState());

    esp_err_t reg_err = registry.registerComponent("mining", coordinator_ptr);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register mining coordinator: %s", esp_err_to_name(reg_err));
        return reg_err;
    }
    s_mining_coordinator = coordinator_ptr;

    // Connects report "mining not ready" until now.
    static CoordinatorPoolPort pool_port(*coordinator_ptr);
    s_pool_controller.bind({&pool_port, &work_queue});

    ESP_LOGI(TAG, "Mining coordinator created (wired %zu ASICs)", asics.size());
    return ESP_OK;
}

/**
 * @brief Bind the power supervisor to what it supervises
 *
 * After createMining(), when the regulators, power domains, chips, thermal
 * controller and coordinator all exist, and before thermal_mon (Phase 4e) runs
 * the supervisor's first tick. The registry holds the same components for the
 * rest of the boot, so the supervisor never looks them up itself.
 */
static void bindPowerSupervisor(PMCore::ComponentRegistry &registry)
{
    // The supervisor copies the arrays (bind()); the hash lists are s_hash_engines.
    PMVoltageRegulator::IVoltageRegulator *aux_vrs[BoardConfig::kVRConfigCount + 1U] = {};
    const size_t aux_vr_count =
        collectComponentsOfType(registry, "vr_aux", aux_vrs, BoardConfig::kVRConfigCount + 1U);
    PMPowerDomain::IPowerDomain *power_domains[BoardConfig::kPowerDomainConfigCount + 1U] = {};
    const size_t power_domain_count = collectComponentsOfType(
        registry, "power_domain", power_domains, BoardConfig::kPowerDomainConfigCount + 1U);

    PMSupervision::PowerSupervisor::Deps deps = {};
    deps.coordinator = static_cast<PMMining::MiningCoordinator *>(
        registry.getComponent("mining", "mining_coordinator"));
    deps.thermal = s_thermal_controller.has_value() ? &s_thermal_controller.value() : nullptr;
    deps.hash_vrs = s_hash_engines.vrs;
    deps.hash_vr_count = s_hash_engines.vr_count;
    deps.aux_vrs = aux_vrs;
    deps.aux_vr_count = aux_vr_count;
    deps.power_domains = power_domains;
    deps.power_domain_count = power_domain_count;
    deps.asics = s_hash_engines.asics;
    deps.asic_count = s_hash_engines.asic_count;
    // The same predicate createMining() wires the hash gate on.
    deps.fault_hold_supported = hashPowerGateAvailable(registry);
    deps.self_monitored_vrs = s_self_monitored_vrs.data();
    deps.self_monitored_vr_count = s_self_monitored_vr_count;
    PMSupervision::PowerSupervisor::instance().bind(deps);
}

// ===== WiFi =====

static esp_err_t createWiFi()
{
    const esp_err_t err = DriverBringup::createWiFiManager(&s_drivers);
    if (err != ESP_OK)
    {
        return err;
    }
    s_wifi_manager = s_drivers.wifi;
    PMCore::FactoryReset::Deps factory_reset_deps;
    factory_reset_deps.forget_network = forgetWifiNetwork;
    factory_reset_deps.forget_network_ctx = s_wifi_manager;
    PMCore::FactoryReset::instance().bind(factory_reset_deps);
    return ESP_OK;
}

/**
 * @brief One GPIO button: configured into the router and registered
 *
 * A button that fails to configure is reported and left out (*added stays false);
 * a full table or a failed registration returns its error and ends the boot.
 */
static esp_err_t createButtonInput(const BoardConfig::PhysicalUiInputConfig &input_cfg,
                                   size_t input_count, size_t button_input_count, bool *added)
{
    PMDisplayUI::GpioButtonInputDevice *slot = DriverBringup::buttonInputSlot(button_input_count);
    if (slot == nullptr)
    {
        ESP_LOGE(TAG, "Too many GPIO button inputs configured (%u > %u)",
                 static_cast<unsigned>(input_count),
                 static_cast<unsigned>(DriverBringup::kMaxPhysicalUiInputDevices));
        return ESP_ERR_NO_MEM;
    }

    auto &button_input = *slot;
    esp_err_t cfg_err = s_button_router.addButton(button_input, input_cfg);
    if (cfg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure GPIO button input %s: %s; continuing without it",
                 input_cfg.name, esp_err_to_name(cfg_err));
        raiseOptionalComponentFault(PMDisplayUI::PHYSICAL_UI_INPUT_COMPONENT_TYPE,
                                    input_cfg.name, cfg_err);
        return ESP_OK;
    }

    esp_err_t reg_err = DriverBringup::registerButtonInput(&button_input, &s_drivers);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register physical UI input %s: %s", input_cfg.name,
                 esp_err_to_name(reg_err));
        return reg_err;
    }

    ESP_LOGI(
        TAG,
        "Physical UI button %s actions: short=%s long=%s extra_long=%s",
        input_cfg.name,
        PMDisplayUI::ButtonInputRouter::actionLabel(input_cfg.short_press_action),
        PMDisplayUI::ButtonInputRouter::actionLabel(input_cfg.long_press_action),
        PMDisplayUI::ButtonInputRouter::actionLabel(input_cfg.extra_long_press_action));
    *added = true;
    return ESP_OK;
}

/// The GPIO buttons. Any other input the board declares belongs to the product module.
static esp_err_t createButtonInputs()
{
    ESP_LOGI(TAG, "Creating button inputs...");

    s_button_router.bindHooks({
        .toggle_wifi_setup = toggleWifiSetupHotspot,
        .request_factory_reset = []() { (void)PMCore::FactoryReset::instance().request(); },
    });

    const size_t input_count = BoardConfig::getPhysicalUiInputCount();
    const BoardConfig::PhysicalUiInputConfig *input_cfgs = BoardConfig::getPhysicalUiInputConfigs();
    size_t button_input_count = 0U;
    for (size_t i = 0U; i < input_count; i++)
    {
        const auto &input_cfg = input_cfgs[i];
        if (std::strcmp(input_cfg.platform, PMDisplayUI::PHYSICAL_UI_INPUT_PLATFORM_GPIO_BUTTON) !=
            0)
        {
            continue;
        }
        bool added = false;
        const esp_err_t err =
            createButtonInput(input_cfg, input_count, button_input_count, &added);
        if (err != ESP_OK)
        {
            return err;
        }
        if (added)
        {
            button_input_count++;
        }
    }

    ESP_LOGI(TAG, "Button inputs created (%u)", static_cast<unsigned>(button_input_count));
    return ESP_OK;
}

// ===== Web UI =====

static esp_err_t bindGatewayDeps()
{
    auto &registry = PMCore::ComponentRegistry::instance();
    // The composition root hands the gateway its dependencies as typed
    // pointers; the gateway does no ComponentRegistry lookups of its own.
    PMGateway::GatewayDeps deps = {};
    deps.mining = static_cast<PMMining::MiningCoordinator *>(
        registry.getComponent("mining", "mining_coordinator"));
    deps.thermal = s_thermal_controller.has_value() ? &s_thermal_controller.value() : nullptr;
    deps.wifi = static_cast<PMWifi::WiFiManager *>(registry.getComponent("wifi", "wifi_manager"));
    deps.pool = &s_pool_controller.runtime();
    // The same lists DvfsController was bound with (collectHashEngines()).
    deps.asics = s_hash_engines.asics;
    deps.asic_count = s_hash_engines.asic_count;
    deps.vrs = s_hash_engines.vrs;
    deps.vr_count = s_hash_engines.vr_count;
    esp_err_t bind_err = s_device_gateway->bind(deps);
    if (bind_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to bind gateway dependencies: %s", esp_err_to_name(bind_err));
        return bind_err;
    }

    // DVFS was bound before VR init; the coordinator exists only now.
    PMMining::DvfsController::instance().setCoordinator(deps.mining);
    return ESP_OK;
}

static esp_err_t createGateway()
{
    ESP_LOGI(TAG, "Creating device gateway...");

    auto &registry = PMCore::ComponentRegistry::instance();
    static PMGateway::DeviceGateway gateway;
    s_device_gateway = &gateway;
    // Here, not in bindGatewayDeps(): a safe-mode boot still reports the OTA slots.
    gateway.bindOta(&otaManager());

    gateway.setPoolReconnectCallback(PMPool::PoolController::requestReconnect, &s_pool_controller);
    esp_err_t reg_err =
        registry.registerComponent("gateway", &gateway);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register device gateway: %s", esp_err_to_name(reg_err));
        return reg_err;
    }

    ESP_LOGI(TAG, "Device gateway created");
    return ESP_OK;
}

/// The product's own components, once the drivers, the coordinator and the gateway exist.
static esp_err_t createProduct()
{
    IProductModule *product = productModule();
    if (product == nullptr)
    {
        ESP_LOGI(TAG, "No product module in this image");
        return ESP_OK;
    }
    ProductContext context = {};
    context.drivers = &s_drivers;
    context.gateway = s_device_gateway;
    context.mining = s_mining_coordinator;
    context.buttons = &s_button_router;
    return product->create(context);
}

static esp_err_t createWebUI()
{
    ESP_LOGI(TAG, "Creating web UI...");

    // Generated getters return static storage; the generator fills the defaults
    // (port 80, platform "http_server").
    const uint16_t port = BoardConfig::getWebConfig()->port;
    const char *web_ui_platform = BoardConfig::getWebUiConfig()->platform;

    auto &registry = PMCore::ComponentRegistry::instance();
    if (std::strcmp(web_ui_platform, "http_server") == 0)
    {
        static PMWebUI::HttpServer server(port);
        esp_err_t reg_err =
            registry.registerComponent("web_ui", &server);
        if (reg_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to register Web UI server: %s", esp_err_to_name(reg_err));
            return reg_err;
        }
        // createGateway() and createWiFi() ran first; safe mode serves these too.
        PMWebUI::HttpServerDeps web_deps = {};
        web_deps.gateway = s_device_gateway;
        web_deps.wifi = s_wifi_manager;
        web_deps.ota = &otaManager();
        PMWebUI::HttpServer::bind(web_deps);

        ESP_LOGI(TAG, "Web UI created (platform: %s, port %u)", web_ui_platform, port);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Unsupported web_ui platform: %s", web_ui_platform);
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t createTelemetry()
{
    ESP_LOGI(TAG, "Creating telemetry components...");

    const BoardConfig::LoggingConfig *logging_cfg = BoardConfig::getLoggingConfig();
    bool tcp_mirror_enable = false;
    uint16_t tcp_mirror_port = PMLogging::TcpLogMirror::kDefaultPort;
    if (logging_cfg != nullptr)
    {
        tcp_mirror_enable = logging_cfg->tcp_mirror_enable;
        if (logging_cfg->tcp_mirror_port > 0U)
        {
            tcp_mirror_port = logging_cfg->tcp_mirror_port;
        }
    }

    if (!tcp_mirror_enable)
    {
        ESP_LOGI(TAG, "Telemetry TCP log mirror disabled by board config");
        return ESP_OK;
    }

    auto &registry = PMCore::ComponentRegistry::instance();
    EXT_RAM_BSS_ATTR static PMLogging::TcpLogMirror log_mirror(tcp_mirror_port);
    esp_err_t reg_err = registry.registerComponent("telemetry", &log_mirror);
    if (reg_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register telemetry log mirror: %s", esp_err_to_name(reg_err));
        return reg_err;
    }
    // GET /api/logs reads it; created after the web UI, so bound here.
    PMWebUI::HttpServer::bindLogMirror(&log_mirror);

    ESP_LOGI(TAG, "Telemetry created (tcp_log_mirror on port %u)",
             static_cast<unsigned int>(tcp_mirror_port));
    return ESP_OK;
}

// ===== Main Init Sequence =====

// Init order from topological sort of manifest dependencies.
// See components/core/generated/init_order.h for the generated sequence.
#include "core/generated/init_order.h"

/// Name the first failed self-test check, if any, as a boot-scoped fault.
static void raiseSelfTestFault(const SelfTestReport &report)
{
    for (size_t i = 0U; (i < report.count) && (i < kMaxSelfTestEntries); i++)
    {
        const SelfTestEntry &entry = report.entries[i];
        if (entry.result != TestResult::FAIL)
        {
            continue;
        }
        char detail[PMCore::kFaultDetailMaxChars] = {};
        std::snprintf(detail, sizeof(detail), "%s %s%s%s",
                      (entry.component != nullptr) ? entry.component : "?",
                      (entry.check != nullptr) ? entry.check : "?",
                      (entry.detail != nullptr) ? ": " : "",
                      (entry.detail != nullptr) ? entry.detail : "");
        (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::SELF_TEST_FAILED, detail);
        return;
    }
}

// PMCore::NVS_KEY_DEBUG_BOOT_FAIL (test images only): 1 makes the next boot fail
// just before the hash rail starts, to exercise safe mode; 2 makes the hash rail's
// start fail, to exercise the degraded boot. The inject endpoint sets and clears it.
static constexpr uint32_t kDebugBootFailSafeMode = 1U;
static constexpr uint32_t kDebugBootFailRailStart = 2U;

/// The boot failure a test image was asked for; 0 always in a release image.
static uint32_t debugBootFailMode()
{
#if defined(CONFIG_PM_DEBUG_FAULT_INJECTION) && CONFIG_PM_DEBUG_FAULT_INJECTION
    uint32_t requested = 0U;
    PMCore::ConfigManager::instance().getUint32(PMCore::NVS_KEY_DEBUG_BOOT_FAIL, &requested, 0U,
                                                false);
    return requested;
#else
    return 0U;
#endif
}

/**
 * @brief Safe mode: systemInit() failed after the components were created
 *
 * Without it a failed boot would have no network, web or OTA, and only a USB cable could show or
 * fix it. Safe mode raises `system_boot_failed` and `system_safe_mode` (detail: the stage and the
 * error), switches every hash rail off, and brings up Wi-Fi, the gateway and the web server, so
 * status, faults, OTA, reboot and factory reset are reachable. Hashing stays off. The stats task is
 * never created, so a pending OTA image is not confirmed and rolls back on the next reset.
 */
esp_err_t enterSafeMode(esp_err_t boot_err)
{
    auto &registry = PMCore::ComponentRegistry::instance();
    auto &faults = PMCore::FaultRegistry::instance();
    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%s: %s", s_boot_stage, esp_err_to_name(boot_err));
    ESP_LOGE(TAG, "SAFE MODE: boot failed at %s; hashing off, network and web only", detail);
    (void)faults.raise(PMCore::FaultCode::SYSTEM_BOOT_FAILED, detail);
    (void)faults.raise(PMCore::FaultCode::SYSTEM_SAFE_MODE, detail);

    // Hash power off, best effort: whatever got as far as enabling a rail.
    for (auto *comp : registry.getComponentsByType("vr"))
    {
        auto *vr = static_cast<PMVoltageRegulator::IVoltageRegulator *>(comp);
        if ((vr != nullptr) && vr->supportsOutputGating())
        {
            (void)vr->disable();
        }
    }

    // An OTA image is confirmed only by a normal boot (docs/ERROR_HANDLING.md, "OTA image rolled back"). A fresh image
    // that cannot boot goes back to the previous one now, instead of waiting in safe mode
    // for someone to reboot it. A crash before this point is already rolled back by the
    // bootloader.
    otaManager().rollBackUnconfirmedImage();

    // A self-test boot that failed before Phase 5 still gets the UI a normal boot has here.
    startDeferredProduct();

    // Network and web, each only if the failed boot did not already start it.
    static constexpr const char *kSafeModeTypes[] = {"wifi", "gateway", "web_ui"};
    esp_err_t result = ESP_OK;
    for (const char *type : kSafeModeTypes)
    {
        const auto comps = registry.getComponentsByType(type);
        if (comps.empty())
        {
            ESP_LOGE(TAG, "SAFE MODE: no %s component (failed before it was created)", type);
            result = ESP_ERR_NOT_FOUND;
            continue;
        }
        for (auto *comp : comps)
        {
            if ((comp == nullptr) || comp->isRunning())
            {
                continue;
            }
            esp_err_t err = comp->initialize();
            if (err == ESP_OK)
            {
                err = comp->start();
            }
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "SAFE MODE: %s/%s failed: %s", type, comp->getName(),
                         esp_err_to_name(err));
                result = err;
            }
        }
    }
    return result;
}

// ===== Boot phases, in the order systemInit() runs them =====

/// Boot preamble: log policy, boot slot, cJSON in PSRAM, the pool task, board identity.
static esp_err_t startBootPreamble()
{
    ESP_LOGI(TAG, "=== PM-Miner System Initialization ===");
    applyBoardLogPolicy();
    otaManager().logBootPartitionState();
    routeCjsonToExternalRam();

    // The pool supervisor's task. It idles until the network comes up.
    esp_err_t stratum_task_err = s_pool_controller.start();
    if (stratum_task_err != ESP_OK)
    {
        return stratum_task_err;
    }

    const BoardConfig::BoardInfo *info = BoardConfig::getBoardInfo();
    ESP_LOGI(TAG, "Board: %s (%s)", info->name, info->description);
    ESP_LOGI(TAG, "MCU: %s, Variant: %s", info->mcu, info->variant);
    return ESP_OK;
}

/// Phase 1: configuration, the boot record, the factory-reset worker, the OTA rollback
/// report, the time zone, and the persisted settings Phase 4c applies.
static esp_err_t initConfiguration(PMMining::DvfsController::PersistedSettings *persisted_settings)
{
    ESP_LOGI(TAG, "Phase 1: Configuration...");
    s_boot_stage = "config";
    auto &cfg_mgr = PMCore::ConfigManager::instance();
    const esp_err_t err = cfg_mgr.initialize();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize configuration manager");
        return err;
    }
    PMCore::FactoryReset::reseedShippedNvsDefaultsIfEmpty(cfg_mgr);
    PMCore::bootRecordOnConfigReady(cfg_mgr);
    PMCore::FactoryReset::instance().startWorker();
    otaManager().reportRollbackOnce(cfg_mgr);
    (void)PMGateway::timezoneApplyPersisted();
    *persisted_settings = PMMining::DvfsController::loadPersistedAtBoot();
    return ESP_OK;
}

/// Phase 2: HAL (I2C, GPIO).
static esp_err_t bringUpHal()
{
    ESP_LOGI(TAG, "Phase 2: HAL...");
    s_boot_stage = "hal";
    const esp_err_t err = DriverBringup::initializeHAL();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize HAL");
        return err;
    }
    return ESP_OK;
}

/// Phase 2b's first failure, if any; reported after the UI is up (reportBootPowerDomainFailure()).
struct PowerDomainBootResult
{
    bool error_latched;
    esp_err_t latched_err;
    const char *latched_stage;
};

/// Keeps the first failure only.
static void latchPowerDomainError(PowerDomainBootResult *pd, esp_err_t pd_err, const char *stage)
{
    if (!pd->error_latched)
    {
        pd->error_latched = true;
        pd->latched_err = pd_err;
        pd->latched_stage = stage;
    }
}

/// Phase 2b: power domain (early bring-up right after I2C/HAL init). A failure is latched,
/// not returned: it holds hashing later instead of ending the boot.
static PowerDomainBootResult bringUpPowerDomainsEarly(PMCore::ComponentRegistry &registry)
{
    ESP_LOGI(TAG, "Phase 2b: Early power domain...");
    s_boot_stage = "power_domain";
    PowerDomainBootResult pd = {};
    esp_err_t err = DriverBringup::createPowerDomains(&s_drivers);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to create power_domain: %s", esp_err_to_name(err));
        latchPowerDomainError(&pd, err, "create");
    }
    else
    {
        err = registry.initializeByType("power_domain");
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize power_domain: %s", esp_err_to_name(err));
            latchPowerDomainError(&pd, err, "initialize");
        }
        else
        {
            err = registry.startByType("power_domain");
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to start power_domain: %s", esp_err_to_name(err));
                latchPowerDomainError(&pd, err, "start");
            }
        }
    }
    return pd;
}

/// Phase 3: create all component instances (registers them).
static esp_err_t createComponents(PMCore::ComponentRegistry &registry)
{
    ESP_LOGI(TAG, "Phase 3: Creating components...");
    s_boot_stage = "create_components";
    esp_err_t err = DriverBringup::createVoltageRegulators(&s_drivers);
    if (err != ESP_OK)
        return err;

    err = DriverBringup::createASICs(&s_drivers);
    if (err != ESP_OK)
        return err;
    collectHashEngines(registry);

    err = createThermal();
    if (err != ESP_OK)
        return err;

    err = createMining();
    if (err != ESP_OK)
        return err;
    bindPowerSupervisor(registry);

    err = createWiFi();
    if (err != ESP_OK)
        return err;

    err = DriverBringup::createBleService(&s_drivers);
    if (err != ESP_OK)
        return err;

    err = DriverBringup::createDisplay(&s_drivers);
    if (err != ESP_OK)
        return err;

    err = DriverBringup::createPixelLedStrings(&s_drivers);
    if (err != ESP_OK)
        return err;

    err = createButtonInputs();
    if (err != ESP_OK)
        return err;

    err = createGateway();
    if (err != ESP_OK)
        return err;

    err = createProduct();
    if (err != ESP_OK)
        return err;

    err = createWebUI();
    if (err != ESP_OK)
        return err;

    err = createTelemetry();
    if (err != ESP_OK)
        return err;

    return ESP_OK;
}

/**
 * @brief Phase 4a: displays, LEDs, buttons and the product's UI, early, so a splash is visible
 * while the remaining subsystems are still initializing
 *
 * All optional (docs/ERROR_HANDLING.md, "Optional peripheral fails"): a failure is
 * reported and the board mines without that part.
 */
static void bringUpUserInterface(bool run_self_test)
{
    ProductBringUp state = {};
    state.display_up = bringUpOptionalType("display");
    state.pixel_led_up = bringUpOptionalType("pixel_led");
    state.self_test = run_self_test;
    runOptionalPhase(PMDisplayUI::PHYSICAL_UI_INPUT_COMPONENT_TYPE, OptionalPhase::INITIALIZE);
    runOptionalPhase(PMDisplayUI::PHYSICAL_UI_INPUT_COMPONENT_TYPE, OptionalPhase::START);
    if (productModule() != nullptr)
    {
        productModule()->bringUp(state);
    }
}

/// No USB-PD contract is not fatal (docs/ERROR_HANDLING.md, "USB-PD negotiation fails"): the board boots on
/// whatever the source supplies with hashing held, keeps the network, web and OTA up, and the
/// PowerSupervisor retries the request. A source without PD at the requested voltage is no failure at all;
/// telling needs the regulators' READ_VIN, so this runs after Phase 4c.
static void reportBootPowerDomainFailure(const PowerDomainBootResult &pd)
{
    if (pd.error_latched)
    {
        ESP_LOGW(TAG, "No USB-PD contract (stage '%s': %s)",
                 (pd.latched_stage != nullptr) ? pd.latched_stage : "unknown",
                 esp_err_to_name(pd.latched_err));
        char pd_detail[PMCore::kFaultDetailMaxChars] = {};
        (void)std::snprintf(pd_detail, sizeof(pd_detail), "%s at %s",
                            esp_err_to_name(pd.latched_err),
                            (pd.latched_stage != nullptr) ? pd.latched_stage : "unknown");
        auto &supervisor = PMSupervision::PowerSupervisor::instance();
        supervisor.holdForBootPdFailure(pd_detail);
        supervisor.acceptSupplyWithoutPd();
        if (supervisor.pdFailed())
        {
            ESP_LOGE(TAG, "No USB-PD contract nor a supply at its voltage; hashing held");
            (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::PD_NEGOTIATION_FAILED,
                                                          pd_detail);
        }
    }
}

/// Boot-loop guard (docs/ERROR_HANDLING.md, "Boot loop / crash / brownout"), before any hash rail comes up. The RTC boot
/// record counts panics, watchdogs and brownouts in a row; 120 s of stable
/// uptime or a normal reset clears the run.
/// @return ESP_ERR_INVALID_STATE when the run asks for safe mode
static esp_err_t checkBootLoopGuard()
{
    const uint8_t abnormal = PMCore::bootRecordGetInfo().consecutive_abnormal;
    const PMCore::BootLoopAction loop_action = PMCore::bootLoopAction(abnormal);
    if (loop_action != PMCore::BootLoopAction::NONE)
    {
        char loop_detail[PMCore::kFaultDetailMaxChars] = {};
        (void)std::snprintf(loop_detail, sizeof(loop_detail), "%u abnormal resets in a row",
                            static_cast<unsigned int>(abnormal));
        (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::SYSTEM_BOOT_LOOP,
                                                      loop_detail);
        if (loop_action == PMCore::BootLoopAction::SAFE_MODE)
        {
            ESP_LOGE(TAG, "Boot loop (%s): entering safe mode", loop_detail);
            s_boot_stage = "boot_loop_guard";
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGE(TAG, "Boot loop (%s): hashing held until Restart mining", loop_detail);
        PMSupervision::PowerSupervisor::instance().setBootLoopHold(true);
    }
    return ESP_OK;
}

/// Phase 4b: auxiliary board rails. Auxiliary regulators power non-hash-engine rails and
/// come up before hash-engine power sequencing and remaining component initialization.
static esp_err_t bringUpAuxRails(PMCore::ComponentRegistry &registry)
{
    ESP_LOGI(TAG, "Phase 4b: Auxiliary voltage regulators...");
    s_boot_stage = "vr_aux";
    esp_err_t err = registry.initializeByType("vr_aux");
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize auxiliary VR");
        return err;
    }

    err = registry.startByType("vr_aux");
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start auxiliary VR");
        return err;
    }
    return ESP_OK;
}

/// How many chips power up before and after the rail (Phase 4c's log line).
static void logAsicSequencingGroups(const PMCore::ComponentRegistry::ComponentList &asic_comps)
{
    size_t asics_before_init = 0U;
    size_t asics_after_init = 0U;
    for (auto *comp : asic_comps)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic != nullptr && asic->getPowerSequence() == PMAsic::PowerSequence::VR_AFTER_INIT)
        {
            asics_after_init++;
        }
        else
        {
            asics_before_init++;
        }
    }
    ESP_LOGI(TAG, "  ASIC sequencing groups: VR_BEFORE_INIT=%u, VR_AFTER_INIT=%u",
             static_cast<unsigned>(asics_before_init), static_cast<unsigned>(asics_after_init));
}

/// Diagnostic: select an alternative ASIC init sequence before the chain is
/// initialised. Zero (the default) is the shipped sequence. Kept out of the
/// driver so it does not need NVS, and applied here because initialize()
/// must see the value before it runs.
static void applyAsicInitVariant(const PMCore::ComponentRegistry::ComponentList &asic_comps)
{
    uint32_t init_mask = 0U;
    PMCore::ConfigManager::instance().getUint32(PMAsic::NVS_KEY_ASIC_INIT_MASK, &init_mask, 0U,
                                                false);
    if (init_mask != 0U)
    {
        ESP_LOGW(TAG, "ASIC init-sequence variant requested: mask=0x%02lx",
                 static_cast<unsigned long>(init_mask));
    }
    for (auto *comp : asic_comps)
    {
        auto *asic = static_cast<PMAsic::IAsicDriver *>(comp);
        if (asic != nullptr)
        {
            (void)asic->setInitVariant(init_mask);
        }
    }
}

/**
 * @brief Phase 4c steps 3-5: enable the hash rail, init the VR_BEFORE_INIT chips, start them
 *
 * From here a failure degrades the boot instead of ending it, on boards
 * that can gate the hash rail (docs/ERROR_HANDLING.md, "Boot and system"); see degradeHashBoot().
 *
 * @param[out] hash_degraded set when a step failed and the boot carries on with the rail gated
 * @return the error of a failed step on a board that cannot gate its rail, else ESP_OK
 */
static esp_err_t startHashRailAndChips(PMCore::ComponentRegistry &registry,
                                       const PMCore::ComponentRegistry::ComponentList &asic_comps,
                                       uint32_t debug_boot_fail,
                                       const PMMining::DvfsController::PersistedSettings &persisted_settings,
                                       bool *hash_degraded)
{
    esp_err_t err = ESP_OK;
    if (debug_boot_fail == kDebugBootFailRailStart)
    {
        ESP_LOGW(TAG, "TEST IMAGE: failing the hash rail start (%s)",
                 PMCore::NVS_KEY_DEBUG_BOOT_FAIL);
        err = ESP_FAIL;
    }
    else
    {
        err = registry.startByType("vr");
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start VR");
        if (!degradeHashBoot(registry, err, "vr_start", false,
                             persisted_settings.asic_frequency_mhz))
        {
            return err;
        }
        *hash_degraded = true;
    }
    // waitForPowerGood() is called inside TPS VR driver start()

    applyAsicInitVariant(asic_comps);

    if (!*hash_degraded)
    {
        err = DriverBringup::initializeAsicsByPowerSequence(
            asic_comps, PMAsic::PowerSequence::VR_BEFORE_INIT);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize VR_BEFORE_INIT ASICs");
            if (!degradeHashBoot(registry, err, "asic_init", true,
                                 persisted_settings.asic_frequency_mhz))
            {
                return err;
            }
            *hash_degraded = true;
        }
    }

    if (!*hash_degraded)
    {
        err = registry.startByType("asic");
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start ASIC");
            if (!degradeHashBoot(registry, err, "asic_start", true,
                                 persisted_settings.asic_frequency_mhz))
            {
                return err;
            }
            *hash_degraded = true;
        }
    }
    return ESP_OK;
}

/**
 * @brief Phase 4c: hash-engine VR + ASIC power sequencing
 *
 * Mixed-ASIC capable sequencing:
 *  1) Initialize VR drivers (output remains disabled)
 *  2) Initialize VR_AFTER_INIT ASICs
 *  3) Enable VR output
 *  4) Initialize VR_BEFORE_INIT ASICs (e.g., BM13xx)
 *  5) Start all ASICs
 */
static esp_err_t bringUpHashEngines(PMCore::ComponentRegistry &registry,
                                    const PMMining::DvfsController::PersistedSettings &persisted_settings)
{
    ESP_LOGI(TAG, "Phase 4c: Power sequencing (hash-engine VR + ASIC)...");
    s_boot_stage = "vr_asic";
    auto asic_comps = registry.getComponentsByType("asic");
    logAsicSequencingGroups(asic_comps);

    // DVFS needs the regulators and chips before the first VR register write.
    bindDvfsController(registry);
    // Frequency is sourced from NVS and applied before VR register programming.
    PMMining::DvfsController::instance().applyPersistedBeforeVrInit(persisted_settings);

    // Before the VR init cuts the rail: an ESP reset leaves the hash rail as it was, so the
    // chips may still be hashing with their pins floating. Parked first, they lose power
    // idle instead of mid-work, and come back up idle.
    DriverBringup::prepareAsicPinsBeforePower(asic_comps);
    esp_err_t err = registry.initializeByType("vr");
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize VR");
        return err;
    }

    err = DriverBringup::initializeAsicsByPowerSequence(
        asic_comps, PMAsic::PowerSequence::VR_AFTER_INIT);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize VR_AFTER_INIT ASICs");
        return err;
    }

    const uint32_t debug_boot_fail = debugBootFailMode();
    if (debug_boot_fail == kDebugBootFailSafeMode)
    {
        ESP_LOGW(TAG, "TEST IMAGE: failing this boot before the hash rail starts (%s)",
                 PMCore::NVS_KEY_DEBUG_BOOT_FAIL);
        return ESP_FAIL;
    }
    bool hash_degraded = false;
    err = startHashRailAndChips(registry, asic_comps, debug_boot_fail, persisted_settings,
                                &hash_degraded);
    if (err != ESP_OK)
    {
        return err;
    }

    // Apply persisted runtime settings (NVS takes precedence over board defaults).
    // This also re-arms hash engines for VR_AFTER_INIT ASICs after VR is active.
    // A degraded boot leaves this to the coordinator's arm, which applies both.
    if (!hash_degraded)
    {
        PMMining::DvfsController::instance().applyPersistedVrRuntime(persisted_settings);
        PMMining::DvfsController::instance().applyPersistedAsicFrequency(persisted_settings);
    }
    return ESP_OK;
}

/**
 * @brief Hold hash power off when this board has nowhere to mine
 *
 * Placement after Phase 4c is required, not stylistic: the arm path restores
 * asic->getFrequency(), which must already hold the persisted value.
 *
 * Only the no-credentials case is gated here. A board with credentials
 * keeps today's boot timing and pays no rail cycle; if its association
 * then fails, the coordinator's runtime gate catches it after the settle
 * delay. WiFi has not started at this point, so link state cannot be
 * consulted -- stored credentials are the only signal available.
 */
static void applyBootHashPowerGateDecision(PMCore::ComponentRegistry &registry, bool run_self_test)
{
    if (PMSupervision::PowerSupervisor::instance().pdFailed() ||
        PMSupervision::PowerSupervisor::instance().bootLoopHold())
    {
        // Nothing may draw hash power from a source that never agreed to supply
        // it, nor restart the work that kept crashing the board.
        applyBootHashPowerGate(registry);
    }
    else if (run_self_test)
    {
        ESP_LOGW(TAG, "Self-test requested: hash power stays armed until Phase 5 completes");
    }
    else if (!nvsHasWifiCredentials())
    {
        applyBootHashPowerGate(registry);
    }
    else
    {
        // Normal boot: hash power stays armed.
    }
}

/// The gateway's manifest declares no init_after, so it is not in kInitOrder.
/// It comes up here because its typed dependencies must be bound
/// (bindGatewayDeps()) before it initializes, and it must be running before
/// Phase 4e starts web_ui, which serves it.
static esp_err_t bringUpGateway(PMCore::ComponentRegistry &registry)
{
    esp_err_t err = bindGatewayDeps();
    if (err != ESP_OK)
    {
        return err;
    }
    err = registry.initializeByType("gateway");
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize gateway");
        return err;
    }

    err = registry.startByType("gateway");
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start gateway");
        return err;
    }
    return ESP_OK;
}

/// The thermal check reads the monitor's latest cycle, and thermal_mon has only just
/// started; wait (bounded) for its first reading.
static void waitForFirstThermalReading(const PMThermal::ThermalController *thermal)
{
    static constexpr uint32_t kWaitMs = 3000U;
    static constexpr uint32_t kPollMs = 50U;
    if (thermal == nullptr)
    {
        return;
    }
    for (uint32_t waited_ms = 0U;
         (waited_ms < kWaitMs) && std::isnan(thermal->getMaxTemperature()); waited_ms += kPollMs)
    {
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}

/// PSRAM: the report is too big for the main task's stack (3,584 B).
EXT_RAM_BSS_ATTR static SelfTestReport s_self_test_report;

/**
 * @brief Phase 5: Self-Test, on a boot with NVS "self_test" set (default false)
 *
 * Runs from Phase 4e just before the coordinator starts: the rail and the chips are up (Phase 4c),
 * thermal is reading (Phase 4e), and neither a UI task (the product module defers it) nor the
 * coordinator runs yet, so the self-test owns the panel and the chain's results. It runs on its own
 * PSRAM-stack task.
 */
static void runBootSelfTest(PMCore::ComponentRegistry &registry)
{
    ESP_LOGI(TAG, "Phase 5: Self-Test...");
    // The lists DVFS and the gateway were bound with (collectHashEngines(), Phase 3).
    SelfTestDeps self_test_deps = {};
    self_test_deps.vrs = s_hash_engines.vrs;
    self_test_deps.vr_count = s_hash_engines.vr_count;
    self_test_deps.asics = s_hash_engines.asics;
    self_test_deps.asic_count = s_hash_engines.asic_count;
    self_test_deps.thermal =
        s_thermal_controller.has_value() ? &s_thermal_controller.value() : nullptr;
    self_test_deps.display = (s_drivers.display_count > 0U) ? s_drivers.displays[0] : nullptr;
    waitForFirstThermalReading(self_test_deps.thermal);
    const esp_err_t err = runSelfTestOnOwnTask(self_test_deps, &s_self_test_report);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "CRITICAL self-test failure — continuing startup with self-test disabled");
    }
    raiseSelfTestFault(s_self_test_report);

    // Self-test is single-shot to avoid boot loops when hardware is degraded.
    auto &cfg = PMCore::ConfigManager::instance();
    cfg.setBool(PMGateway::NVS_KEY_SELF_TEST, false);
    cfg.commit();
    ESP_LOGI(TAG, "Self-test disabled for next boot");

    // The self-test needed a live rail; now apply the gate it deferred.
    // applyBootHashPowerGate() is idempotent.
    if (!nvsHasWifiCredentials())
    {
        applyBootHashPowerGate(registry);
    }

    startDeferredProduct();
}

/// Phase 4e: remaining components in topological order (skip already-started groups).
/// On a self-test boot Phase 5 runs before the coordinator ("mining") starts.
static esp_err_t bringUpRemainingComponents(PMCore::ComponentRegistry &registry,
                                            bool run_self_test)
{
    ESP_LOGI(TAG, "Phase 4e: Remaining components...");
    s_boot_stage = "components";
    for (size_t i = 0; i < GeneratedConfig::kInitOrderCount; i++)
    {
        const char *type = GeneratedConfig::kInitOrder[i];
        s_boot_stage = type;
        if (strcmp(type, "vr") == 0 || strcmp(type, "asic") == 0 ||
            strcmp(type, "display") == 0 || strcmp(type, "power_domain") == 0)
        {
            continue; // Already handled in earlier phases
        }

        // The manifests order thermal before mining (mining: init_after thermal).
        if (run_self_test && (strcmp(type, "mining") == 0))
        {
            runBootSelfTest(registry);
        }

        ESP_LOGI(TAG, "  [%zu/%zu] %s: init...", i + 1, GeneratedConfig::kInitOrderCount, type);
        esp_err_t err = registry.initializeByType(type);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize '%s' components", type);
            return err;
        }

        ESP_LOGI(TAG, "  [%zu/%zu] %s: start...", i + 1, GeneratedConfig::kInitOrderCount, type);
        err = registry.startByType(type);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start '%s' components", type);
            return err;
        }
    }
    return ESP_OK;
}

/// Phase 5's place on a normal boot. A self-test boot ran it in Phase 4e, before the
/// coordinator started (runBootSelfTest()).
static void reportSelfTestSkipped(bool run_self_test)
{
    if (!run_self_test)
    {
        ESP_LOGI(TAG, "Phase 5: Self-Test skipped (disabled in NVS)");
    }
}

/// The stats task's collaborators; main.cpp creates it only after systemInit() returns
/// ESP_OK (safe mode never does).
static void bindStatsTask()
{
    TaskManagerDeps task_deps = {};
    task_deps.coordinator = s_mining_coordinator;
    task_deps.thermal = s_thermal_controller.has_value() ? &s_thermal_controller.value() : nullptr;
    task_deps.wifi = s_wifi_manager;
    task_deps.vrs = s_hash_engines.vrs;
    task_deps.vr_count = s_hash_engines.vr_count;
    task_deps.ota = &otaManager();
    TaskManager::bind(task_deps);
}

esp_err_t systemInit()
{
    esp_err_t err = startBootPreamble();
    if (err != ESP_OK)
    {
        return err;
    }

    auto &registry = PMCore::ComponentRegistry::instance();
    PMMining::DvfsController::PersistedSettings persisted_settings = {};
    err = initConfiguration(&persisted_settings);
    if (err != ESP_OK)
    {
        return err;
    }

    err = bringUpHal();
    if (err != ESP_OK)
    {
        return err;
    }

    const PowerDomainBootResult power_domain = bringUpPowerDomainsEarly(registry);

    err = createComponents(registry);
    if (err != ESP_OK)
    {
        return err;
    }

    // Read before Phase 4a: a self-test boot keeps the UI off the panel until Phase 5 is done, and the
    // hash-power gate has to know whether the self-test still needs a live rail.
    bool run_self_test = false;
    auto &cfg = PMCore::ConfigManager::instance();
    cfg.getBool(PMGateway::NVS_KEY_SELF_TEST, &run_self_test, false);

    bringUpUserInterface(run_self_test);

    err = checkBootLoopGuard();
    if (err != ESP_OK)
    {
        return err;
    }

    err = bringUpAuxRails(registry);
    if (err != ESP_OK)
    {
        return err;
    }

    err = bringUpHashEngines(registry, persisted_settings);
    if (err != ESP_OK)
    {
        return err;
    }

    reportBootPowerDomainFailure(power_domain);
    applyBootHashPowerGateDecision(registry, run_self_test);

    err = bringUpGateway(registry);
    if (err != ESP_OK)
    {
        return err;
    }

    err = bringUpRemainingComponents(registry, run_self_test);
    if (err != ESP_OK)
    {
        return err;
    }

    (void)bringUpOptionalType("telemetry");

    reportSelfTestSkipped(run_self_test);

    // WiFi is now started. Connectivity transitions are propagated through
    // ConnectivityNotifier and consumed by pool/mining integration callbacks.

    bindStatsTask();

    ESP_LOGI(TAG, "=== System initialization complete ===");
    ESP_LOGI(TAG, "Components registered: %zu", registry.getComponentCount());

    return ESP_OK;
}

} // namespace PMMain


