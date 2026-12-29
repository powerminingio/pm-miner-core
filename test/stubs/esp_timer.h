// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF esp_timer.h stub for host tests
#pragma once

#include <cstdint>

namespace test_stubs
{
namespace timer
{

inline int64_t &now_us()
{
    static int64_t value = 0;
    return value;
}

inline void setTimeUs(int64_t value)
{
    now_us() = value;
}

inline void advanceTimeUs(int64_t delta)
{
    now_us() += delta;
}

} // namespace timer
} // namespace test_stubs

inline int64_t esp_timer_get_time(void)
{
    return test_stubs::timer::now_us();
}
