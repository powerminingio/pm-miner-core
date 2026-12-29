// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file uart_fixture.h
 * @brief Scripted-UART fixture shared by the UART ASIC driver suites
 *
 * One bus factory and an RAII environment that resets the bus registry, the UART
 * driver stub and every shared stub (stub_env.h) around each test.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "stub_env.h"
#include "driver/uart.h"
#include "pm_hal/uart_bus.h"

#include <cstdint>

namespace test_fixture
{

/// RAII: bus registry and UART stub reset, shared stubs reset; registry emptied on exit.
class UartStubEnv
{
  public:
    UartStubEnv()
    {
        PMHAL::UartBus::destroyAll();
        test_stubs::uart::reset();
        resetSharedStubs();
    }

    ~UartStubEnv()
    {
        PMHAL::UartBus::destroyAll();
    }

    UartStubEnv(const UartStubEnv &) = delete;
    UartStubEnv &operator=(const UartStubEnv &) = delete;
};

/// A UART bus on the stub driver (UART_NUM_1, default buffer size).
inline PMHAL::UartBus *createUartBus(const char *id = "uart1", uint32_t baud = 115200U)
{
    PMHAL::UartBusConfig cfg = {};
    cfg.tx_pin = 17;
    cfg.rx_pin = 18;
    cfg.baud_rate = baud;
    cfg.port = UART_NUM_1;
    return PMHAL::UartBus::create(id, cfg);
}

} // namespace test_fixture
