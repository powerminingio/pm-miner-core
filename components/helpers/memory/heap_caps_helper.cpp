// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file heap_caps_helper.cpp
 * @brief Task creation helpers with UI/mining memory domains.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"

namespace PMHelpers
{

namespace
{

static const char *TAG = "HeapCapsHelper";

static const char *domainName(TaskMemoryDomain domain)
{
    switch (domain)
    {
    case TaskMemoryDomain::Ui:
        return "Ui";
    case TaskMemoryDomain::Mining:
        return "Mining";
    case TaskMemoryDomain::CacheSafe:
        return "CacheSafe";
    default:
        return "unknown";
    }
}

static TaskHandle_t createTaskWithCaps(TaskFunction_t fn, const char *name,
                                       uint32_t stack_size_bytes, void *arg,
                                       UBaseType_t priority, BaseType_t core_id,
                                       TaskMemoryDomain domain, esp_err_t *out_err)
{
    if (fn == nullptr || name == nullptr)
    {
        if (out_err != nullptr)
        {
            *out_err = ESP_ERR_INVALID_ARG;
        }
        return nullptr;
    }

    TaskHandle_t handle = nullptr;
    const uint32_t primary_caps = taskStackCapsPrimary(domain);
    BaseType_t created = xTaskCreatePinnedToCoreWithCaps(fn, name, stack_size_bytes, arg, priority,
                                                         &handle, core_id, primary_caps);
    if (created != pdPASS && taskStackDomainAllowsFallback(domain))
    {
        const uint32_t fallback_caps = taskStackCapsFallback(domain);
        if (fallback_caps != primary_caps)
        {
            created = xTaskCreatePinnedToCoreWithCaps(fn, name, stack_size_bytes, arg, priority,
                                                      &handle, core_id, fallback_caps);
        }
    }

    if (created != pdPASS)
    {
        logTaskCreateFailure(name, domain);
        if (out_err != nullptr)
        {
            *out_err = ESP_ERR_NO_MEM;
        }
        return nullptr;
    }

    if (out_err != nullptr)
    {
        *out_err = ESP_OK;
    }
    return handle;
}

/**
 * Sampled by both the periodic stats task and the gateway HTTP task.
 *
 * Deliberately unlocked. Every field is a naturally aligned word on this
 * target, so no reader ever sees a torn value, and the only race between the
 * two writers is a lost update on the compare-and-store — which can leave the
 * floor a little too high, never wrong in a way that hides a trend. A mutex
 * here would put a lock in the path of the very allocation pressure it is
 * meant to measure.
 */
static InternalHeapFloor s_internal_floor = {};

} // namespace

void noteInternalHeapFloor(const HeapSnapshot &snapshot)
{
    const bool first_sample = !s_internal_floor.valid;
    const bool new_low = first_sample || (snapshot.internal_free < s_internal_floor.free_min);

    if (first_sample)
    {
        s_internal_floor.free_min = snapshot.internal_free;
        s_internal_floor.largest_min = snapshot.internal_largest;
        s_internal_floor.dma_free_min = snapshot.internal_dma_free;
        s_internal_floor.dma_largest_min = snapshot.internal_dma_largest;
        s_internal_floor.valid = true;
    }
    else
    {
        if (snapshot.internal_free < s_internal_floor.free_min)
        {
            s_internal_floor.free_min = snapshot.internal_free;
        }
        if (snapshot.internal_largest < s_internal_floor.largest_min)
        {
            s_internal_floor.largest_min = snapshot.internal_largest;
        }
        if (snapshot.internal_dma_free < s_internal_floor.dma_free_min)
        {
            s_internal_floor.dma_free_min = snapshot.internal_dma_free;
        }
        if (snapshot.internal_dma_largest < s_internal_floor.dma_largest_min)
        {
            s_internal_floor.dma_largest_min = snapshot.internal_dma_largest;
        }
    }

    if (!new_low)
    {
        return;
    }

    if (snapshot.internal_free < kInternalHeapCriticalBytes)
    {
        ESP_LOGE(TAG,
                 "Internal DRAM critical: %lu bytes free (largest block %lu). "
                 "Allocation failures are imminent; Wi-Fi and esp_timer draw from this pool.",
                 static_cast<unsigned long>(snapshot.internal_free),
                 static_cast<unsigned long>(snapshot.internal_largest));
    }
    else if (snapshot.internal_free < kInternalHeapWarnBytes)
    {
        ESP_LOGW(TAG, "Internal DRAM low: %lu bytes free (largest block %lu)",
                 static_cast<unsigned long>(snapshot.internal_free),
                 static_cast<unsigned long>(snapshot.internal_largest));
    }
}

InternalHeapFloor getInternalHeapFloor()
{
    return s_internal_floor;
}

void logAllTaskStackWatermarks(const char *tag)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    // Sized well above the ~25 tasks this firmware creates, and placed in PSRAM so the tool does
    // not consume the internal DRAM it exists to account for. ~40 bytes per entry makes this far
    // too large for the httpd task stack it runs on (GET /api/diagnostics/stacks).
    static constexpr UBaseType_t kMaxTasks = 48U;
    EXT_RAM_BSS_ATTR static TaskStatus_t s_task_status[kMaxTasks] = {};

    const UBaseType_t total = uxTaskGetNumberOfTasks();
    const UBaseType_t count = uxTaskGetSystemState(s_task_status, kMaxTasks, nullptr);
    if (count == 0U)
    {
        ESP_LOGW(tag, "Task stack watermarks unavailable: %lu tasks exceed the %lu-entry buffer",
                 static_cast<unsigned long>(total), static_cast<unsigned long>(kMaxTasks));
        return;
    }

    // Pack several tasks per line. One ESP_LOGI per task bursts ~25 lines in a
    // single tick, which overruns the log transport and silently loses rows.
    static constexpr UBaseType_t kTasksPerLine = 4U;
    // In PSRAM alongside s_task_status, for the same reason and one more: a diagnostic must not
    // starve the task running it, and the httpd handler that calls this has no margin to spare.
    EXT_RAM_BSS_ATTR static char line[192];
    line[0] = '\0';
    size_t used = 0U;
    UBaseType_t on_line = 0U;

    for (UBaseType_t i = 0U; i < count; i++)
    {
        const char *name = (s_task_status[i].pcTaskName != nullptr) ? s_task_status[i].pcTaskName
                                                                    : "?";
        const int written =
            std::snprintf(&line[used], sizeof(line) - used, "%s%s=%lu", (on_line == 0U) ? "" : " ",
                          name, static_cast<unsigned long>(s_task_status[i].usStackHighWaterMark));
        if (written > 0)
        {
            used += static_cast<size_t>(written);
            if (used >= sizeof(line))
            {
                used = sizeof(line) - 1U;
            }
        }
        on_line++;

        if (on_line >= kTasksPerLine || (i + 1U) >= count)
        {
            ESP_LOGI(tag, "Stack free [%lu/%lu]: %s", static_cast<unsigned long>(i + 1U),
                     static_cast<unsigned long>(count), line);
            line[0] = '\0';
            used = 0U;
            on_line = 0U;
        }
    }
#else
    ESP_LOGW(tag, "Task stack watermarks need CONFIG_FREERTOS_USE_TRACE_FACILITY");
#endif
}

void logTaskCreateFailure(const char *task_name, TaskMemoryDomain domain)
{
    char heap_msg[128] = {};
    formatHeapSnapshot(captureHeapSnapshot(), heap_msg, sizeof(heap_msg));
    ESP_LOGE(TAG, "Failed to create task '%s' domain=%s (%s)", (task_name != nullptr) ? task_name
                                                                                      : "unknown",
             domainName(domain), heap_msg);
}

void logCurrentTaskStackWatermark(const char *tag, const char *task_name, uint32_t stack_size_bytes,
                                  StackWatch *watch)
{
    static constexpr int64_t kStackScanPeriodUs = 10000000;
    if (watch != nullptr)
    {
        const int64_t now_us = esp_timer_get_time();
        if (now_us < watch->next_scan_us)
        {
            return;
        }
        watch->next_scan_us = now_us + kStackScanPeriodUs;
    }

    const uint32_t free_bytes = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr));
    if (watch != nullptr && free_bytes >= watch->min_free_bytes)
    {
        return;
    }

    if (watch != nullptr)
    {
        watch->min_free_bytes = free_bytes;
    }

    const uint32_t twenty_percent_bytes = stack_size_bytes / 5U;
    const uint32_t warn_threshold_bytes =
        (twenty_percent_bytes > 1024U) ? twenty_percent_bytes : 1024U;
    if (free_bytes < warn_threshold_bytes)
    {
        ESP_LOGW(tag, "%s stack low-water: %lu bytes free of %lu bytes", task_name,
                 static_cast<unsigned long>(free_bytes),
                 static_cast<unsigned long>(stack_size_bytes));
    }
    else
    {
        ESP_LOGD(tag, "%s stack low-water: %lu bytes free of %lu bytes", task_name,
                 static_cast<unsigned long>(free_bytes),
                 static_cast<unsigned long>(stack_size_bytes));
    }
}

TaskHandle_t createTaskWithDomain(TaskFunction_t fn, const char *name,
                                  uint32_t stack_size_bytes,
                                  void *arg, UBaseType_t priority, TaskMemoryDomain domain,
                                  esp_err_t *out_err)
{
    return createTaskWithCaps(fn, name, stack_size_bytes, arg, priority, tskNO_AFFINITY, domain,
                              out_err);
}

TaskHandle_t createPinnedTaskWithDomain(TaskFunction_t fn, const char *name,
                                        uint32_t stack_size_bytes, void *arg,
                                        UBaseType_t priority, BaseType_t core_id,
                                        TaskMemoryDomain domain, esp_err_t *out_err)
{
    return createTaskWithCaps(fn, name, stack_size_bytes, arg, priority, core_id, domain, out_err);
}

void deleteTaskWithDomain(TaskHandle_t task_handle)
{
    if (task_handle == nullptr)
    {
        return;
    }

    vTaskDeleteWithCaps(task_handle);
}

} // namespace PMHelpers
