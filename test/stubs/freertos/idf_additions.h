// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF freertos/idf_additions.h stub for host tests and the UI rig
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// task.h provides xTaskCreatePinnedToCoreWithCaps(); this is the matching delete.
// No host build runs the task, so there is nothing to free.
inline void vTaskDeleteWithCaps(TaskHandle_t task_handle)
{
    (void)task_handle;
}
