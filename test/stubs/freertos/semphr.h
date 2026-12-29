// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF semphr.h stub for host tests
#pragma once

#include "freertos/FreeRTOS.h"
#include <cstdint>
#include <deque>

typedef void *SemaphoreHandle_t;
typedef struct StaticSemaphore
{
    uintptr_t reserved;
} StaticSemaphore_t;

namespace test_stubs
{
namespace semaphore
{

struct State
{
    std::deque<BaseType_t> take_results;
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    State &s = state();
    s.take_results.clear();
}

inline void queueTakeResult(BaseType_t result)
{
    state().take_results.push_back(result);
}

} // namespace semaphore
} // namespace test_stubs

inline SemaphoreHandle_t xSemaphoreCreateMutex()
{
    static uintptr_t next_handle = 1;
    return reinterpret_cast<SemaphoreHandle_t>(next_handle++);
}

inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *buffer)
{
    return reinterpret_cast<SemaphoreHandle_t>(buffer);
}

inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t)
{
    auto &q = test_stubs::semaphore::state().take_results;
    if (!q.empty())
    {
        BaseType_t value = q.front();
        q.pop_front();
        return value;
    }
    return pdTRUE;
}

inline BaseType_t xSemaphoreGive(SemaphoreHandle_t)
{
    return pdTRUE;
}

inline void vSemaphoreDelete(SemaphoreHandle_t)
{
}
