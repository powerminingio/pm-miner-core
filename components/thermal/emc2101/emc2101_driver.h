// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file emc2101_driver.h
 * @brief EMC2101 Temperature Sensor and Fan Controller Driver
 *
 * Driver for the Microchip EMC2101 I2C temperature sensor and fan
 * controller. This is a combo chip that provides both temperature
 * monitoring (internal + external diode) and PWM fan control with
 * tachometer readback.
 *
 * Supported features:
 * - External diode temperature measurement
 * - PWM fan speed control (direct FAN_SETTING; the lookup table is bypassed)
 * - Fan tachometer RPM readback
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/sensor_interface.h"
#include "thermal/fan_interface.h"
#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "pm_hal/i2c_register_device.h"
#include "esp_err.h"
#include <cstdint>
#include <cmath>

namespace PMThermal
{

/**
 * @brief EMC2101 register addresses
 *
 * Kept as the part's register map: STATUS, the two limits, PWM_FREQ_DIVIDE, the tach
 * limit pair and REVISION are listed for reference and not used by the driver.
 */
namespace EMC2101Reg
{
// Temperature registers
static constexpr uint8_t EXTERNAL_TEMP_HIGH = 0x01;  ///< External temperature high byte
static constexpr uint8_t EXTERNAL_TEMP_LOW = 0x10;   ///< External temperature low byte (fraction)
static constexpr uint8_t STATUS = 0x02;              ///< Status register
static constexpr uint8_t CONFIGURATION = 0x03;       ///< Configuration register
static constexpr uint8_t CONVERSION_RATE = 0x04;     ///< Conversion rate register
static constexpr uint8_t INTERNAL_TEMP_LIMIT = 0x05; ///< Internal temp high limit
static constexpr uint8_t EXTERNAL_TEMP_LOW_LIMIT = 0x08;  ///< External temp low limit (high byte)

// Fan control registers
static constexpr uint8_t FAN_CONFIG = 0x4A;      ///< Fan configuration register
static constexpr uint8_t FAN_SPIN_UP = 0x4B;     ///< Fan spin-up configuration
static constexpr uint8_t FAN_SETTING = 0x4C;     ///< Fan setting (PWM duty cycle)
static constexpr uint8_t PWM_FREQ = 0x4D;        ///< PWM frequency
static constexpr uint8_t PWM_FREQ_DIVIDE = 0x4E; ///< PWM frequency divide
static constexpr uint8_t TACH_LSB = 0x46;        ///< Tachometer count LSB
static constexpr uint8_t TACH_MSB = 0x47;        ///< Tachometer count MSB
static constexpr uint8_t TACH_LIMIT_LSB = 0x48;  ///< Tachometer limit LSB
static constexpr uint8_t TACH_LIMIT_MSB = 0x49;  ///< Tachometer limit MSB


// Identification registers
static constexpr uint8_t PRODUCT_ID = 0xFD;      ///< Product ID (0x16, or 0x28 on the -R variant)
static constexpr uint8_t MANUFACTURER_ID = 0xFE; ///< Manufacturer ID (should be 0x5D)
static constexpr uint8_t REVISION = 0xFF;        ///< Revision
} // namespace EMC2101Reg

/// CONFIGURATION (0x03) bit 2: ALERT/TACH pin becomes a high-impedance TACH input.
static constexpr uint8_t kConfigAltTch = (1U << 2);

/// FAN_SPIN_UP (0x4B) value with SPIN_TIME[2:0] = 000b: the spin-up routine is bypassed.
static constexpr uint8_t kFanSpinUpBypass = 0x00U;

/// FAN_SETTING (0x4C) is 6-bit, so no duty scale can exceed this.
static constexpr uint8_t kFanSettingMax = 63U;

/**
 * @brief EMC2101 expected identification values
 */
namespace EMC2101ID
{
static constexpr uint8_t PRODUCT_ID = 0x16;   ///< Base EMC2101 product ID
/// EMC2101-R variant product ID. The -R is register-compatible with the base part
/// across every register this driver touches, so both IDs are accepted.
static constexpr uint8_t PRODUCT_ID_R = 0x28;
static constexpr uint8_t MANUFACTURER_ID = 0x5D; ///< Expected manufacturer ID (SMSC/Microchip)
} // namespace EMC2101ID

/**
 * @brief EMC2101 Temperature Sensor and Fan Controller Driver
 *
 * Implements both ITemperatureSensor and IFanController interfaces,
 * as the EMC2101 is a combo chip providing both functions.
 *
 * Uses I2CBus from the HAL component for all I2C communication.
 *
 * The EMC2101 has two temperature channels:
 * - Internal: On-die temperature sensor
 * - External: External diode temperature (connected to ASIC thermal diode)
 *
 * getTemperature() returns the external temperature (primary for mining use).
 */
class EMC2101Driver : public PMCore::IComponent, public ITemperatureSensor, public IFanController
{
  public:
    /**
     * @brief Construct EMC2101 driver from temperature sensor configuration
     *
     * @param temp_config Temperature sensor configuration from board config
     */
    explicit EMC2101Driver(const BoardConfig::TempSensorConfig &temp_config);

    /**
     * @brief Construct EMC2101 driver from fan configuration
     *
     * @param fan_config Fan configuration from board config
     */
    explicit EMC2101Driver(const BoardConfig::FanConfig &fan_config);

    /**
     * @brief Construct EMC2101 driver from both configurations
     *
     * Use this constructor when the same EMC2101 chip is used for
     * both temperature sensing and fan control (typical usage).
     *
     * @param temp_config Temperature sensor configuration
     * @param fan_config Fan configuration
     */
    EMC2101Driver(const BoardConfig::TempSensorConfig &temp_config,
                  const BoardConfig::FanConfig &fan_config);

    ~EMC2101Driver() override;

    // ===== IComponent Interface =====

    /** @brief Get component name */
    const char *getName() const override;

    /** @brief Initialize the EMC2101 driver and I2C communication */
    esp_err_t initialize() override;

    /** @brief Start the EMC2101 driver */
    esp_err_t start() override;

    /** @brief Stop the EMC2101 driver */
    esp_err_t stop() override;

    /** @brief Check if driver is running */
    bool isRunning() const override;

    // ===== ITemperatureSensor Interface =====

    /** @brief Get external temperature in degrees Celsius */
    float getTemperature() const override;

    /** @brief Check if sensor is reporting valid data */
    bool isValid() const override;

    // ===== IFanController Interface =====

    /** @brief Set fan speed (0-100%) */
    esp_err_t setSpeed(uint8_t speed_percent) override;


    /** @brief Get the board-configured fan name (distinct from the component name) */
    const char *getFanName() const override;

    /** @brief Get full fan status */
    esp_err_t getStatus(FanStatus *status) const override;

    // ===== Per-reading helpers (getStatus() and tests) =====

    /** @brief Current fan speed setting */
    uint8_t getSpeed() const;

    /** @brief Measured fan RPM */
    uint16_t getRPM() const;

    /** @brief Commanded to spin but the tach reads near zero */
    bool isStalled() const;

    /** @brief Tach signal present */
    bool isPresent() const;

  private:
    /**
     * @brief Write a value to an EMC2101 register
     *
     * @param reg Register address
     * @param value Value to write
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t writeRegister(uint8_t reg, uint8_t value);

    /**
     * @brief Read a value from an EMC2101 register
     *
     * @param reg Register address
     * @param value Output value
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t readRegister(uint8_t reg, uint8_t *value) const;

    /**
     * @brief Verify chip identity by reading product and manufacturer IDs
     *
     * @return ESP_OK if IDs match expected values, error otherwise
     */
    esp_err_t verifyChipId();

    /**
     * @brief Configure the EMC2101 for initial operation
     *
     * Sets conversion rate, enables features, configures defaults.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t configureChip();

    /**
     * @brief Convert fan speed percentage to PWM register value
     *
     * @param speed_percent Fan speed (0-100%)
     * @return PWM register value (0-63)
     */
    uint8_t speedToPWM(uint8_t speed_percent) const;

    /**
     * @brief FAN_SETTING value corresponding to 100% duty for a given PWM_F
     *
     * Duty is FAN_SETTING / (2 x PWM_F), so full scale is 2 x PWM_F rather than the
     * register's 6-bit ceiling. Datasheet Register 5-17 and Table 5-7.
     *
     * @param pwm_f Raw PWM Frequency register (0x4D) value
     * @return Full-scale FAN_SETTING, clamped to @ref kFanSettingMax
     */
    static uint8_t pwmFullScale(uint8_t pwm_f);

    /**
     * @brief Convert tachometer count to RPM
     *
     * The EMC2101 tachometer counts the period of the fan tachometer
     * signal: RPM = 5,400,000 / tach_count (datasheet Equation 5-2).
     *
     * @param tach_count Raw tachometer count value
     * @return Fan RPM
     */
    uint16_t tachCountToRPM(uint16_t tach_count) const;

    // Configuration
    const char *name_ = "emc2101";       ///< Component name (registry identity)
    const char *fan_name_ = nullptr;     ///< Board-configured fan name, null if temp-only
    const char *i2c_bus_id_ = nullptr;   ///< I2C bus identifier
    uint8_t i2c_address_ = 0;            ///< I2C device address
    uint32_t update_interval_ms_ = 1000; ///< Temperature update interval
    uint8_t default_fan_speed_ = 50;     ///< Default fan speed (percent)

    // HAL
    PMHAL::I2cRegisterDevice device_; ///< Removed from the bus when the driver is destroyed

    // State
    bool running_ = false;               ///< Driver running flag
    bool sensor_valid_ = false;          ///< Sensor data validity flag
    uint8_t fan_speed_percent_ = 0;      ///< Current fan speed setting
    /// FAN_SETTING value meaning 100% duty, read from PWM_F at init (see pwmFullScale()).
    uint8_t pwm_full_scale_ = kFanSettingMax;

    // Has configs
    bool has_temp_config_ = false; ///< Temperature config provided
    bool has_fan_config_ = false;  ///< Fan config provided
};

} // namespace PMThermal
