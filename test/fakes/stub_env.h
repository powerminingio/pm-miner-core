// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stub_env.h
 * @brief Per-test reset of the shared header-only host stubs
 *
 * Every driver suite starts each test from the same clean state: GPIO, FreeRTOS
 * delays / tasks / tick, semaphores and the esp_timer clock. The bus fixtures
 * (i2c_fixture.h, uart_fixture.h) add their bus registry on top.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace test_fixture
{

/// Reset every shared stub a driver suite touches.
inline void resetSharedStubs()
{
    test_stubs::gpio::reset();
    test_stubs::freertos::resetDelays();
    test_stubs::freertos::resetTasks();
    resetHostTickCount();
    test_stubs::semaphore::reset();
    test_stubs::timer::setTimeUs(0);
}

/// RAII: shared stubs reset on construction.
class StubEnv
{
  public:
    StubEnv()
    {
        resetSharedStubs();
    }
};

} // namespace test_fixture
