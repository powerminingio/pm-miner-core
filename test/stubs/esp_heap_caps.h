// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

static constexpr uint32_t MALLOC_CAP_INTERNAL = 0x01U;
static constexpr uint32_t MALLOC_CAP_8BIT = 0x02U;
static constexpr uint32_t MALLOC_CAP_SPIRAM = 0x04U;
static constexpr uint32_t MALLOC_CAP_DMA = 0x08U;

static inline void *heap_caps_malloc(size_t size, uint32_t /*caps*/)
{
    return std::malloc(size);
}

static inline void heap_caps_free(void *ptr)
{
    std::free(ptr);
}

static inline size_t heap_caps_get_free_size(uint32_t /*caps*/)
{
    return 0U;
}

static inline size_t heap_caps_get_total_size(uint32_t /*caps*/)
{
    return 0U;
}

static inline size_t heap_caps_get_largest_free_block(uint32_t /*caps*/)
{
    return 0U;
}
