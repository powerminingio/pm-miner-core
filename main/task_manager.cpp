// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file task_manager.cpp
 * @brief FreeRTOS Task Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "task_manager.h"
#include "serial_commands.h"
#include "core/boot_record.h"
#include "core/config_manager.h"
#include "core/fault_registry.h"
#include "core/restart_sequence.h"
#include "mining/mining_coordinator.h"
#include "ota/ota_manager.h"
#include "supervision/power_supervisor.h"
#include "thermal/thermal_controller.h"
#include "voltage_regulator/vr_interface.h"
#include "wifi/wifi_manager.h"
#include "helpers/format/hashrate_units.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <cstdio>

static const char *TAG = "TaskManager";

namespace PMMain
{

namespace
{

// 4096, not 3072: a complete watermark dump needs about 2.6 KB, and every stack keeps at least 20 %
// free.
static constexpr uint32_t kStatsTaskStackBytes = 4096U;
static INTERNAL_STACK_BSS_ATTR StackType_t s_stats_task_stack[kStatsTaskStackBytes] = {};
static StaticTask_t s_stats_task_storage = {};
/// Bound by system_init (TaskManager::bind()) before the tasks exist; read-only after.
static TaskManagerDeps s_deps = {};

void formatTelemetryValue(float value, const char *format, char *out, size_t out_len)
{
    if (__builtin_isnan(value) || value < 0.0f)
    {
        std::snprintf(out, out_len, "n/a");
        return;
    }

    std::snprintf(out, out_len, format, static_cast<double>(value));
}

/**
 * The stats block is printed on the first cycle and then every this many 30 s
 * cycles (5 min). The checks in the loop still run every cycle.
 */
static constexpr uint32_t kStatsLogEveryCycles = 10U;

/** Stats cycles of healthy uptime required before an OTA image is confirmed. */
static constexpr uint32_t kOtaConfirmStatsCycles = 2U;
/** Stats cycles (~120 s) after which this boot counts as stable for the crash streak. */
static constexpr uint32_t kBootStableStatsCycles = 4U;
/**
 * system_low_internal_memory follows the shared warning threshold
 * (PMHelpers::kInternalHeapWarnBytes) and clears 2 KB above it, so a value
 * hovering at the line does not flap.
 */
static constexpr size_t kLowInternalHeapClearBytes = PMHelpers::kInternalHeapWarnBytes + 2048U;

/**
 * The task stack watermark dump is deliberately NOT run periodically.
 *
 * A periodic dump would be a permanent cost on every shipped board, on the stack with the least
 * headroom in the system, and it buys nothing once the stacks are sized. GET
 * /api/diagnostics/stacks runs it on demand.
 *
 * Request it on demand instead: GET /api/diagnostics/stacks.
 */

// ===== One stats cycle, step by step =====

/// OTA confirmation, the stable-boot mark and the boot record's NVS write.
void serviceBootHealth(uint32_t stats_cycles, bool *ota_image_confirmed)
{
    if (!*ota_image_confirmed && (stats_cycles >= kOtaConfirmStatsCycles))
    {
        // Two clean stats cycles (~60 s) of a fully started system; never gated
        // on the network (OtaManager::markImageValidIfPending()).
        if (s_deps.ota != nullptr)
        {
            s_deps.ota->markImageValidIfPending();
        }
        *ota_image_confirmed = true;
    }
    if (stats_cycles >= kBootStableStatsCycles)
    {
        PMCore::bootRecordMarkStable();
    }
    // NVS write: this task's stack is internal, the fault registry's callers' may not be.
    PMCore::bootRecordServicePersist(PMCore::ConfigManager::instance());
}

/// The internal heap floor, its log line, and system_low_internal_memory.
void checkInternalHeap(bool log_stats)
{
    const PMHelpers::HeapSnapshot heap = PMHelpers::captureHeapSnapshot();
    PMHelpers::noteInternalHeapFloor(heap);
    const PMHelpers::InternalHeapFloor floor = PMHelpers::getInternalHeapFloor();
    char heap_msg[128] = {};
    PMHelpers::formatHeapSnapshot(heap, heap_msg, sizeof(heap_msg));
    // internal_min is the figure that matters on PSRAM boards; total_min is dominated by external
    // RAM and stays flat through an internal exhaustion.
    if (log_stats)
    {
        ESP_LOGI(TAG, "Heap: %s (internal_min=%lu total_min=%lu)", heap_msg,
                 static_cast<unsigned long>(floor.free_min),
                 static_cast<unsigned long>(esp_get_minimum_free_heap_size()));
    }

    auto &faults = PMCore::FaultRegistry::instance();
    if (heap.internal_free < PMHelpers::kInternalHeapWarnBytes)
    {
        char detail[PMCore::kFaultDetailMaxChars] = {};
        std::snprintf(detail, sizeof(detail), "%lu B free, largest %lu B",
                      static_cast<unsigned long>(heap.internal_free),
                      static_cast<unsigned long>(heap.internal_largest));
        (void)faults.raise(PMCore::FaultCode::SYSTEM_LOW_INTERNAL_MEMORY, detail);
    }
    else if (heap.internal_free > kLowInternalHeapClearBytes)
    {
        (void)faults.clear(PMCore::FaultCode::SYSTEM_LOW_INTERNAL_MEMORY);
    }
}

/// The poll task's and thermal_mon's liveness, and the recovery ladder's reboot.
void checkLiveness()
{
    PMMining::MiningCoordinator *coordinator = s_deps.coordinator;
    if (coordinator != nullptr)
    {
        // Checked from this task on purpose: the polling task cannot detect its own death.
        (void)coordinator->checkPollingLiveness();

        // thermal_mon liveness: the supervisor owns the policy;
        // it has to run off thermal_mon, so this task drives it.
        PMSupervision::PowerSupervisor::instance().checkThermalMonLiveness();

        // The recovery ladder's L3. The poll task asks; this task quiesces,
        // because the poll task cannot stop itself.
        if (coordinator->isAsicRecoveryRebootRequested())
        {
            PMCore::bootRecordNoteRecoveryReboot();
            PMCore::runCoordinatedQuiesce("asic recovery", 0U);
            esp_restart();
        }
    }
}

/// Hashrate and shares, while mining runs.
void logMiningStats()
{
    PMMining::MiningCoordinator *coordinator = s_deps.coordinator;
    if ((coordinator != nullptr) && coordinator->isRunning())
    {
        const PMHelpers::ScaledHashrate rate =
            PMHelpers::scaleHashrate(coordinator->getTotalHashrate());
        ESP_LOGI(TAG, "Hashrate: %.1f %s | Shares: %lu found, %lu accepted, %lu rejected",
                 rate.value, rate.unit, coordinator->getSharesFound(),
                 coordinator->getSharesAccepted(), coordinator->getSharesRejected());
    }
}

/// The hottest reading and the thermal state.
void logThermalStats()
{
    PMThermal::ThermalController *thermal = s_deps.thermal;
    if ((thermal != nullptr) && thermal->isRunning())
    {
        float max_temp = thermal->getMaxTemperature();
        const char *state_str = "NORMAL";
        switch (thermal->getState())
        {
        case PMThermal::ThermalState::WARNING:
            state_str = "WARNING";
            break;
        case PMThermal::ThermalState::CRITICAL:
            state_str = "CRITICAL";
            break;
        case PMThermal::ThermalState::SHUTDOWN:
            state_str = "SHUTDOWN";
            break;
        default:
            break;
        }

        if (!__builtin_isnan(max_temp))
        {
            ESP_LOGI(TAG, "Temp: %.1f C (%s)", max_temp, state_str);
        }
    }
}

/// Each hash regulator's telemetry and bus health counters.
void logVrTelemetry()
{
    for (size_t vr_index = 0U; vr_index < s_deps.vr_count; vr_index++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = s_deps.vrs[vr_index];
        if (vr == nullptr)
        {
            continue;
        }
        const float vin = vr->getInputVoltage();
        const float vout = vr->getOutputVoltage();
        const float iout = vr->getOutputCurrent();
        const float pin = vr->getInputPower();
        const float pout = vr->getOutputPower();
        const float temp = vr->getTemperature();

        char vin_buf[16];
        char vout_buf[16];
        char iout_buf[16];
        char pin_buf[16];
        char pout_buf[16];
        formatTelemetryValue(vin, "%.3f V", vin_buf, sizeof(vin_buf));
        formatTelemetryValue(vout, "%.3f V", vout_buf, sizeof(vout_buf));
        formatTelemetryValue(iout, "%.2f A", iout_buf, sizeof(iout_buf));
        formatTelemetryValue(pin, "%.2f W", pin_buf, sizeof(pin_buf));
        formatTelemetryValue(pout, "%.2f W", pout_buf, sizeof(pout_buf));
        if (!__builtin_isnan(temp) && temp >= -40.0f)
        {
            ESP_LOGI(TAG,
                     "VR %s: VIN %s, VOUT %s, IOUT %s, PIN %s, POUT %s, TEMP %.1f C",
                     vr->getName(), vin_buf, vout_buf, iout_buf, pin_buf, pout_buf,
                     static_cast<double>(temp));
        }
        else
        {
            ESP_LOGI(TAG, "VR %s: VIN %s, VOUT %s, IOUT %s, PIN %s, POUT %s",
                     vr->getName(), vin_buf, vout_buf, iout_buf, pin_buf, pout_buf);
        }

        // Bus health counters. Per-transaction logging is compiled out at
        // the production log level, so this is where I2C trouble surfaces.
        vr->logHealthSummary();
    }
}

/// The station's signal, when it has an address.
void logWifiStats()
{
    PMWifi::WiFiManager *wifi = s_deps.wifi;
    if (wifi != nullptr && wifi->hasIP())
    {
        int8_t rssi = wifi->getRSSI();
        ESP_LOGI(TAG, "WiFi: connected (RSSI: %d dBm)", rssi);
    }
}

} // namespace

void TaskManager::bind(const TaskManagerDeps &deps)
{
    s_deps = deps;
    if (s_deps.vrs == nullptr)
    {
        s_deps.vr_count = 0U;
    }
}

esp_err_t TaskManager::createTasks()
{
    ESP_LOGI(TAG, "Creating system tasks...");

    // Stats reporting task (low priority, needs stack for string formatting)
    const TaskHandle_t stats_task = xTaskCreateStatic(statsTask, "stats", kStatsTaskStackBytes,
                                                      nullptr, 5, s_stats_task_stack,
                                                      &s_stats_task_storage);

    if (stats_task == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create stats task");
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_PM_SERIAL_DEMO_COMMANDS
    // A demo aid, not part of mining: a failure here is logged, never fatal.
    // Off in customer builds (menuconfig PM_SERIAL_DEMO_COMMANDS).
    (void)startSerialCommands(s_deps.coordinator);
#endif

    ESP_LOGI(TAG, "System tasks created successfully");
    return ESP_OK;
}

void TaskManager::statsTask(void *arg)
{
    ESP_LOGI(TAG, "Stats task started");

    uint64_t boot_time_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    uint32_t stats_cycles = 0U;
    bool ota_image_confirmed = false;

    while (true)
    {
        vTaskDelay(pdMS_TO_TICKS(30000));

        ++stats_cycles;
        serviceBootHealth(stats_cycles, &ota_image_confirmed);

        // Uptime
        uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        uint32_t uptime_s = static_cast<uint32_t>((now_ms - boot_time_ms) / 1000);
        uint32_t hours = uptime_s / 3600;
        uint32_t mins = (uptime_s % 3600) / 60;
        uint32_t secs = uptime_s % 60;

        const bool log_stats =
            (stats_cycles == 1U) || ((stats_cycles % kStatsLogEveryCycles) == 0U);

        // System
        if (log_stats)
        {
            ESP_LOGI(TAG, "--- Stats [%luh %lum %lus] ---", hours, mins, secs);
        }
        checkInternalHeap(log_stats);
        checkLiveness();

        // The rest of the cycle is log-only.
        if (!log_stats)
        {
            continue;
        }
        logMiningStats();
        logThermalStats();
        logVrTelemetry();
        logWifiStats();
    }
}

} // namespace PMMain
