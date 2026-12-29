// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i2c_fixture.h
 * @brief Scripted-I2C fixture shared by the I2C driver suites
 *
 * One bus factory, the write-history helpers and an RAII environment that resets
 * the bus registry and every shared stub (stub_env.h) around each test.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "../host_test.h"
#include "stub_env.h"
#include "pm_hal/i2c_bus.h"

#include <cstdint>
#include <vector>

namespace test_fixture
{

/// RAII: bus registry emptied and shared stubs reset on construction; registry emptied on exit.
class I2cStubEnv
{
  public:
    I2cStubEnv()
    {
        PMHAL::I2CBus::destroyAll();
        resetSharedStubs();
    }

    ~I2cStubEnv()
    {
        PMHAL::I2CBus::destroyAll();
    }

    I2cStubEnv(const I2cStubEnv &) = delete;
    I2cStubEnv &operator=(const I2cStubEnv &) = delete;
};

/// A scripted bus with an empty history. Pins and frequency are not checked by any suite.
inline PMHAL::I2CBus *createI2cBus(const char *id = "i2c0")
{
    PMHAL::I2CBusConfig cfg = {};
    cfg.sda_pin = 8;
    cfg.scl_pin = 9;
    cfg.frequency = 400000U;
    cfg.pullup_enable = true;
    cfg.port = I2C_NUM_0;
    PMHAL::I2CBus *bus = PMHAL::I2CBus::create(id, cfg);
    if (bus != nullptr)
    {
        bus->reset();
    }
    return bus;
}

/// The most recent write; fails the test when there is none.
inline const PMHAL::I2CBus::WriteOp &lastWrite(const PMHAL::I2CBus *bus)
{
    const auto &writes = bus->writeHistory();
    ASSERT_TRUE(!writes.empty());
    return writes.back();
}

/// True when a one-byte register write `reg <- value` is in the history.
inline bool hasWrite8(const std::vector<PMHAL::I2CBus::WriteOp> &writes, uint8_t reg,
                      uint8_t value)
{
    for (const auto &w : writes)
    {
        if (w.data.size() == 2U && w.data[0] == reg && w.data[1] == value)
        {
            return true;
        }
    }
    return false;
}

/// True when a little-endian word write `reg <- value` is in the history.
inline bool hasWrite16(const std::vector<PMHAL::I2CBus::WriteOp> &writes, uint8_t reg,
                       uint16_t value)
{
    const uint8_t lo = static_cast<uint8_t>(value & 0xFFU);
    const uint8_t hi = static_cast<uint8_t>((value >> 8) & 0xFFU);
    for (const auto &w : writes)
    {
        if (w.data.size() == 3U && w.data[0] == reg && w.data[1] == lo && w.data[2] == hi)
        {
            return true;
        }
    }
    return false;
}

/// The first write that starts with `reg`, or nullptr.
inline const PMHAL::I2CBus::WriteOp *findWrite(const PMHAL::I2CBus *bus, uint8_t reg)
{
    for (const auto &write : bus->writeHistory())
    {
        if (!write.data.empty() && write.data[0] == reg)
        {
            return &write;
        }
    }
    return nullptr;
}

/// True when any write starts with `reg`.
inline bool hasWrite(const PMHAL::I2CBus *bus, uint8_t reg)
{
    return findWrite(bus, reg) != nullptr;
}

} // namespace test_fixture
