// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF timers.h stub for host tests
#pragma once

#include "freertos/FreeRTOS.h"
#include <cstddef>
#include <cstdint>

typedef void *TimerHandle_t;
typedef void (*TimerCallbackFunction_t)(TimerHandle_t timer);

typedef struct StaticTimer
{
    const char *name = nullptr;
    TickType_t period_ticks = 0U;
    UBaseType_t auto_reload = pdFALSE;
    void *timer_id = nullptr;
    TimerCallbackFunction_t callback = nullptr;
    bool running = false;
} StaticTimer_t;

namespace test_stubs
{
namespace freertos_timer
{

inline StaticTimer_t *&lastTimer()
{
    static StaticTimer_t *timer = nullptr;
    return timer;
}

inline void reset()
{
    lastTimer() = nullptr;
}

inline void triggerLastTimer()
{
    StaticTimer_t *timer = lastTimer();
    if ((timer != nullptr) && (timer->callback != nullptr))
    {
        timer->callback(timer);
    }
}

} // namespace freertos_timer
} // namespace test_stubs

inline TimerHandle_t xTimerCreateStatic(const char *name, TickType_t period_ticks,
                                        UBaseType_t auto_reload, void *timer_id,
                                        TimerCallbackFunction_t callback,
                                        StaticTimer_t *timer_buffer)
{
    if (timer_buffer == nullptr || callback == nullptr)
    {
        return nullptr;
    }
    timer_buffer->name = name;
    timer_buffer->period_ticks = period_ticks;
    timer_buffer->auto_reload = auto_reload;
    timer_buffer->timer_id = timer_id;
    timer_buffer->callback = callback;
    timer_buffer->running = false;
    test_stubs::freertos_timer::lastTimer() = timer_buffer;
    return timer_buffer;
}

inline BaseType_t xTimerStart(TimerHandle_t timer, TickType_t)
{
    auto *state = static_cast<StaticTimer_t *>(timer);
    if (state == nullptr)
    {
        return pdFALSE;
    }
    state->running = true;
    return pdPASS;
}

inline BaseType_t xTimerStop(TimerHandle_t timer, TickType_t)
{
    auto *state = static_cast<StaticTimer_t *>(timer);
    if (state == nullptr)
    {
        return pdFALSE;
    }
    state->running = false;
    return pdPASS;
}

inline BaseType_t xTimerChangePeriod(TimerHandle_t timer, TickType_t period_ticks, TickType_t)
{
    auto *state = static_cast<StaticTimer_t *>(timer);
    if (state == nullptr)
    {
        return pdFALSE;
    }
    state->period_ticks = period_ticks;
    return pdPASS;
}

inline void *pvTimerGetTimerID(TimerHandle_t timer)
{
    auto *state = static_cast<StaticTimer_t *>(timer);
    return (state != nullptr) ? state->timer_id : nullptr;
}
