// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fake_voltage_regulator.h
 * @brief Configurable IVoltageRegulator fake for host tests
 *
 * Implements every pure virtual of IVoltageRegulator (and IComponent) from
 * public knobs. Optional virtuals are deliberately not overridden, so the fake
 * reports the interface defaults (including getOutputPower() = V x I); a test
 * that needs one answered differently subclasses the fake and overrides just
 * that method.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "voltage_regulator/vr_interface.h"

#include <cstdint>

namespace PMTestFakes
{

class FakeVoltageRegulator : public PMVoltageRegulator::IVoltageRegulator
{
  public:
    // ===== Knobs =====
    const char *name = "fake_vr";
    bool running = true;
    uint32_t voltage_mv = 1000U;       ///< setVoltage() stores here
    uint32_t current_limit_ma = 0U;    ///< setCurrentLimit() stores here
    bool enabled = true;               ///< enable() / disable() set it
    float output_voltage_v = 1.0f;
    float output_current_a = 10.0f;
    float temperature_c = 35.0f;
    uint16_t faults = 0U;
    PMVoltageRegulator::VRStatus status = PMVoltageRegulator::VRStatus::READY;

    // ===== Call counters =====
    mutable uint32_t temperature_reads = 0U;

    const char *getName() const override
    {
        return name;
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return running;
    }

    esp_err_t setVoltage(uint32_t new_voltage_mv) override
    {
        voltage_mv = new_voltage_mv;
        return ESP_OK;
    }
    uint32_t getVoltage() const override
    {
        return voltage_mv;
    }
    esp_err_t setCurrentLimit(uint32_t current_ma) override
    {
        current_limit_ma = current_ma;
        return ESP_OK;
    }
    esp_err_t enable() override
    {
        enabled = true;
        return ESP_OK;
    }
    esp_err_t disable() override
    {
        enabled = false;
        return ESP_OK;
    }
    bool isEnabled() const override
    {
        return enabled;
    }
    float getOutputVoltage() const override
    {
        return output_voltage_v;
    }
    float getOutputCurrent() const override
    {
        return output_current_a;
    }
    float getTemperature() const override
    {
        temperature_reads++;
        return temperature_c;
    }
    bool isFaulted() const override
    {
        return faults != 0U;
    }
    uint16_t getFaults() const override
    {
        return faults;
    }
    esp_err_t clearFaults() override
    {
        faults = 0U;
        return ESP_OK;
    }
    esp_err_t waitForPowerGood(uint32_t) override
    {
        return ESP_OK;
    }
    PMVoltageRegulator::VRStatus getStatus() const override
    {
        return status;
    }
};

} // namespace PMTestFakes
