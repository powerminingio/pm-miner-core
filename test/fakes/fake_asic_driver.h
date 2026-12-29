// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fake_asic_driver.h
 * @brief Configurable IAsicDriver fake for host tests
 *
 * Implements every pure virtual of IAsicDriver (and IComponent) from public
 * knobs, and counts the calls a test may want to check. Optional virtuals are
 * deliberately not overridden, so the fake reports the interface defaults; a
 * test that needs one answered differently subclasses the fake and overrides
 * just that method.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"

#include <cstdint>

namespace PMTestFakes
{

class FakeAsicDriver : public PMAsic::IAsicDriver
{
  public:
    static constexpr uint8_t kMaxChips = 8U;

    // ===== Knobs =====
    const char *name = "fake_asic";
    const char *chip_model = "FAKE";
    bool running = true;
    esp_err_t start_result = ESP_OK;
    uint32_t frequency_mhz = 500U; ///< setFrequency() stores here
    PMAsic::AsicStatus status = PMAsic::AsicStatus::IDLE;
    uint64_t hashrate = 0U;
    uint8_t chip_count = 1U;
    /// Per-chip temperatures; a negative value stands in for a driver error sentinel.
    float chip_temps[kMaxChips] = {-1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f};

    // ===== Call counters =====
    int initializes = 0;
    int starts = 0;
    int stops = 0;
    int submits = 0;
    int flushes = 0;
    int resets = 0;

    const char *getName() const override
    {
        return name;
    }
    esp_err_t initialize() override
    {
        initializes++;
        return ESP_OK;
    }
    esp_err_t start() override
    {
        starts++;
        return start_result;
    }
    esp_err_t stop() override
    {
        stops++;
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return running;
    }

    esp_err_t setFrequency(uint32_t freq_mhz) override
    {
        frequency_mhz = freq_mhz;
        return ESP_OK;
    }
    uint32_t getFrequency() const override
    {
        return frequency_mhz;
    }
    esp_err_t submitWork(const PMAsic::MiningWork *) override
    {
        submits++;
        return ESP_OK;
    }
    esp_err_t pollResults(PMAsic::MiningResult *, uint32_t) override
    {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t flushWork() override
    {
        flushes++;
        return ESP_OK;
    }
    PMAsic::AsicStatus getStatus() const override
    {
        return status;
    }
    uint64_t getHashrate() const override
    {
        return hashrate;
    }
    esp_err_t getStatistics(PMAsic::AsicStats *) const override
    {
        return ESP_OK;
    }
    float getChipTemperature(uint8_t chip_index) const override
    {
        return ((chip_index < chip_count) && (chip_index < kMaxChips)) ? chip_temps[chip_index]
                                                                      : -1.0f;
    }
    uint8_t getChipCount() const override
    {
        return chip_count;
    }
    const char *getChipModel() const override
    {
        return chip_model;
    }
    const char *getDriverVersion() const override
    {
        return "1.0";
    }
    const char *getHardwareRevision() const override
    {
        return "A";
    }
    esp_err_t selfTest() override
    {
        return ESP_OK;
    }
    esp_err_t reset() override
    {
        resets++;
        return ESP_OK;
    }
};

} // namespace PMTestFakes
