// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file serial_commands.cpp
 * @brief Line commands over the USB serial console, for demos and UI testing
 *
 * The console is USB-Serial-JTAG without its driver installed, so a read never blocks: it returns a
 * buffered character or nothing. The task polls ten times a second, assembles a line, and acts on
 * it. It makes no flash or NVS call, so its stack lives in PSRAM.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "serial_commands.h"
#include "mining/mining_coordinator.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>
#include <unistd.h>

static const char *TAG = "SerialCmd";

namespace PMMain
{

namespace
{

static constexpr uint32_t kSerialCmdTaskStackBytes = 4096U;   // PSRAM: costs no DRAM
static constexpr UBaseType_t kSerialCmdTaskPriority = tskIDLE_PRIORITY + 1U;
static constexpr uint32_t kSerialCmdPollMs = 100U;
static constexpr size_t kSerialCmdLineMax = 32U;

EXT_RAM_BSS_ATTR static StackType_t s_serial_cmd_stack[kSerialCmdTaskStackBytes];
static StaticTask_t s_serial_cmd_storage = {};
/// Set by startSerialCommands() before the task exists; read-only after.
static PMMining::MiningCoordinator *s_coordinator = nullptr;

void runCommand(const char *line)
{
    if ((std::strcmp(line, "block_found") == 0) || (std::strcmp(line, "blockfound") == 0))
    {
        PMMining::MiningCoordinator *coordinator = s_coordinator;
        if (coordinator == nullptr)
        {
            ESP_LOGW(TAG, "block_found: mining coordinator not running");
            return;
        }
        coordinator->simulateBlockFound();
        ESP_LOGI(TAG, "block_found: celebration on screen (simulated, tap to dismiss)");
        return;
    }
    if ((std::strcmp(line, "personal_best") == 0) || (std::strcmp(line, "personalbest") == 0))
    {
        PMMining::MiningCoordinator *coordinator = s_coordinator;
        if (coordinator == nullptr)
        {
            ESP_LOGW(TAG, "personal_best: mining coordinator not running");
            return;
        }
        coordinator->simulatePersonalBest();
        ESP_LOGI(TAG, "personal_best: moment on screen (simulated, tap to close)");
        return;
    }
    ESP_LOGW(TAG, "Unknown command '%s' (known: block_found, personal_best)", line);
}

void serialCommandTask(void * /*arg*/)
{
    char line[kSerialCmdLineMax] = {};
    size_t len = 0U;
    bool overlong = false;
    for (;;)
    {
        char c = '\0';
        // Drain whatever is buffered, one character per read.
        while (read(STDIN_FILENO, &c, 1U) == 1)
        {
            if ((c == '\n') || (c == '\r'))
            {
                line[len] = '\0';
                if ((len > 0U) && !overlong)
                {
                    runCommand(line);
                }
                len = 0U;
                overlong = false;
            }
            else if (len < (kSerialCmdLineMax - 1U))
            {
                line[len] = c;
                len++;
            }
            else
            {
                overlong = true;   // dropped whole, never half-run
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kSerialCmdPollMs));
    }
}

} // namespace

esp_err_t startSerialCommands(PMMining::MiningCoordinator *coordinator)
{
    s_coordinator = coordinator;
    const TaskHandle_t handle =
        xTaskCreateStatic(serialCommandTask, "serial_cmd", kSerialCmdTaskStackBytes, nullptr,
                          kSerialCmdTaskPriority, s_serial_cmd_stack, &s_serial_cmd_storage);
    if (handle == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create serial command task");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB serial commands ready (block_found, personal_best)");
    return ESP_OK;
}

} // namespace PMMain
