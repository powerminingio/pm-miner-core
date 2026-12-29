// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file heap_caps_helper.h
 * @brief Heap capability allocation helpers.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "helpers/memory/stack_watch.h"
#include "esp_err.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace PMHelpers
{

enum class TaskMemoryDomain
{
    Ui,
    Mining,
    CacheSafe,
};

// Force internal BSS for static task stacks on boards with allow_bss_external.
#define INTERNAL_STACK_BSS_ATTR DRAM_ATTR

struct HeapSnapshot
{
    size_t internal_free = 0U;
    size_t internal_largest = 0U;
    size_t internal_dma_free = 0U;
    size_t internal_dma_largest = 0U;
    size_t spiram_free = 0U;
    size_t spiram_largest = 0U;
};

static inline HeapSnapshot captureHeapSnapshot()
{
    HeapSnapshot snapshot = {};
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t internal_dma_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA;
    snapshot.internal_free = heap_caps_get_free_size(internal_caps);
    snapshot.internal_largest = heap_caps_get_largest_free_block(internal_caps);
    snapshot.internal_dma_free = heap_caps_get_free_size(internal_dma_caps);
    snapshot.internal_dma_largest = heap_caps_get_largest_free_block(internal_dma_caps);

#if CONFIG_SPIRAM
    snapshot.spiram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    snapshot.spiram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
#endif

    return snapshot;
}

static inline void formatHeapSnapshot(const HeapSnapshot &snapshot, char *out, size_t out_len)
{
    if (out == nullptr || out_len == 0U)
    {
        return;
    }

#if CONFIG_SPIRAM
    (void)std::snprintf(out, out_len,
                        "internal free=%u largest=%u dma_free=%u dma_largest=%u | "
                        "spiram free=%u largest=%u",
                        static_cast<unsigned>(snapshot.internal_free),
                        static_cast<unsigned>(snapshot.internal_largest),
                        static_cast<unsigned>(snapshot.internal_dma_free),
                        static_cast<unsigned>(snapshot.internal_dma_largest),
                        static_cast<unsigned>(snapshot.spiram_free),
                        static_cast<unsigned>(snapshot.spiram_largest));
#else
    (void)std::snprintf(out, out_len,
                        "internal free=%u largest=%u dma_free=%u dma_largest=%u",
                        static_cast<unsigned>(snapshot.internal_free),
                        static_cast<unsigned>(snapshot.internal_largest),
                        static_cast<unsigned>(snapshot.internal_dma_free),
                        static_cast<unsigned>(snapshot.internal_dma_largest));
#endif
}

/**
 * @brief Lowest internal-DRAM figures observed since boot.
 *
 * Internal DRAM is the pool that actually runs out on PSRAM boards, and it is
 * invisible in esp_get_free_heap_size() because that total is dominated by
 * external RAM. A dip lasting less than one sampling interval is what kills the
 * board, so the floor is recorded here rather than left to whoever happens to
 * be polling.
 */
struct InternalHeapFloor
{
    size_t free_min = 0U;
    size_t largest_min = 0U;
    size_t dma_free_min = 0U;
    size_t dma_largest_min = 0U;
    bool valid = false; ///< False until the first sample is folded in.
};

/** Internal free below this is a warning: little room left for small allocations. */
static constexpr size_t kInternalHeapWarnBytes = 10240U;

/** Internal free below this is an error: allocation failures are imminent. */
static constexpr size_t kInternalHeapCriticalBytes = 6144U;

/**
 * @brief Fold a snapshot into the run's internal-DRAM low-water record.
 *
 * Logs when a new low is set below the warn/critical thresholds. Because the
 * record is monotonically decreasing, that is self-rate-limiting: a board
 * sitting at a low-but-stable figure warns once rather than every interval.
 * The current figure stays visible in the periodic stats line regardless.
 *
 * Thresholds deliberately do not cover internal_largest. On the Bitcube carrier
 * the largest free internal block sits at ~7.5 KB in normal steady state on
 * both boards, so a threshold there would fire continuously.
 */
void noteInternalHeapFloor(const HeapSnapshot &snapshot);

/** @brief Lowest internal-DRAM figures seen since boot. */
InternalHeapFloor getInternalHeapFloor();

/**
 * @brief Log every task's stack low-water mark, for right-sizing stacks.
 *
 * Stacks can only be cut against evidence, and the evidence is each task's worst-case usage over a
 * long run. FreeRTOS maintains the watermark monotonically, so the last dump of a long run is the
 * one to size against.
 *
 * Values are in **bytes** on this target, directly comparable to the
 * GeneratedConfig::*StackSize constants — do not convert (DEVELOPER.md section 12).
 *
 * Requires CONFIG_FREERTOS_USE_TRACE_FACILITY.
 */
void logAllTaskStackWatermarks(const char *tag);

static inline size_t getExternalRamSizeBytes()
{
#if CONFIG_SPIRAM
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
#else
    return 0U;
#endif
}

static inline bool hasExternalRam()
{
    return getExternalRamSizeBytes() > 0U;
}

static inline bool isExternalRamPointer(const void *ptr)
{
#if CONFIG_SPIRAM
    return esp_ptr_external_ram(ptr);
#else
    (void)ptr;
    return false;
#endif
}

static inline uint32_t internalTaskStackCaps()
{
    return MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
}

static inline uint32_t spiramTaskStackCaps()
{
#if CONFIG_SPIRAM
    return MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
    return internalTaskStackCaps();
#endif
}

static inline uint32_t taskStackCapsCacheSafe()
{
    return internalTaskStackCaps();
}

static inline uint32_t taskStackCapsPrimary(TaskMemoryDomain domain)
{
    switch (domain)
    {
    case TaskMemoryDomain::Ui:
        return hasExternalRam() ? spiramTaskStackCaps() : internalTaskStackCaps();
    case TaskMemoryDomain::Mining:
    case TaskMemoryDomain::CacheSafe:
        return internalTaskStackCaps();
    default:
        return internalTaskStackCaps();
    }
}

static inline uint32_t taskStackCapsFallback(TaskMemoryDomain domain)
{
    switch (domain)
    {
    case TaskMemoryDomain::Ui:
        return internalTaskStackCaps();
    case TaskMemoryDomain::Mining:
        return hasExternalRam() ? spiramTaskStackCaps() : internalTaskStackCaps();
    case TaskMemoryDomain::CacheSafe:
        return internalTaskStackCaps();
    default:
        return internalTaskStackCaps();
    }
}

static inline bool taskStackDomainAllowsFallback(TaskMemoryDomain domain)
{
    return domain != TaskMemoryDomain::CacheSafe;
}

void logTaskCreateFailure(const char *task_name, TaskMemoryDomain domain);
/**
 * @brief Log the calling task's stack low-water mark when it sinks, at most once per 10 s per watch
 *
 * The scan walks the task's whole unused stack a byte at a time; called on every loop of a fast
 * task it costs a noticeable part of a core. The mark only ever sinks, so a scan
 * every 10 s still catches every excursion. A null @p watch scans and logs on every call.
 */
void logCurrentTaskStackWatermark(const char *tag, const char *task_name, uint32_t stack_size_bytes,
                                  StackWatch *watch);

TaskHandle_t createTaskWithDomain(TaskFunction_t fn, const char *name, uint32_t stack_size_bytes,
                                  void *arg, UBaseType_t priority, TaskMemoryDomain domain,
                                  esp_err_t *out_err);

TaskHandle_t createPinnedTaskWithDomain(TaskFunction_t fn, const char *name,
                                        uint32_t stack_size_bytes, void *arg,
                                        UBaseType_t priority, BaseType_t core_id,
                                        TaskMemoryDomain domain, esp_err_t *out_err);

void deleteTaskWithDomain(TaskHandle_t task_handle);

static inline void *heapCapsMallocPreferExternal(size_t size, bool require_dma)
{
    if (size == 0U)
    {
        return nullptr;
    }

#if CONFIG_SPIRAM
    if (hasExternalRam())
    {
#if !SOC_PSRAM_DMA_CAPABLE
        if (!require_dma)
        {
#endif
        uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#if SOC_PSRAM_DMA_CAPABLE
        if (require_dma)
        {
            caps |= MALLOC_CAP_DMA;
        }
#else
        (void)require_dma;
#endif
        void *ptr = heap_caps_malloc(size, caps);
        if (ptr != nullptr)
        {
            return ptr;
        }
#if !SOC_PSRAM_DMA_CAPABLE
        }
#endif
    }
#endif

    uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (require_dma)
    {
        internal_caps |= MALLOC_CAP_DMA;
    }

    void *ptr = heap_caps_malloc(size, internal_caps);
    return ptr;
}

} // namespace PMHelpers
