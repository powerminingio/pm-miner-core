// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i2c_register_device.cpp
 * @brief One register-mapped device on a shared I2C bus
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pm_hal/i2c_register_device.h"
#include "esp_log.h"

namespace PMHAL
{

I2cRegisterDevice::~I2cRegisterDevice()
{
    detach();
}

esp_err_t I2cRegisterDevice::attach(const char *bus_id, uint8_t address, const char *tag)
{
    if (bus_id == nullptr)
    {
        ESP_LOGE(tag, "I2C bus ID is null");
        return ESP_ERR_INVALID_ARG;
    }
    if ((address < kAddressMin) || (address > kAddressMax))
    {
        ESP_LOGE(tag, "Invalid I2C address 0x%02X (must be 0x08..0x77)", address);
        return ESP_ERR_INVALID_ARG;
    }

    bus_ = I2CBus::get(bus_id);
    if (bus_ == nullptr)
    {
        ESP_LOGE(tag, "I2C bus '%s' not found", bus_id);
        return ESP_ERR_NOT_FOUND;
    }

    const esp_err_t err = bus_->addDevice(address, &handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(tag, "Failed to add device to I2C bus: %s", esp_err_to_name(err));
    }
    return err;
}

void I2cRegisterDevice::detach()
{
    if ((handle_ != nullptr) && (bus_ != nullptr))
    {
        (void)bus_->removeDevice(handle_);
    }
    handle_ = nullptr;
}

bool I2cRegisterDevice::isAttached() const
{
    return (bus_ != nullptr) && (handle_ != nullptr);
}

esp_err_t I2cRegisterDevice::read8(uint8_t reg, uint8_t *value) const
{
    if (!isAttached())
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    return bus_->writeRead(handle_, &reg, 1U, value, 1U);
}

esp_err_t I2cRegisterDevice::write8(uint8_t reg, uint8_t value)
{
    if (!isAttached())
    {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t buf[2] = {reg, value};
    return bus_->write(handle_, buf, sizeof(buf));
}

esp_err_t I2cRegisterDevice::read16BE(uint8_t reg, uint16_t *value) const
{
    if (!isAttached())
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t data[2] = {0U, 0U};
    const esp_err_t err = bus_->writeRead(handle_, &reg, 1U, data, sizeof(data));
    if (err != ESP_OK)
    {
        return err;
    }

    *value = static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8U) | data[1]);
    return ESP_OK;
}

esp_err_t I2cRegisterDevice::write16BE(uint8_t reg, uint16_t value)
{
    if (!isAttached())
    {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t buf[3] = {
        reg,
        static_cast<uint8_t>((value >> 8U) & 0xFFU),
        static_cast<uint8_t>(value & 0xFFU),
    };
    return bus_->write(handle_, buf, sizeof(buf));
}

} // namespace PMHAL
