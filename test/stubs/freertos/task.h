// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF task.h stub for host tests
#pragma once

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <utility>
#include <vector>

namespace test_stubs
{
namespace freertos
{

typedef void (*TaskFunction_t)(void *);

struct DelayState
{
    std::vector<TickType_t> delays;
    std::function<void(TickType_t)> on_delay; ///< optional, runs after each vTaskDelay
};

struct CreatedTask
{
    TaskFunction_t entry;
    void *arg;
    const char *name;
    uint32_t stack_depth;
    UBaseType_t priority;
    TaskHandle_t handle;
};

struct TaskState
{
    std::vector<CreatedTask> created_tasks;
    std::vector<TaskHandle_t> deleted_tasks;
    std::vector<TaskHandle_t> notified_tasks;
    BaseType_t create_result = pdPASS;
    uintptr_t next_handle = 1U;
    uint32_t next_notify_value = 0U;
    BaseType_t notify_wait_result = pdFALSE;
    std::deque<std::pair<BaseType_t, uint32_t>> notify_wait_queue;
    uint32_t stack_watermark_calls = 0U; ///< uxTaskGetStackHighWaterMark() calls
    UBaseType_t stack_watermark = 1024U; ///< what it returns
};

inline DelayState &delayState()
{
    static DelayState state;
    return state;
}

inline void resetDelays()
{
    delayState().delays.clear();
    delayState().on_delay = nullptr;
}

inline TaskState &taskState()
{
    static TaskState state;
    return state;
}

inline void queueNotifyWaitResult(BaseType_t result, uint32_t value = 0U)
{
    taskState().notify_wait_queue.push_back({result, value});
}

inline void resetTasks()
{
    taskState().created_tasks.clear();
    taskState().deleted_tasks.clear();
    taskState().notified_tasks.clear();
    taskState().create_result = pdPASS;
    taskState().next_handle = 1U;
    taskState().next_notify_value = 0U;
    taskState().notify_wait_result = pdFALSE;
    taskState().notify_wait_queue.clear();
    taskState().stack_watermark_calls = 0U;
    taskState().stack_watermark = 1024U;
}

} // namespace freertos
} // namespace test_stubs

typedef test_stubs::freertos::TaskFunction_t TaskFunction_t;
typedef uintptr_t StackType_t;
typedef struct StaticTask
{
    uintptr_t reserved;
} StaticTask_t;

inline BaseType_t xTaskCreate(test_stubs::freertos::TaskFunction_t task_fn, const char *name,
                              uint32_t stack_depth, void *arg, UBaseType_t priority,
                              TaskHandle_t *out_handle)
{
    auto &state = test_stubs::freertos::taskState();
    if (state.create_result != pdPASS)
    {
        if (out_handle != nullptr)
        {
            *out_handle = nullptr;
        }
        return state.create_result;
    }

    TaskHandle_t handle = reinterpret_cast<TaskHandle_t>(state.next_handle++);
    state.created_tasks.push_back(
        {task_fn, arg, name, stack_depth, priority, handle});
    if (out_handle != nullptr)
    {
        *out_handle = handle;
    }
    return pdPASS;
}

inline TickType_t &hostTickCount()
{
    static TickType_t tick_count = 0U;
    return tick_count;
}

inline void resetHostTickCount()
{
    hostTickCount() = 0U;
}

inline TickType_t xTaskGetTickCount()
{
    return hostTickCount();
}

inline void vTaskDelay(TickType_t ticks)
{
    test_stubs::freertos::delayState().delays.push_back(ticks);
    hostTickCount() += ticks;
    test_stubs::timer::advanceTimeUs(static_cast<int64_t>(ticks) * 1000);
    if (test_stubs::freertos::delayState().on_delay)
    {
        test_stubs::freertos::delayState().on_delay(ticks);
    }
}

inline void taskYIELD()
{
    hostTickCount() += 1U;
}

inline void vTaskDelete(TaskHandle_t task)
{
    test_stubs::freertos::taskState().deleted_tasks.push_back(task);
}

inline TaskHandle_t xTaskGetCurrentTaskHandle()
{
    return reinterpret_cast<TaskHandle_t>(0xFEEDU);
}

inline UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task)
{
    (void)task;
    test_stubs::freertos::taskState().stack_watermark_calls++;
    return test_stubs::freertos::taskState().stack_watermark;
}

inline BaseType_t xTaskCreatePinnedToCoreWithCaps(
    test_stubs::freertos::TaskFunction_t task_fn, const char *name, uint32_t stack_depth,
    void *arg, UBaseType_t priority, TaskHandle_t *out_handle, BaseType_t core_id,
    UBaseType_t caps)
{
    (void)core_id;
    (void)caps;
    return xTaskCreate(task_fn, name, stack_depth, arg, priority, out_handle);
}

inline TaskHandle_t xTaskCreateStaticPinnedToCore(
    test_stubs::freertos::TaskFunction_t task_fn, const char *name, uint32_t stack_depth,
    void *arg, UBaseType_t priority, StackType_t *stack_buffer,
    StaticTask_t *task_buffer, BaseType_t core_id)
{
    (void)stack_buffer;
    (void)task_buffer;
    (void)core_id;
    TaskHandle_t handle = nullptr;
    if (xTaskCreate(task_fn, name, stack_depth, arg, priority, &handle) != pdPASS)
    {
        return nullptr;
    }
    return handle;
}

inline TaskHandle_t xTaskCreateStatic(test_stubs::freertos::TaskFunction_t task_fn,
                                      const char *name, uint32_t stack_depth, void *arg,
                                      UBaseType_t priority, StackType_t *stack_buffer,
                                      StaticTask_t *task_buffer)
{
    return xTaskCreateStaticPinnedToCore(task_fn, name, stack_depth, arg, priority, stack_buffer,
                                         task_buffer, 0);
}

inline BaseType_t xTaskNotify(TaskHandle_t task, uint32_t value, eNotifyAction action)
{
    (void)value;
    (void)action;
    test_stubs::freertos::taskState().notified_tasks.push_back(task);
    return pdPASS;
}

inline BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t value, eNotifyAction action,
                                     BaseType_t *higher_priority_task_woken)
{
    (void)value;
    (void)action;
    test_stubs::freertos::taskState().notified_tasks.push_back(task);
    if (higher_priority_task_woken != nullptr)
    {
        *higher_priority_task_woken = pdFALSE;
    }
    return pdPASS;
}

inline BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    test_stubs::freertos::taskState().notified_tasks.push_back(task);
    return pdPASS;
}

inline uint32_t ulTaskNotifyTake(BaseType_t clear_count_on_exit, TickType_t ticks_to_wait)
{
    (void)clear_count_on_exit;
    (void)ticks_to_wait;
    return 0U;
}

inline BaseType_t xTaskNotifyWait(uint32_t bits_to_clear_on_entry, uint32_t bits_to_clear_on_exit,
                                  uint32_t *notification_value, TickType_t ticks_to_wait)
{
    (void)bits_to_clear_on_entry;
    (void)bits_to_clear_on_exit;
    (void)ticks_to_wait;
    auto &state = test_stubs::freertos::taskState();
    BaseType_t result = state.notify_wait_result;
    uint32_t value = state.next_notify_value;
    if (!state.notify_wait_queue.empty())
    {
        result = state.notify_wait_queue.front().first;
        value = state.notify_wait_queue.front().second;
        state.notify_wait_queue.pop_front();
    }
    if (notification_value != nullptr)
    {
        *notification_value = value;
    }
    return result;
}
