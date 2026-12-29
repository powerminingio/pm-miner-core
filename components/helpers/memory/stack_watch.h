// SPDX-License-Identifier: GPL-3.0-only
#pragma once

/**
 * @file stack_watch.h
 * @brief A task's stack low-water state for PMHelpers::logCurrentTaskStackWatermark()
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include <cstdint>

namespace PMHelpers
{

/** The least free stack seen so far, and when the stack may be scanned again. */
struct StackWatch
{
    uint32_t min_free_bytes = UINT32_MAX;
    int64_t next_scan_us = 0;
};

} // namespace PMHelpers
