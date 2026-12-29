// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file restart_sequence.cpp
 * @brief Coordinated quiesce before a deliberate restart
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "restart_sequence.h"

#include <cstddef>

#include "component_registry.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *const TAG = "Restart";

static constexpr uint32_t kInterStageDelayMs = 75U;
static constexpr uint32_t kFinalSettleMs = 125U;

namespace PMCore
{

static void stopComponentsByTypeForRestart(const char *type)
{
    if (type == nullptr || type[0] == '\0')
    {
        return;
    }

    auto &registry = ComponentRegistry::instance();
    auto components = registry.getComponentsByType(type);
    if (components.empty())
    {
        ESP_LOGD(TAG, "Restart quiesce: no '%s' components", type);
        return;
    }

    size_t stopped = 0U;
    size_t already_stopped = 0U;
    size_t failed = 0U;
    for (auto it = components.rbegin(); it != components.rend(); ++it)
    {
        IComponent *component = *it;
        if (component == nullptr)
        {
            continue;
        }

        const char *name = component->getName();
        if (!component->isRunning())
        {
            already_stopped++;
            ESP_LOGD(TAG, "Restart quiesce: %s/%s already stopped", type, name);
            continue;
        }

        esp_err_t stop_err = component->stop();
        if (stop_err != ESP_OK)
        {
            failed++;
            ESP_LOGW(TAG, "Restart quiesce: failed to stop %s/%s: %s", type, name,
                     esp_err_to_name(stop_err));
        }
        else
        {
            stopped++;
        }
    }

    ESP_LOGI(TAG, "Restart quiesce '%s': stopped=%lu already_stopped=%lu failed=%lu", type,
             static_cast<unsigned long>(stopped), static_cast<unsigned long>(already_stopped),
             static_cast<unsigned long>(failed));
}

void runCoordinatedQuiesce(const char *reason, uint32_t reply_grace_ms)
{
    if (reason != nullptr && reason[0] != '\0')
    {
        ESP_LOGW(TAG, "Running coordinated restart sequence (%s)", reason);
    }
    else
    {
        ESP_LOGW(TAG, "Running coordinated restart sequence");
    }

    if (reply_grace_ms > 0U)
    {
        vTaskDelay(pdMS_TO_TICKS(reply_grace_ms));
    }

    // Board-agnostic quiesce: stop mining loops first, then ASIC I/O, then VR rails.
    stopComponentsByTypeForRestart("mining");
    vTaskDelay(pdMS_TO_TICKS(kInterStageDelayMs));
    stopComponentsByTypeForRestart("asic");
    vTaskDelay(pdMS_TO_TICKS(kInterStageDelayMs));
    stopComponentsByTypeForRestart("vr");
    vTaskDelay(pdMS_TO_TICKS(kFinalSettleMs));
}

} // namespace PMCore
