// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file work_queue.cpp
 * @brief Work Queue implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "work_queue.h"
#include "esp_log.h"

static const char *TAG = "WorkQueue";

namespace PMPool
{

// ============================================================================
// Construction
// ============================================================================

WorkQueue::WorkQueue() : queue_(nullptr), initialized_(false)
{
}

// ============================================================================
// Lifecycle
// ============================================================================

esp_err_t WorkQueue::initialize(uint32_t max_depth)
{
    if (initialized_)
    {
        ESP_LOGW(TAG, "Already initialized");
        return ESP_OK;
    }

    if (max_depth == 0)
    {
        ESP_LOGE(TAG, "Invalid max depth: 0");
        return ESP_ERR_INVALID_ARG;
    }
    if (max_depth > kStaticMaxQueueDepth)
    {
        ESP_LOGE(TAG, "Invalid max depth: %lu (static max=%lu)",
                 static_cast<unsigned long>(max_depth),
                 static_cast<unsigned long>(kStaticMaxQueueDepth));
        return ESP_ERR_INVALID_ARG;
    }

    // Create FreeRTOS queue
    queue_ = xQueueCreateStatic(max_depth, sizeof(PMAsic::MiningWork), queue_buffer_,
                                &queue_storage_);
    if (queue_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create queue (depth=%lu)", static_cast<unsigned long>(max_depth));
        return ESP_ERR_NO_MEM;
    }

    initialized_ = true;

    ESP_LOGI(TAG, "Work queue initialized (max_depth=%lu)", static_cast<unsigned long>(max_depth));

    return ESP_OK;
}

// ============================================================================
// Queue Operations
// ============================================================================

esp_err_t WorkQueue::pushWork(const PMAsic::MiningWork &work, uint32_t timeout_ms)
{
    if (!initialized_)
    {
        ESP_LOGE(TAG, "Not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    // Try to send to queue
    BaseType_t result = xQueueSend(queue_, &work, pdMS_TO_TICKS(timeout_ms));

    if (result == pdTRUE)
    {
        ESP_LOGD(TAG, "Work pushed (job_id=%08lx, depth=%lu)",
                 static_cast<unsigned long>(work.job_id),
                 static_cast<unsigned long>(getQueueDepth()));
        return ESP_OK;
    }

    // Queue is full - discard oldest item to make room
    PMAsic::MiningWork discarded;
    if (xQueueReceive(queue_, &discarded, 0) == pdTRUE)
    {
        ESP_LOGW(TAG, "Queue full, discarding oldest work (job_id=%08lx)",
                 static_cast<unsigned long>(discarded.job_id));

        // Now try again - should succeed since we freed a slot
        result = xQueueSend(queue_, &work, 0);
        if (result == pdTRUE)
        {
            return ESP_OK;
        }
    }

    ESP_LOGW(TAG, "Failed to push work after overflow handling");
    return ESP_ERR_TIMEOUT;
}

esp_err_t WorkQueue::popWork(PMAsic::MiningWork *work, uint32_t timeout_ms)
{
    if (!initialized_)
    {
        ESP_LOGE(TAG, "Not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (work == nullptr)
    {
        ESP_LOGE(TAG, "Output pointer is null");
        return ESP_ERR_INVALID_ARG;
    }

    BaseType_t result = xQueueReceive(queue_, work, pdMS_TO_TICKS(timeout_ms));

    if (result == pdTRUE)
    {
        ESP_LOGD(TAG, "Work popped (job_id=%08lx, remaining=%lu)",
                 static_cast<unsigned long>(work->job_id),
                 static_cast<unsigned long>(getQueueDepth()));
        return ESP_OK;
    }

    return ESP_ERR_TIMEOUT;
}

esp_err_t WorkQueue::flush()
{
    if (!initialized_)
    {
        ESP_LOGE(TAG, "Not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t flushed = 0;
    PMAsic::MiningWork discarded;

    while (xQueueReceive(queue_, &discarded, 0) == pdTRUE)
    {
        flushed++;
    }

    if (flushed > 0)
    {
        ESP_LOGI(TAG, "Flushed %lu work items", static_cast<unsigned long>(flushed));
    }

    return ESP_OK;
}

// ============================================================================
// Status Queries
// ============================================================================

uint32_t WorkQueue::getQueueDepth() const
{
    if (!initialized_ || queue_ == nullptr)
    {
        return 0;
    }
    return static_cast<uint32_t>(uxQueueMessagesWaiting(queue_));
}

} // namespace PMPool
