// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file emc2302_driver.h
 * @brief EMC2302 I2C fan controller driver
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/fan_interface.h"
#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "pm_hal/i2c_register_device.h"
#include "esp_err.h"
#include <cstdint>

namespace PMThermal
{

namespace EMC2302Reg
{
static constexpr uint8_t FAN_DRIVE_FAIL_STATUS = 0x27; ///< Fan drive fail status bits
static constexpr uint8_t PWM_POLARITY = 0x2A;          ///< PWM polarity bits
static constexpr uint8_t OUTPUT_CONFIG = 0x2B;         ///< PWM output type
static constexpr uint8_t BASE_FREQ_F123 = 0x2D;        ///< PWM base frequency for fan1/2/3
static constexpr uint8_t PRODUCT_ID = 0xFD;            ///< Product identifier
static constexpr uint8_t MANUFACTURER_ID = 0xFE;       ///< Manufacturer identifier
} // namespace EMC2302Reg

namespace EMC2302ID
{
static constexpr uint8_t PRODUCT_ID = 0x36;      ///< EMC2302 product ID
static constexpr uint8_t MANUFACTURER_ID = 0x5D; ///< Microchip/SMSC vendor ID
} // namespace EMC2302ID

/**
 * @brief EMC2302 fan controller (single channel binding)
 *
 * The EMC2302 has two fan channels. Each driver instance binds to one channel,
 * selected by BoardConfig::FanConfig::pwm_channel (0 or 1).
 */
class EMC2302FanDriver : public PMCore::IComponent, public IFanController
{
  public:
    explicit EMC2302FanDriver(const BoardConfig::FanConfig &fan_config);
    ~EMC2302FanDriver() override;

    // ===== IComponent =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== IFanController =====
    esp_err_t setSpeed(uint8_t speed_percent) override;
    esp_err_t getStatus(FanStatus *status) const override;

    // ===== Per-reading helpers (getStatus() and tests) =====
    uint8_t getSpeed() const;
    uint16_t getRPM() const;
    bool isStalled() const;
    bool isPresent() const;

  private:
    static constexpr uint8_t kChannelCount = 2U;
    static constexpr uint8_t kTachUnusedBits = 3U;
    static constexpr uint16_t kTachOpenCircuitMask = 0xFFF0U;
    static constexpr uint16_t kTachOpenCircuitRaw = 0xFFF0U;
    static constexpr uint32_t kRPMFactor = 3932160U;
    static constexpr uint32_t kTachRangeMin = 480U;
    static constexpr uint32_t kTachCountMultiplier = 2U;
    static constexpr uint16_t kStallRPMThreshold = 100U;
    static constexpr uint8_t kFanChannelMask = 0x03U;
    static constexpr uint8_t kBaseFreq19k53kHz = 0x09U;
    static constexpr uint8_t kFanConfig1Offset = 0x02U;
    static constexpr uint8_t kFanConfig1Manual5Edge = 0x08U;

    static constexpr bool isOpenTachRaw(uint16_t raw_tach)
    {
        return (raw_tach & kTachOpenCircuitMask) == kTachOpenCircuitRaw;
    }

    static constexpr uint8_t fanDriveReg(uint8_t channel)
    {
        return static_cast<uint8_t>(0x30U + (0x10U * channel));
    }

    static constexpr uint8_t fanTachReg(uint8_t channel)
    {
        return static_cast<uint8_t>(0x3EU + (0x10U * channel));
    }

    static constexpr uint8_t fanConfig1Reg(uint8_t channel)
    {
        return static_cast<uint8_t>(fanDriveReg(channel) + kFanConfig1Offset);
    }

    esp_err_t writeRegister(uint8_t reg, uint8_t value);
    esp_err_t readRegister(uint8_t reg, uint8_t *value) const;
    esp_err_t readTachRaw(uint16_t *raw_tach) const;
    esp_err_t verifyChipId();
    esp_err_t configureControllerDefaults();
    uint8_t speedToDrive(uint8_t speed_percent) const;

    const char *name_ = "emc2302";
    const char *i2c_bus_id_ = nullptr;
    uint8_t i2c_address_ = 0U;
    uint8_t channel_ = 0U;
    uint8_t default_speed_ = 50U;

    PMHAL::I2cRegisterDevice device_; ///< Removed from the bus when the driver is destroyed

    bool running_ = false;
    uint8_t speed_percent_ = 0U;
};

} // namespace PMThermal
