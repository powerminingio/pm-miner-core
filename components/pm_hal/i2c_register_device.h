// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i2c_register_device.h
 * @brief One register-mapped device on a shared I2C bus
 *
 * The attach / register read-write / detach sequence shared by the thermal I2C drivers (EMC2101,
 * EMC2302, TMP1075). Register numbers are 8-bit; values are one byte or a big-endian 16-bit word.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "pm_hal/i2c_bus.h"
#include "esp_err.h"
#include <cstdint>

namespace PMHAL
{

/**
 * @brief A device handle on a named I2C bus, removed from the bus on destruction
 *
 * attach() logs its own failures under the caller's tag. The register calls do not log:
 * each driver reports a failed transfer in its own words (or not at all).
 */
class I2cRegisterDevice
{
  public:
    /// Lowest and highest 7-bit address a device may use (0x00..0x07 and 0x78..0x7F are reserved).
    static constexpr uint8_t kAddressMin = 0x08U;
    static constexpr uint8_t kAddressMax = 0x77U;

    I2cRegisterDevice() = default;
    ~I2cRegisterDevice();

    I2cRegisterDevice(const I2cRegisterDevice &) = delete;
    I2cRegisterDevice &operator=(const I2cRegisterDevice &) = delete;

    /**
     * @brief Check the bus id and address, look the bus up and add the device to it
     *
     * @param bus_id  Board bus identifier (I2CBus::get)
     * @param address 7-bit device address, 0x08..0x77
     * @param tag     Log tag of the calling driver
     * @return ESP_ERR_INVALID_ARG for a null bus id or a reserved address, ESP_ERR_NOT_FOUND
     *         for an unknown bus, otherwise the result of I2CBus::addDevice
     */
    esp_err_t attach(const char *bus_id, uint8_t address, const char *tag);

    /// Remove the device from its bus, if one was added. Safe to call more than once.
    void detach();

    /// True once attach() added the device and until detach().
    bool isAttached() const;

    /// Register-pointer write, then a one-byte read.
    esp_err_t read8(uint8_t reg, uint8_t *value) const;

    /// One two-byte write: register, value.
    esp_err_t write8(uint8_t reg, uint8_t value);

    /// Register-pointer write, then a two-byte read, most significant byte first.
    esp_err_t read16BE(uint8_t reg, uint16_t *value) const;

    /// One three-byte write: register, value high byte, value low byte.
    esp_err_t write16BE(uint8_t reg, uint16_t value);

  private:
    I2CBus *bus_ = nullptr;
    i2c_master_dev_handle_t handle_ = nullptr;
};

} // namespace PMHAL
