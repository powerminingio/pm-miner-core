// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "freertos/FreeRTOS.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

typedef void *QueueHandle_t;
typedef struct StaticQueue
{
    UBaseType_t depth = 0U;
    UBaseType_t item_size = 0U;
    std::deque<std::vector<uint8_t>> items;
} StaticQueue_t;

inline QueueHandle_t xQueueCreateStatic(UBaseType_t queue_length, UBaseType_t item_size,
                                        uint8_t *storage, StaticQueue_t *queue)
{
    (void)storage;
    if (queue == nullptr || queue_length == 0U || item_size == 0U)
    {
        return nullptr;
    }
    queue->depth = queue_length;
    queue->item_size = item_size;
    queue->items.clear();
    return queue;
}

inline QueueHandle_t xQueueCreate(UBaseType_t queue_length, UBaseType_t item_size)
{
    static StaticQueue_t queues[8];
    static size_t next = 0U;
    if (next >= (sizeof(queues) / sizeof(queues[0])))
    {
        return nullptr;
    }
    StaticQueue_t *queue = &queues[next++];
    return xQueueCreateStatic(queue_length, item_size, nullptr, queue);
}

inline void vQueueDelete(QueueHandle_t queue)
{
    auto *state = static_cast<StaticQueue_t *>(queue);
    if (state != nullptr)
    {
        state->items.clear();
    }
}

inline BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t)
{
    auto *state = static_cast<StaticQueue_t *>(queue);
    if (state == nullptr || item == nullptr || state->items.size() >= state->depth)
    {
        return pdFALSE;
    }
    std::vector<uint8_t> bytes(state->item_size);
    std::memcpy(bytes.data(), item, state->item_size);
    state->items.push_back(bytes);
    return pdTRUE;
}

inline BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t)
{
    auto *state = static_cast<StaticQueue_t *>(queue);
    if (state == nullptr || item == nullptr || state->items.empty())
    {
        return pdFALSE;
    }
    const std::vector<uint8_t> bytes = state->items.front();
    state->items.pop_front();
    std::memcpy(item, bytes.data(), state->item_size);
    return pdTRUE;
}

inline BaseType_t xQueueReset(QueueHandle_t queue)
{
    auto *state = static_cast<StaticQueue_t *>(queue);
    if (state == nullptr)
    {
        return pdFALSE;
    }
    state->items.clear();
    return pdTRUE;
}

inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue)
{
    auto *state = static_cast<StaticQueue_t *>(queue);
    return (state != nullptr) ? static_cast<UBaseType_t>(state->items.size()) : 0U;
}
