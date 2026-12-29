// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file work_queue.h
 * @brief Work Queue for mining work distribution
 *
 * FreeRTOS queue-based work distribution system. Provides a thread-safe
 * queue of MiningWork items built from pool jobs (any IPoolClient). The
 * mining coordinator pushes them (new work, replenishment, the boot prefill)
 * and pops them to dispatch to the ASIC driver.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "asic/asic_interface.h"
#include "core/generated/component_manifest.h"

namespace PMPool
{

/// Default maximum queue depth
static constexpr uint32_t kDefaultMaxQueueDepth = GeneratedConfig::Pool::kDefaultMaxQueueDepth;

/// Default timeout for queue operations in milliseconds
static constexpr uint32_t kDefaultQueueTimeoutMs = 100;

/**
 * @brief Work Queue
 *
 * Thread-safe queue for distributing mining work from the pool connection
 * to the ASIC driver. Uses a FreeRTOS queue internally: push and pop are
 * safe from any task, never from an ISR (they block with a tick timeout).
 *
 * Usage:
 * @code
 *   PMPool::WorkQueue queue;
 *   queue.initialize(4);
 *
 *   // Producer (Stratum client callback)
 *   PMAsic::MiningWork work = {};
 *   queue.pushWork(work);
 *
 *   // Consumer (mining task)
 *   PMAsic::MiningWork received;
 *   if (queue.popWork(&received, 1000) == ESP_OK) {
 *       asic->submitWork(&received);
 *   }
 * @endcode
 */
class WorkQueue
{
  public:
    WorkQueue();
    ~WorkQueue() = default;

    // Delete copy/move constructors and assignment
    WorkQueue(const WorkQueue &) = delete;
    WorkQueue &operator=(const WorkQueue &) = delete;
    WorkQueue(WorkQueue &&) = delete;
    WorkQueue &operator=(WorkQueue &&) = delete;

    /**
     * @brief Initialize the work queue
     *
     * Creates the FreeRTOS queue with the specified maximum depth.
     * Must be called before any other operations.
     *
     * @param max_depth Maximum number of work items in the queue
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t initialize(uint32_t max_depth = kDefaultMaxQueueDepth);

    /**
     * @brief Push mining work onto the queue
     *
     * Adds a new work item to the back of the queue. If the queue stays full
     * for the whole timeout_ms, the oldest item is then discarded and the new
     * one enqueued in its place (overflow behaviour).
     *
     * @param work Mining work to enqueue
     * @param timeout_ms Time to wait for a free slot before discarding the
     *        oldest item (milliseconds)
     * @return ESP_OK when the item was enqueued (also after discarding the
     *         oldest), ESP_ERR_TIMEOUT only if the retry after the discard
     *         fails, ESP_ERR_INVALID_STATE if not initialized
     */
    esp_err_t pushWork(const PMAsic::MiningWork &work,
                       uint32_t timeout_ms = kDefaultQueueTimeoutMs);

    /**
     * @brief Pop mining work from the queue
     *
     * Retrieves and removes the oldest work item from the queue.
     * Blocks for up to timeout_ms if the queue is empty.
     *
     * @param work Output work item
     * @param timeout_ms Maximum time to wait for work (milliseconds)
     * @return ESP_OK if work retrieved, ESP_ERR_TIMEOUT if no work available,
     *         error code otherwise
     */
    esp_err_t popWork(PMAsic::MiningWork *work, uint32_t timeout_ms = kDefaultQueueTimeoutMs);

    /**
     * @brief Flush all work from the queue
     *
     * Removes all pending work items. Typically called when a clean_jobs
     * notification is received from the pool.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t flush();

    /**
     * @brief Get current number of items in the queue
     * @return Number of work items currently in the queue
     */
    uint32_t getQueueDepth() const;

  private:
    static constexpr uint32_t kStaticMaxQueueDepth = kDefaultMaxQueueDepth;

    StaticQueue_t queue_storage_ = {};
    uint8_t queue_buffer_[kStaticMaxQueueDepth * sizeof(PMAsic::MiningWork)] = {};
    QueueHandle_t queue_; ///< FreeRTOS queue handle
    bool initialized_;    ///< Initialization state
};

} // namespace PMPool
