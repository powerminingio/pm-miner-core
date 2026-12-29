// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps546_driver.h
 * @brief TPS546 PMBus Voltage Regulator Driver
 *
 * Driver for the Texas Instruments TPS546 series DC-DC converter.
 * Communicates over I2C using the PMBus protocol for voltage control,
 * current limiting, telemetry readback, and fault management.
 *
 * Supported features:
 * - Output voltage setting via VOUT_COMMAND (PMBus)
 * - Output current limit via IOUT_OC_FAULT_LIMIT, with the warning just below it
 * - Input over-voltage shutdown, when the board sets vin_ov_fault_limit_voltage
 * - Telemetry: VIN, VOUT, IOUT, temperature
 * - Fault detection and clearing
 * - Enable/disable via GPIO or PMBus OPERATION command
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "voltage_regulator/pmbus/pmbus_vr_driver.h"
#include "core/generated/board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include <cstdint>

namespace PMVoltageRegulator
{

/**
 * @brief PMBus command codes for TPS546D24A
 *
 * Reference: TPS546D24A datasheet (SLUSDN0A), Table 7-6 "Supported PMBus Commands"
 */
namespace TPS546Reg
{
// === Control ===
static constexpr uint8_t OPERATION = 0x01;     ///< Turn output on/off
static constexpr uint8_t ON_OFF_CONFIG = 0x02; ///< On/off configuration
static constexpr uint8_t CLEAR_FAULTS = 0x03;  ///< Clear all faults
static constexpr uint8_t PHASE = 0x04;         ///< Selected phase (FFh = all phases)
static constexpr uint8_t WRITE_PROTECT = 0x10; ///< Write protection

// === Output Voltage ===
static constexpr uint8_t VOUT_MODE = 0x20;            ///< Output voltage mode/exponent
static constexpr uint8_t VOUT_COMMAND = 0x21;         ///< Set output voltage (ULINEAR16)
static constexpr uint8_t VOUT_MAX = 0x24;             ///< Maximum output voltage
static constexpr uint8_t VOUT_MARGIN_HIGH = 0x25;     ///< Margin high voltage
static constexpr uint8_t VOUT_MARGIN_LOW = 0x26;      ///< Margin low voltage
static constexpr uint8_t VOUT_TRANSITION_RATE = 0x27; ///< Slew rate (SLINEAR11, mV/us)
static constexpr uint8_t VOUT_SCALE_LOOP = 0x29;      ///< Internal feedback divider (SLINEAR11)
static constexpr uint8_t VOUT_MIN = 0x2B;             ///< Minimum output voltage

// === Input / Switching ===
static constexpr uint8_t FREQUENCY_SWITCH = 0x33; ///< Switching frequency (SLINEAR11, kHz)
static constexpr uint8_t VIN_ON = 0x35;           ///< Input voltage enable threshold
static constexpr uint8_t VIN_OFF = 0x36;          ///< Input voltage disable threshold

// === Fault Limits ===
static constexpr uint8_t VOUT_OV_FAULT_LIMIT = 0x40;   ///< Over-voltage fault limit
static constexpr uint8_t VOUT_OV_WARN_LIMIT = 0x42;    ///< Over-voltage warning limit
static constexpr uint8_t VOUT_UV_FAULT_LIMIT = 0x44;   ///< Under-voltage fault limit
static constexpr uint8_t IOUT_OC_FAULT_LIMIT = 0x46;   ///< Over-current fault limit
static constexpr uint8_t IOUT_OC_WARN_LIMIT = 0x4A;    ///< Over-current warning limit
static constexpr uint8_t OT_FAULT_LIMIT = 0x4F;        ///< Over-temperature fault limit
static constexpr uint8_t OT_WARN_LIMIT = 0x51;         ///< Over-temperature warning limit
static constexpr uint8_t VIN_OV_FAULT_LIMIT = 0x55;    ///< Input over-voltage limit (SLINEAR11, V)
static constexpr uint8_t VIN_OV_FAULT_RESPONSE = 0x56; ///< What an input over-voltage does

// === Timing ===
static constexpr uint8_t TON_DELAY = 0x60;           ///< Turn-on delay (SLINEAR11, ms)
static constexpr uint8_t TON_RISE = 0x61;            ///< Turn-on rise time (SLINEAR11, ms)
static constexpr uint8_t TON_MAX_FAULT_LIMIT = 0x62; ///< Max turn-on time before fault
static constexpr uint8_t TOFF_DELAY = 0x64;          ///< Turn-off delay (SLINEAR11, ms)
static constexpr uint8_t TOFF_FALL = 0x65;           ///< Turn-off fall time (SLINEAR11, ms)

// === Status ===
static constexpr uint8_t STATUS_BYTE = 0x78;         ///< Status byte
static constexpr uint8_t STATUS_WORD = 0x79;         ///< Status word (16-bit)
static constexpr uint8_t STATUS_VOUT = 0x7A;         ///< Output voltage status
static constexpr uint8_t STATUS_IOUT = 0x7B;         ///< Output current status
static constexpr uint8_t STATUS_INPUT = 0x7C;        ///< Input status
static constexpr uint8_t STATUS_TEMPERATURE = 0x7D;  ///< Temperature status
static constexpr uint8_t STATUS_CML = 0x7E;          ///< Communication/logic status
static constexpr uint8_t STATUS_MFR_SPECIFIC = 0x80; ///< Manufacturer-specific status

// === Telemetry ===
static constexpr uint8_t READ_VIN = 0x88;           ///< Read input voltage (SLINEAR11)
static constexpr uint8_t READ_VOUT = 0x8B;          ///< Read output voltage (ULINEAR16)
static constexpr uint8_t READ_IOUT = 0x8C;          ///< Read output current (SLINEAR11)
static constexpr uint8_t READ_TEMPERATURE_1 = 0x8D; ///< Read die temperature (SLINEAR11)

// === Identification ===
static constexpr uint8_t MFR_ID = 0x99;        ///< Manufacturer ID (block read)
static constexpr uint8_t MFR_MODEL = 0x9A;     ///< Manufacturer model (block read)
static constexpr uint8_t MFR_REVISION = 0x9B;  ///< Manufacturer revision (block read)
static constexpr uint8_t IC_DEVICE_ID = 0xAD;  ///< IC device ID (block read, 6 bytes)
static constexpr uint8_t IC_DEVICE_REV = 0xAE; ///< IC device revision

// === TPS546D24A-Specific ===
static constexpr uint8_t COMPENSATION_CONFIG = 0xB1; ///< Loop compensation (5-byte block)
static constexpr uint8_t TELEMETRY_CONFIG = 0xD0;    ///< Telemetry averaging configuration
static constexpr uint8_t READ_ALL = 0xDA;            ///< Block read: STATUS + telemetry
static constexpr uint8_t STATUS_ALL = 0xDB;          ///< Block read: status summary
static constexpr uint8_t SYNC_CONFIG = 0xE4;         ///< Sync configuration
static constexpr uint8_t STACK_CONFIG = 0xEC;        ///< Stacking configuration
static constexpr uint8_t MISC_OPTIONS = 0xED;        ///< Miscellaneous options
static constexpr uint8_t PIN_DETECT_OVERRIDE = 0xEE; ///< Pin detect override
} // namespace TPS546Reg

/**
 * @brief TPS546 PMBus Voltage Regulator Driver
 *
 * Implements the IVoltageRegulator interface for the TPS546 series.
 * Uses I2CBus from the HAL component for all I2C communication.
 *
 * The TPS546 uses the PMBus Linear Data Format for voltage values:
 *   voltage = mantissa * 2^exponent
 * where exponent is typically -9 for the TPS546 (set via VOUT_MODE).
 */
class TPS546Driver : public PMBusVRDriver
{
  public:
    /**
     * @brief Which part is fitted.
     *
     * The D24A and D24S are identical over PMBus apart from the last byte of
     * IC_DEVICE_ID, so one implementation serves both.
     */
    enum class Variant : uint8_t
    {
        D24A, ///< IC_DEVICE_ID ends 0x41
        D24S, ///< IC_DEVICE_ID ends 0x62
    };

    /**
     * @brief Construct TPS546 driver from board configuration
     *
     * @param config Voltage regulator configuration from board config
     * @param variant Which part is fitted
     */
    TPS546Driver(const BoardConfig::VRConfig &config, Variant variant);

    ~TPS546Driver() override;

    // ===== IComponent Interface =====

    /** @brief Initialize the TPS546 driver and I2C communication */
    esp_err_t initialize() override;

    /** @brief Start the TPS546 driver (apply default voltage) */
    esp_err_t start() override;

    /** @brief Stop the TPS546 driver (disable output) */
    esp_err_t stop() override;

    // ===== IVoltageRegulator Interface =====

    /** @brief Set output voltage in millivolts */
    esp_err_t setVoltage(uint32_t voltage_mv) override;
    /// One VOUT_COMMAND code: 2^N V, N the VOUT_MODE exponent (-9: 1953 uV).
    uint32_t getVoltageStepUv() const override;

    /** @brief Set output current limit in milliamps */
    esp_err_t setCurrentLimit(uint32_t current_ma) override;

    /** @brief Enable voltage regulator output */
    esp_err_t enable() override;

    /** @brief Disable voltage regulator output */
    esp_err_t disable() override;

    /** @brief Clear fault conditions */
    esp_err_t clearFaults() override;

    /// The limit initialize() programs from board config, -1 when the board sets none.
    float getInputOverVoltageLimitV() const override;

    /** @brief Wait for power good via STATUS_WORD bit 11 polling */
    esp_err_t waitForPowerGood(uint32_t timeout_ms) override;

  private:
    /**
     * @brief Validate device ID (IC_DEVICE_ID, 0xAD) matches TPS546D24A/S
     *
     * Tries twice, 3 ms apart, for POR completion.
     *
     * @return ESP_OK if valid TPS546 detected, ESP_FAIL otherwise
     */
    esp_err_t validateDeviceId();

    /// Make an input over-voltage stop the converter; the part ignores it by default.
    esp_err_t programInputOverVoltageLimit();

    /// Log the settings the part took from its strap resistors, so a wrong one shows. After an
    /// ESP-only reset the current limits are the ones setCurrentLimit() wrote.
    void logStrappedConfig() const;

    /**
     * @brief Convert millivolts to PMBus Linear Data Format
     *
     * Uses the VOUT_MODE exponent to convert a voltage in mV
     * to the PMBus mantissa value.
     *
     * @param voltage_mv Voltage in millivolts
     * @return PMBus linear format value
     */
    uint16_t mvToPMBus(uint32_t voltage_mv) const;

    /**
     * @brief Convert PMBus Linear Data Format to millivolts
     *
     * @param pmbus_value PMBus linear format value
     * @return Voltage in millivolts
     */
    uint32_t pmbusToMv(uint16_t pmbus_value) const;

    /**
     * @brief Map the cached STATUS_WORD onto fault flags
     *
     * Only issues the STATUS_VOUT/IOUT/INPUT/TEMPERATURE/CML sub-reads for summary
     * bits that are actually set, and at most once per refresh rather than once
     * per caller. Caller must hold the driver lock.
     */
    esp_err_t updateFaultStatusLocked() const;

    /// Reads the TPS546 telemetry registers into the shared cache. Lock held.
    esp_err_t refreshTelemetryLocked() const override;

    // State (status, faults, running/enabled, target live in PMBusVRDriver).
    uint32_t current_limit_ma_ = 0;             ///< Configured current limit (mA)
    int8_t vout_exponent_ = -9;                 ///< VOUT_MODE exponent (default for TPS546)
    Variant variant_ = Variant::D24A;           ///< Which part is fitted
};

} // namespace PMVoltageRegulator
