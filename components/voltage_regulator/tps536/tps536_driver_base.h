// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps536_driver_base.h
 * @brief Shared base of the TPS53679 and TPS53647 PMBus regulator drivers
 *
 * Both parts are TI TPS536xx multiphase controllers: PMBus over I2C, VR13 VID
 * output-voltage codes, the same status words and telemetry registers. This
 * class owns the register map, the VID conversion and the voltage, trim,
 * current-limit and power-good code the two drivers had as identical copies.
 * Each part driver keeps its own init sequence, output control, register
 * programming, telemetry and fault decoding, and supplies PAGE access and the
 * trim encoding through the protected hooks.
 *
 * Only code that is identical for both drivers (apart from the part number) lives here. Where the
 * two drivers differ, each keeps its own version, even when one looks like a fix the other missed:
 * a change needs a check on both parts first.
 *
 * Compiled only on boards that use one of the two parts: both driver manifests
 * list this source.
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

// =========================================================================
// PMBus register addresses for the TPS536xx family
// =========================================================================

namespace TPS536Reg
{

// === Channel / PAGE ===
static constexpr uint8_t PAGE = 0x00;
static constexpr uint8_t PAGE_CHANNEL_A = 0x00;
static constexpr uint8_t PAGE_CHANNEL_B = 0x01;
static constexpr uint8_t PAGE_CHANNEL_BOTH = 0xFF;

// === Control ===
static constexpr uint8_t OPERATION = 0x01;
static constexpr uint8_t ON_OFF_CONFIG = 0x02;
static constexpr uint8_t CLEAR_FAULTS = 0x03;
static constexpr uint8_t PHASE = 0x04;
static constexpr uint8_t PHASE_TOTAL_CURRENT = 0x80; ///< TRM §2.4.55: total phase current readback

// === Output Voltage (VID format for TPS536) ===
static constexpr uint8_t VOUT_MODE = 0x20;
static constexpr uint8_t VOUT_COMMAND = 0x21;
static constexpr uint8_t VOUT_MAX = 0x24;
static constexpr uint8_t VOUT_MARGIN_HIGH = 0x25;
static constexpr uint8_t VOUT_MARGIN_LOW = 0x26;
static constexpr uint8_t VOUT_TRANSITION_RATE = 0x27; ///< Output voltage slew rate (LINEAR11, mV/us)
static constexpr uint8_t VOUT_DROOP = 0x28; ///< DC load-line (SLINEAR11, mOhm)
static constexpr uint8_t VOUT_SCALE_LOOP = 0x29;
static constexpr uint8_t VOUT_MIN = 0x2B;

// === Input / Switching ===
static constexpr uint8_t FREQUENCY_SWITCH = 0x33;
static constexpr uint8_t VIN_ON = 0x35;

// === Fault Limits ===
static constexpr uint8_t IOUT_OC_FAULT_LIMIT = 0x46;
static constexpr uint8_t IOUT_OC_FAULT_RESPONSE = 0x47;
static constexpr uint8_t IOUT_OC_WARN_LIMIT = 0x4A;
static constexpr uint8_t OT_FAULT_LIMIT = 0x4F;
static constexpr uint8_t OT_FAULT_RESPONSE = 0x50;
static constexpr uint8_t OT_WARN_LIMIT = 0x51;
static constexpr uint8_t VIN_OV_FAULT_LIMIT = 0x55;
static constexpr uint8_t VIN_UV_FAULT_LIMIT = 0x59;

// === Timing ===
static constexpr uint8_t TON_DELAY = 0x60;

// === Status ===
static constexpr uint8_t STATUS_BYTE = 0x78;
static constexpr uint8_t STATUS_WORD = 0x79;
static constexpr uint8_t STATUS_VOUT = 0x7A;
static constexpr uint8_t STATUS_IOUT = 0x7B;
static constexpr uint8_t STATUS_INPUT = 0x7C;
static constexpr uint8_t STATUS_TEMPERATURE = 0x7D;
static constexpr uint8_t STATUS_CML = 0x7E;
static constexpr uint8_t STATUS_MFR_SPECIFIC = 0x80;

// === Telemetry ===
static constexpr uint8_t READ_VIN = 0x88;
static constexpr uint8_t READ_VOUT = 0x8B;
static constexpr uint8_t READ_IOUT = 0x8C;
static constexpr uint8_t READ_TEMPERATURE_1 = 0x8D;
static constexpr uint8_t READ_POUT = 0x96;

// === Identification ===
static constexpr uint8_t MFR_ID = 0x99;
static constexpr uint8_t MFR_MODEL = 0x9A;
static constexpr uint8_t MFR_REVISION = 0x9B;
static constexpr uint8_t IC_DEVICE_ID = 0xAD;

// === TPS536xx Manufacturer-Specific ===
static constexpr uint8_t MFR_SPECIFIC_04 = 0xD4; ///< Linear measured VOUT
static constexpr uint8_t MFR_SPECIFIC_05 = 0xD5; ///< VID offset trim
/// TPS53679: catastrophic fault record. TPS53647: droop percentage.
static constexpr uint8_t MFR_SPECIFIC_08 = 0xD8;
static constexpr uint8_t MFR_SPECIFIC_00 = 0xD0; ///< Safety / cross-channel bits
static constexpr uint8_t MFR_SPECIFIC_02 = 0xD2; ///< VID control source
static constexpr uint8_t MFR_SPECIFIC_06 = 0xD6; ///< Dynamic DC load-line (DAC_UP/DOWN_DCLL)
static constexpr uint8_t MFR_SPECIFIC_11 = 0xDB; ///< VBOOT VID
static constexpr uint8_t MFR_SPECIFIC_12 = 0xDC; ///< TPS53647 FSW/TRISE
static constexpr uint8_t MFR_SPECIFIC_13 = 0xDD; ///< VR13 mode selection
static constexpr uint8_t MFR_SPECIFIC_20 = 0xE4; ///< Phase number (per page)
static constexpr uint8_t MFR_SPECIFIC_44 = 0xFC; ///< TPS53647 device code

} // namespace TPS536Reg

// =========================================================================
// TPS536 driver base
// =========================================================================

/**
 * @brief State and register code shared by TPS53679Driver and TPS53647Driver
 *
 * The TPS536 uses VR13 VID format for voltage values:
 *
 *   voltage = (base + (code - 1) * step) * scale
 *
 * In VR13 5 mV mode: base = 0.25 V, step = 0.005 V, code 0 = OFF.
 */
class TPS536DriverBase : public PMBusVRDriver
{
  public:
    // ===== IComponent =====
    esp_err_t start() override;
    esp_err_t stop() override;

    // ===== IVoltageRegulator =====
    esp_err_t setVoltage(uint32_t voltage_mv) override;
    /// One VR13 VID code (5 or 10 mV) at the loop scale; trim is a fixed board offset.
    uint32_t getVoltageStepUv() const override;
    esp_err_t setVoltageTrimSteps(int32_t trim_steps) override;
    int32_t getVoltageTrimSteps() const override;
    esp_err_t getVoltageTrimStepsRange(int32_t *out_min_steps,
                                       int32_t *out_max_steps) const override;
    uint32_t getSwitchingFrequencyKHz() const override;
    esp_err_t getSwitchingFrequencyRangeKHz(uint32_t *out_min_khz,
                                            uint32_t *out_max_khz) const override;
    esp_err_t setCurrentLimit(uint32_t current_ma) override;
    esp_err_t waitForPowerGood(uint32_t timeout_ms) override;

    /// Datasheet default of FREQUENCY_SWITCH before any override is written.
    uint32_t getDefaultSwitchingFrequencyKHz() const override
    {
        return 500U;
    }

  protected:
    TPS536DriverBase(const BoardConfig::VRConfig &config, const char *log_tag);
    ~TPS536DriverBase() override = default;

    // ---- Constants both parts use ----
    static constexpr uint8_t K_I2C_ADDRESS_MIN = 0x08;
    static constexpr uint8_t K_I2C_ADDRESS_MAX = 0x77;

    // Plausibility bounds for decoded telemetry. A corrupted read that still ACKs
    // produces a well-formed float, and the repo has already seen a NaN reading
    // reach thermal control and trigger an immediate shutdown.
    static constexpr float K_TELEM_TEMP_MIN_C = -40.0F;
    static constexpr float K_TELEM_TEMP_MAX_C = 150.0F;
    static constexpr float K_TELEM_VIN_MIN_V = 0.0F;
    static constexpr float K_TELEM_VIN_MAX_V = 20.0F;
    static constexpr float K_TELEM_VOUT_MIN_V = 0.0F;
    static constexpr float K_TELEM_VOUT_MAX_V = 6.0F;
    static constexpr float K_TELEM_IOUT_MIN_A = 0.0F;
    static constexpr float K_TELEM_IOUT_MAX_A = 200.0F;
    static constexpr float K_TELEM_POWER_MIN_W = 0.0F;
    static constexpr float K_TELEM_POWER_MAX_W = 1000.0F;

    // Default switching frequency (kHz)
    static constexpr uint16_t K_DEFAULT_FREQUENCY_KHZ = 500U;
    static constexpr uint16_t K_MIN_FREQUENCY_KHZ = 300U;
    static constexpr uint16_t K_MAX_FREQUENCY_KHZ = 1000U;
    static constexpr uint16_t K_FREQUENCY_STEP_KHZ = 50U;

    // Margin voltages (V) — clamped to VOUT_MIN/MAX in writeEntireConfig
    static constexpr float K_MARGIN_HIGH_V = 0.350f;
    static constexpr float K_MARGIN_LOW_V = 0.245f;

    // Temperature limits (degrees C)
    static constexpr float K_OT_WARN_LIMIT = 100.0f;
    static constexpr float K_OT_FAULT_LIMIT = 125.0f;

    // STATUS_WORD bit masks
    static constexpr uint16_t K_STATUS_OFF = 0x0040;
    static constexpr uint16_t K_STATUS_TEMP = 0x0004;
    static constexpr uint16_t K_STATUS_CML = 0x0002;
    static constexpr uint16_t K_STATUS_PGOOD = (1U << 11);
    static constexpr uint16_t K_STATUS_VOUT = (1U << 15);
    static constexpr uint16_t K_STATUS_IOUT = (1U << 14);
    static constexpr uint8_t K_STATUS_CML_IV_CMD = 0x80U;
    static constexpr uint8_t K_STATUS_CML_IV_DATA = 0x40U;
    static constexpr uint8_t K_STATUS_CML_PEC_FAIL = 0x20U;
    static constexpr uint8_t K_STATUS_CML_MEM = 0x08U;
    static constexpr uint8_t K_STATUS_CML_COM_FAIL = 0x02U;
    static constexpr uint8_t K_STATUS_CML_HARD_MASK =
        static_cast<uint8_t>(K_STATUS_CML_IV_CMD | K_STATUS_CML_IV_DATA | K_STATUS_CML_PEC_FAIL |
                             K_STATUS_CML_MEM);
    static constexpr uint32_t K_CML_RETRY_DELAY_MS = 1U;

    // VID trim range (MFR_SPECIFIC_05), the same step count on both parts. What one
    // step is worth, and how it is encoded, is per part: trimStepMv() and
    // encodeVidOffsetSteps().
    static constexpr int16_t K_VID_OFFSET_STEPS_MIN = -63;
    static constexpr int16_t K_VID_OFFSET_STEPS_MAX = 63;

    /// Snap switching frequency to 50 kHz grid in [300, 1000] range.
    static uint16_t snapFrequency(uint32_t requested_khz);

    // ---- Per-part hooks ----
    /// Current PAGE; a part with no PAGE register always answers channel A.
    virtual uint8_t readPage() const = 0;
    /// Select a PAGE; a part with no PAGE register writes nothing.
    virtual esp_err_t setPage(uint8_t page) = 0;
    /// MFR_SPECIFIC_05 encoding of a trim step count (clamped to the range).
    virtual uint8_t encodeVidOffsetSteps(int16_t steps) const = 0;
    /// What one trim step is worth in mV (used for logging).
    virtual float trimStepMv() const = 0;
    /// Read VOUT_SCALE_LOOP into scale_loop_ while PAGE A is selected, or leave 1.0.
    virtual void cacheScaleLoopFromDevice() = 0;
    /// Start watching the PGOOD GPIO once the rail is up (start()); ESP_OK when unused.
    virtual esp_err_t startPowerGoodMonitor() = 0;
    /// Stop the PGOOD GPIO watch (stop()); nothing when unused.
    virtual void stopPowerGoodMonitor() = 0;
    /// waitForPowerGood(): true when the part's PGOOD GPIO already shows the rail up, which
    /// ends the wait without a STATUS_WORD read. Default false (STATUS_WORD only); the
    /// TPS53679 keeps that, its pin is watched by the runtime monitor after start().
    virtual bool powerGoodPinShowsGood() const
    {
        return false;
    }

    // ---- Initialisation steps both parts run (each returns with status_ set on failure) ----
    /// Log, INITIALIZING, connect the I2C device, configure the enable GPIO low.
    esp_err_t beginInitialize();
    /// After the part's CLEAR_FAULTS: settle, then retry or fail on a latched STATUS_CML.
    esp_err_t finishStartupFaultClear(esp_err_t clear_err);
    /// Cache the VID table and scale, log, READY.
    esp_err_t finishInitialize();

    /// enable(): once the rail is up, re-issue a target that differs from VBOOT.
    esp_err_t reapplyTargetAfterVboot();

    // ---- VID conversion (VR13 mode selected by VOUT_MODE) ----
    uint16_t mvToVid(uint32_t voltage_mv) const;
    uint32_t vidToMv(uint16_t vid_code) const;
    esp_err_t cacheVidParametersFromDevice();

    // ---- VOUT telemetry helper ----
    esp_err_t readOutputVoltageLinearMv(uint32_t *voltage_mv) const;

    // ---- GPIO enable ----
    esp_err_t setEnablePin(bool level);

    // ---- Shared runtime state (status, faults, running/enabled, target in PMBusVRDriver) ----
    // What writeEntireConfig() programmed into VBOOT_VID (MFR_SPECIFIC_11). The part
    // ramps to VBOOT on every enable, whatever VOUT_COMMAND said while it was off.
    uint32_t vboot_mv_ = 0;
    uint32_t current_limit_ma_ = 0;
    int16_t trim_steps_ = 0;
    uint16_t switching_frequency_khz_ = 500U;

    // ---- VID parameters (cached after init) ----
    bool vid_table_5mv_ = true; ///< true => 5mV table, false => 10mV table
    float vid_base_ = 0.25f;    ///< VR13 5 mV mode base voltage
    float vid_step_ = 0.005f;   ///< VR13 5 mV mode step size
    float scale_loop_ = 1.0f;   ///< VOUT_SCALE_LOOP factor

  private:
    /// Clamp a board trim step count to the MFR_SPECIFIC_05 range.
    static int16_t clampTrimSteps(int32_t steps);
};

} // namespace PMVoltageRegulator
