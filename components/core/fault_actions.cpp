// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_actions.cpp
 * @brief Remedies the user can trigger for a fault
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fault_actions.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace PMCore
{

namespace
{

struct ActionSlot
{
    FaultActionHandler handler;
    void *ctx;
};

portMUX_TYPE s_action_mux = portMUX_INITIALIZER_UNLOCKED;
ActionSlot s_actions[kFaultActionCount] = {};

bool isDispatchable(FaultAction action)
{
    const size_t index = static_cast<size_t>(action);
    return (index > 0U) && (index < kFaultActionCount) && !isFaultActionWebOnly(action);
}

} // namespace

bool isFaultActionWebOnly(FaultAction action)
{
    return (action == FaultAction::OPEN_WIFI_SETTINGS) ||
           (action == FaultAction::OPEN_POOL_SETTINGS);
}

bool registerFaultActionHandler(FaultAction action, FaultActionHandler handler, void *ctx)
{
    if (!isDispatchable(action))
    {
        return false;
    }
    taskENTER_CRITICAL(&s_action_mux);
    s_actions[static_cast<size_t>(action)] = ActionSlot{handler, ctx};
    taskEXIT_CRITICAL(&s_action_mux);
    return true;
}

bool isFaultActionAvailable(FaultAction action)
{
    if (isFaultActionWebOnly(action))
    {
        return true;
    }
    if (!isDispatchable(action))
    {
        return false;
    }
    taskENTER_CRITICAL(&s_action_mux);
    const bool available = s_actions[static_cast<size_t>(action)].handler != nullptr;
    taskEXIT_CRITICAL(&s_action_mux);
    return available;
}

esp_err_t runFaultAction(FaultAction action)
{
    if (!isDispatchable(action))
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    taskENTER_CRITICAL(&s_action_mux);
    const ActionSlot slot = s_actions[static_cast<size_t>(action)];
    taskEXIT_CRITICAL(&s_action_mux);
    if (slot.handler == nullptr)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return slot.handler(slot.ctx);
}

} // namespace PMCore
