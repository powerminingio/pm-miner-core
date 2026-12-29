// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file main.cpp
 * @brief PM-Miner application entry point
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "system_init.h"
#include "boot/product_module.h"
#include "task_manager.h"
#include "core/boot_record.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "PM-Miner";

namespace
{

/**
 * Report internal and external heap separately. A single total figure is
 * dominated by PSRAM on this hardware and stays flat while internal DRAM —
 * the pool Wi-Fi, esp_timer and DMA actually allocate from — runs dry.
 */
void logHeap(const char *phase)
{
    char heap_msg[128] = {};
    PMHelpers::formatHeapSnapshot(PMHelpers::captureHeapSnapshot(), heap_msg, sizeof(heap_msg));
    ESP_LOGI(TAG, "%s heap: %s", phase, heap_msg);
}

} // namespace

extern "C" void app_main(void)
{
    // First: record why we booted before anything else can crash.
    PMCore::bootRecordBegin();

    ESP_LOGI(TAG, "==============================");
    ESP_LOGI(TAG, "  PM-Miner Bitcoin Controller");
    // <ota_id>@<git describe>, the string the OTA board lock checks.
    ESP_LOGI(TAG, "  Version: %s", esp_app_get_description()->version);
    ESP_LOGI(TAG, "==============================");

    // Report initial memory
    logHeap("Boot");

#if CONFIG_PM_BOOT_OVERRIDE
    // An image kind with a boot of its own (boot/product_module.h). No safe mode and no
    // system tasks: when it fails, the image waits for a reflash.
    const esp_err_t override_err = PMMain::bootOverride();
    if (override_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Boot override failed: %s", esp_err_to_name(override_err));
        while (true)
        {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }
    logHeap("Post-init");
    return;
#endif

    // Initialize system
    esp_err_t err = PMMain::systemInit();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "System initialization failed: %s", esp_err_to_name(err));
        // Safe mode: hashing off, network and web up, so the failure
        // can be seen and fixed (OTA, reboot, factory reset) without a cable.
        const esp_err_t safe_err = PMMain::enterSafeMode(err);
        if (safe_err == ESP_OK)
        {
            ESP_LOGW(TAG, "Safe mode running: web UI reachable, hashing off");
        }
        else
        {
            ESP_LOGE(TAG, "Safe mode incomplete (%s); waiting for a reboot",
                     esp_err_to_name(safe_err));
        }
        // No system tasks: in particular no stats task, so an image is never
        // confirmed from a failed boot (enterSafeMode() rolls a pending one back).
        while (true)
        {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }

    // Create system tasks
    err = PMMain::TaskManager::createTasks();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to create tasks: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "System running.");
    logHeap("Post-init");

    // app_main returns, FreeRTOS scheduler continues running tasks
}
