// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF FreeRTOS.h stub for host tests
#pragma once

#include <cstdint>

typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef void *TaskHandle_t;

static constexpr BaseType_t pdTRUE = 1;
static constexpr BaseType_t pdFALSE = 0;
static constexpr BaseType_t pdPASS = 1;
static constexpr BaseType_t pdFAIL = 0;
static constexpr BaseType_t tskNO_AFFINITY = 0x7FFFFFFF;
static constexpr TickType_t portMAX_DELAY = 0xFFFFFFFFU;
#ifndef tskIDLE_PRIORITY
#define tskIDLE_PRIORITY 0U
#endif
static constexpr uint32_t BIT0 = 1U << 0U;
static constexpr uint32_t BIT1 = 1U << 1U;

enum eNotifyAction
{
    eNoAction = 0,
    eSetBits = 1,
    eIncrement = 2,
    eSetValueWithOverwrite = 3,
    eSetValueWithoutOverwrite = 4
};

#define pdMS_TO_TICKS(ms) static_cast<TickType_t>(ms)
#define portTICK_PERIOD_MS 1U // one tick is 1 ms, as pdMS_TO_TICKS says
#define pdTICKS_TO_MS(ticks) static_cast<uint32_t>(ticks)
#define portYIELD_FROM_ISR() ((void)0)

// Spinlock critical sections. Host tests are single-threaded per registry, so the
// lock is a plain counter of nesting depth; nothing reads it, so an unbalanced
// enter/exit pair goes unnoticed.
struct portMUX_TYPE
{
    int depth;
};
#define portMUX_INITIALIZER_UNLOCKED {0}
inline void testStubEnterCritical(portMUX_TYPE *mux)
{
    mux->depth++;
}
inline void testStubExitCritical(portMUX_TYPE *mux)
{
    mux->depth--;
}
#define taskENTER_CRITICAL(mux) testStubEnterCritical(mux)
#define taskEXIT_CRITICAL(mux) testStubExitCritical(mux)
