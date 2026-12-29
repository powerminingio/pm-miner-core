// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file task_manager.h
 * @brief The stats task (and, in demo builds, the serial command task)
 *
 * Started once systemInit() has succeeded. Every other task is created by the
 * component that owns it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstddef>

namespace PMMining
{
class MiningCoordinator;
}
namespace PMThermal
{
class ThermalController;
}
namespace PMWifi
{
class WiFiManager;
}
namespace PMVoltageRegulator
{
class IVoltageRegulator;
}
namespace PMOta
{
class OtaManager;
}

namespace PMMain
{

/**
 * @brief What the stats task (and the serial command task) read
 *
 * Bound once by the composition root at the end of systemInit(), before
 * createTasks(). nullptr or empty is a part this board does not have; the task
 * skips it, as it did when a registry lookup found nothing.
 */
struct TaskManagerDeps
{
    PMMining::MiningCoordinator *coordinator = nullptr;
    PMThermal::ThermalController *thermal = nullptr;
    PMWifi::WiFiManager *wifi = nullptr;
    PMVoltageRegulator::IVoltageRegulator *const *vrs = nullptr; ///< hash-engine role
    size_t vr_count = 0U;
    PMOta::OtaManager *ota = nullptr; ///< confirms a pending OTA image after ~60 s
};

/**
 * @brief Task Manager
 *
 * Creates the stats task (periodic stats log, OTA image confirmation, boot
 * stability, low-memory fault) and, with CONFIG_PM_SERIAL_DEMO_COMMANDS, the
 * serial command task.
 */
class TaskManager
{
  public:
    /// Before createTasks(); the arrays are not copied and must outlive the tasks.
    static void bind(const TaskManagerDeps &deps);

    /**
     * @brief Create the stats task (and the demo serial command task)
     * @return ESP_OK on success
     */
    static esp_err_t createTasks();


  private:
    static void statsTask(void *arg);
};

} // namespace PMMain
