// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_stack_watch.cpp
 * @brief The stack low-water scan runs at most once every 10 s per watch
 */

#include "helpers/memory/heap_caps_helper.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host_test.h"

namespace
{

uint32_t scans()
{
    return test_stubs::freertos::taskState().stack_watermark_calls;
}

void reset()
{
    test_stubs::freertos::resetTasks();
    test_stubs::timer::setTimeUs(5000);
}

} // namespace

TEST(a_watch_scans_the_stack_at_most_once_every_ten_seconds)
{
    // asic_cmd called this ~670 times a second, each a byte-by-byte walk of its free stack.
    reset();
    PMHelpers::StackWatch watch;
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, &watch);
    ASSERT_EQ(scans(), 1U);
    ASSERT_EQ(watch.min_free_bytes, 1024U);
    for (int i = 0; i < 1000; i++)
    {
        test_stubs::timer::advanceTimeUs(9000);
        PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, &watch);
    }
    ASSERT_EQ(scans(), 1U);  // 9 s later: still the first scan
    test_stubs::timer::advanceTimeUs(1000000);
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, &watch);
    ASSERT_EQ(scans(), 2U);
}

TEST(a_deeper_mark_is_caught_at_the_next_scan)
{
    reset();
    PMHelpers::StackWatch watch;
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, &watch);
    test_stubs::freertos::taskState().stack_watermark = 512U;
    test_stubs::timer::advanceTimeUs(10000000);
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, &watch);
    ASSERT_EQ(watch.min_free_bytes, 512U);
}

TEST(each_watch_has_its_own_clock)
{
    reset();
    PMHelpers::StackWatch a;
    PMHelpers::StackWatch b;
    PMHelpers::logCurrentTaskStackWatermark("t", "a", 8192U, &a);
    PMHelpers::logCurrentTaskStackWatermark("t", "b", 8192U, &b);
    ASSERT_EQ(scans(), 2U);
}

TEST(no_watch_scans_on_every_call)
{
    reset();
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, nullptr);
    PMHelpers::logCurrentTaskStackWatermark("t", "task", 8192U, nullptr);
    ASSERT_EQ(scans(), 2U);
}

PM_HOST_TEST_MAIN()
