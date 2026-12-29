// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file temp_sensor_adapters.cpp
 * @brief Temperature sensor adapter implementations
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "temp_sensor_adapters.h"
#include "core/fault_injection.h"
#include <cmath>
#include <cstdio>

namespace PMMain
{

// ===== PassiveTempSensorAdapter =====

PassiveTempSensorAdapter::PassiveTempSensorAdapter(const char *name) : name_()
{
    if (name == nullptr)
    {
        name_[0] = '\0';
    }
    else
    {
        (void)std::snprintf(name_, sizeof(name_), "%s", name);
    }
}

const char *PassiveTempSensorAdapter::getName() const
{
    return name_;
}

esp_err_t PassiveTempSensorAdapter::initialize()
{
    return ESP_OK; // the VR or ASIC is managed elsewhere
}

esp_err_t PassiveTempSensorAdapter::start()
{
    return ESP_OK;
}

esp_err_t PassiveTempSensorAdapter::stop()
{
    return ESP_OK;
}

// ===== VRTempAdapter =====

VRTempAdapter::VRTempAdapter(const char *name, PMVoltageRegulator::IVoltageRegulator *vr)
    : PassiveTempSensorAdapter(name), vr_(vr)
{
}

bool VRTempAdapter::isRunning() const
{
    return vr_ != nullptr && vr_->isRunning();
}

float VRTempAdapter::getTemperature() const
{
    if (vr_ == nullptr || !vr_->isRunning())
    {
        return NAN;
    }
    float temp = vr_->getTemperature();
    // VR returns negative on error; convert to NAN for thermal controller
    if (temp < 0.0f)
    {
        return NAN;
    }
    return temp;
}

bool VRTempAdapter::isValid() const
{
    // Check VR state without performing a temperature read.
    // getTemperature() is called separately by the thermal controller;
    // calling it here would double the I2C transaction count per cycle.
    // Mirrors AsicTempAdapter::isValid().
    return vr_ != nullptr && vr_->isRunning();
}

// ===== AsicTempAdapter =====

AsicTempAdapter::AsicTempAdapter(const char *name, PMAsic::IAsicDriver *asic)
    : PassiveTempSensorAdapter(name), asic_(asic)
{
}

bool AsicTempAdapter::isRunning() const
{
    return asic_ != nullptr && asic_->isRunning();
}

float AsicTempAdapter::getTemperature() const
{
    if ((asic_ == nullptr) || PMCore::faultInjected(PMCore::InjectedFault::ASIC_TEMP_INVALID))
    {
        return NAN;
    }

    PMAsic::AsicStatus status = asic_->getStatus();
    if (status == PMAsic::AsicStatus::UNINITIALIZED)
    {
        return NAN;
    }

    // Return max temperature across all chips on the chain
    uint8_t count = asic_->getChipCount();
    if (count == 0)
    {
        return NAN;
    }

    float max_temp = -999.0f;
    bool any_valid = false;
    for (uint8_t i = 0; i < count; i++)
    {
        float t = asic_->getChipTemperature(i);
        if (t >= 0.0f)
        {
            if (t > max_temp)
            {
                max_temp = t;
            }
            any_valid = true;
        }
    }

    return any_valid ? max_temp : NAN;
}

bool AsicTempAdapter::isValid() const
{
    if (asic_ == nullptr)
    {
        return false;
    }
    // Check ASIC status without performing temperature reads.
    // getTemperature() is called separately by the thermal controller;
    // calling it here would double the UART transaction count per cycle.
    PMAsic::AsicStatus status = asic_->getStatus();
    return status != PMAsic::AsicStatus::UNINITIALIZED && status != PMAsic::AsicStatus::ERROR;
}

} // namespace PMMain
