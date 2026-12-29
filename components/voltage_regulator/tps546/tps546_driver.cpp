// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps546_driver.cpp
 * @brief TPS546 PMBus Voltage Regulator Driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "tps546_driver.h"
#include "voltage_regulator/vr_registry.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <cstring>
#include <cmath>
#include <optional>

static const char *const TAG_D24A = "TPS546D24A";
static const char *const TAG_D24S = "TPS546D24S";
static constexpr uint8_t K_I2C_ADDRESS_MIN = 0x08;
static constexpr uint8_t K_I2C_ADDRESS_MAX = 0x77;
static constexpr uint8_t K_STATUS_CML_IV_CMD = 0x80U;
static constexpr uint8_t K_STATUS_CML_IV_DATA = 0x40U;
static constexpr uint8_t K_STATUS_CML_PEC_FAIL = 0x20U;
static constexpr uint8_t K_STATUS_CML_MEM = 0x10U;
static constexpr uint8_t K_STATUS_CML_PROCESSOR = 0x08U;
static constexpr uint8_t K_STATUS_CML_COM_FAIL = 0x02U;
static constexpr uint8_t K_STATUS_CML_HARD_MASK =
    static_cast<uint8_t>(K_STATUS_CML_IV_CMD | K_STATUS_CML_IV_DATA | K_STATUS_CML_PEC_FAIL |
                         K_STATUS_CML_MEM | K_STATUS_CML_PROCESSOR);
static constexpr uint32_t K_CML_RETRY_DELAY_MS = 1U;
static constexpr uint16_t K_STATUS_WORD_INPUT = 0x2000U;
static constexpr uint16_t K_STATUS_WORD_PG_NEGATED = 0x0800U;
static constexpr uint16_t K_STATUS_BYTE_OFF = 0x0040U;
static constexpr uint16_t K_STATUS_BYTE_VIN_UV = 0x0008U;
static constexpr uint8_t K_STATUS_INPUT_VIN_OV_FAULT = 0x80U;
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_WARN = 0x20U;
// This part reports a low input as LOW_VIN; 0x10 is the PMBus bit it never sets, but the fault
// injection does.
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_FAULT = 0x10U;
static constexpr uint8_t K_STATUS_INPUT_LOW_VIN = 0x08U;
// Shut down at once, then retry for as long as the over-voltage lasts (datasheet 7.6.46).
static constexpr uint8_t K_VIN_OV_SHUT_DOWN_AND_RETRY = 0xBCU;
// Exponent of the input and current limits in the datasheet's register tables: 0.25 per code.
static constexpr int K_LIMIT_EXPONENT = -2;
// The current limits step in 2 A in hardware, so this is the closest a warning gets.
static constexpr uint32_t K_OC_STEP_MA = 2000U;

// Plausibility bounds for decoded telemetry. A corrupted read that still ACKs
// produces a well-formed float, and the repo has already seen a NaN reading
// reach thermal control and trigger an immediate shutdown.
// Ranges are the datasheet's READ_ ranges, not the ratings: an over-voltage or over-current
// must get through. The current sense reads slightly negative at no load.
static constexpr float K_TEMP_MIN_C = -40.0F;
static constexpr float K_TEMP_MAX_C = 150.0F;
static constexpr float K_VIN_MIN_V = 0.0F;
static constexpr float K_VIN_MAX_V = 24.0F;
static constexpr float K_VOUT_MIN_V = 0.0F;
static constexpr float K_VOUT_MAX_V = 6.0F;
static constexpr float K_IOUT_MIN_A = -15.0F;
static constexpr float K_IOUT_MAX_A = 90.0F;

namespace PMVoltageRegulator
{

// ===== Auto-registration with VRRegistry =====

// The D24A and D24S differ only in the last byte of IC_DEVICE_ID, so both
// platform strings construct the same implementation with a different variant.
static IVoltageRegulator *createTPS546(const BoardConfig::VRConfig &config,
                                       TPS546Driver::Variant variant)
{
    static std::array<std::optional<TPS546Driver>, 8U> s_pool;
    for (auto &slot : s_pool)
    {
        if (!slot.has_value())
        {
            slot.emplace(config, variant);
            return &slot.value();
        }
    }
    return nullptr;
}

static bool s_registered = []()
{
    VRRegistry::instance().registerDriver(
        "tps546d24a", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        { return createTPS546(config, TPS546Driver::Variant::D24A); });
    VRRegistry::instance().registerDriver(
        "tps546d24s", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        { return createTPS546(config, TPS546Driver::Variant::D24S); });
    return true;
}();

// ===== Construction / Destruction =====

TPS546Driver::TPS546Driver(const BoardConfig::VRConfig &config, Variant variant)
    : PMBusVRDriver(config, (variant == Variant::D24S) ? TAG_D24S : TAG_D24A),
      current_limit_ma_(config.current_limit),
      variant_(variant)
{

    ESP_LOGI(log_tag_, "TPS546 driver created: %s (addr=0x%02X, bus=%s)", config_.name,
             config_.i2c_address, config_.i2c_bus ? config_.i2c_bus : "null");
}

TPS546Driver::~TPS546Driver()
{
    if (running_)
    {
        stop();
    }
}

// ===== IComponent Interface =====

esp_err_t TPS546Driver::initialize()
{
    ESP_LOGI(log_tag_, "Initializing TPS546: %s", config_.name);

    status_ = VRStatus::INITIALIZING;

    esp_err_t err = connectI2CBus(K_I2C_ADDRESS_MIN, K_I2C_ADDRESS_MAX);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to connect I2C device: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    // Configure enable GPIO if specified
    if (config_.enable_pin != GPIO_NUM_NC)
    {
        err = configureEnablePin(GPIO_MODE_OUTPUT, 0U);
        if (err != ESP_OK)
        {
            ESP_LOGE(log_tag_, "Failed to configure enable GPIO %d: %s", config_.enable_pin,
                     esp_err_to_name(err));
            status_ = VRStatus::ERROR;
            return err;
        }
    }

    // Wait for TPS546 power-on reset to complete (datasheet: 15ms typ)
    vTaskDelay(pdMS_TO_TICKS(15));

    // Validate device identity (IC_DEVICE_ID) with retry for POR
    err = validateDeviceId();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Device ID validation failed — not a TPS546D24A/S");
        status_ = VRStatus::ERROR;
        return err;
    }

    // Disable output before configuring (safe state during register writes)
    err = writeRegister8(TPS546Reg::OPERATION, 0x00);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to disable output during init: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }
    // The output is off from here (it may have stayed on through an ESP reset until now).
    rail_off_since_us_ = esp_timer_get_time();

    // Read VOUT_MODE to determine exponent
    uint8_t vout_mode = 0;
    err = readRegister8(TPS546Reg::VOUT_MODE, &vout_mode);
    if (err == ESP_OK)
    {
        vout_exponent_ = static_cast<int8_t>(vout_mode & 0x1F);
        if (vout_exponent_ & 0x10)
        {
            vout_exponent_ |= static_cast<int8_t>(0xE0); // Sign extend 5-bit to 8-bit
        }
        ESP_LOGI(log_tag_, "VOUT_MODE=0x%02X, exponent=%d", vout_mode, vout_exponent_);
    }
    else
    {
        vout_exponent_ = -9; // Default for TPS546
        ESP_LOGW(log_tag_, "Failed to read VOUT_MODE, using default exponent=%d", vout_exponent_);
    }

    // Configure ON_OFF_CONFIG per datasheet 7.6.3:
    //   PU=1  -> do not auto-start on PVIN
    //   CMD=1 -> OPERATION command controls conversion
    //   POL=1 -> CONTROL pin active-high polarity
    //   DELAY=1 -> immediate stop when CONTROL commands OFF
    //   CP=1 only when board provides a CONTROL/EN pin; otherwise CP=0 (software-only).
    const bool has_control_pin = (config_.enable_pin != GPIO_NUM_NC);
    uint8_t on_off_cfg = 0x10 | // PU
                         0x08 | // CMD
                         0x02 | // POLARITY
                         0x01;  // DELAY
    if (has_control_pin)
    {
        on_off_cfg |= 0x04; // CP
    }

    err = writeRegister8(TPS546Reg::ON_OFF_CONFIG, on_off_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to write ON_OFF_CONFIG: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(log_tag_, "ON_OFF_CONFIG=0x%02X (%s control)", on_off_cfg,
                 has_control_pin ? "pin+PMBus" : "PMBus-only");
    }

    // Clear any POR or startup faults
    err = sendCommand(TPS546Reg::CLEAR_FAULTS);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to clear faults during init: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(K_CML_RETRY_DELAY_MS));

    // Between CLEAR_FAULTS and the STATUS_CML check, so a value the part rejects fails init.
    err = programInputOverVoltageLimit();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to program the input over-voltage limit: %s",
                 esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    // STATUS_CML hard bits are fatal. COM_FAIL can be transient on warm reboot.
    {
        uint8_t status_cml = 0U;
        if (readRegister8(TPS546Reg::STATUS_CML, &status_cml) == ESP_OK && status_cml != 0U)
        {
            if ((status_cml & K_STATUS_CML_HARD_MASK) != 0U)
            {
                ESP_LOGE(log_tag_, "STATUS_CML=0x%02X during init - hard PMBus fault", status_cml);
                status_ = VRStatus::ERROR;
                return ESP_FAIL;
            }

            if ((status_cml & K_STATUS_CML_COM_FAIL) != 0U)
            {
                ESP_LOGW(log_tag_, "STATUS_CML=0x%02X during init - retrying after CLEAR_FAULTS",
                         status_cml);
                err = sendCommand(TPS546Reg::CLEAR_FAULTS);
                if (err != ESP_OK)
                {
                    ESP_LOGE(log_tag_, "Failed to clear COM_FAIL during init: %s", esp_err_to_name(err));
                    status_ = VRStatus::ERROR;
                    return err;
                }
                vTaskDelay(pdMS_TO_TICKS(K_CML_RETRY_DELAY_MS));

                uint8_t retry_cml = 0U;
                if (readRegister8(TPS546Reg::STATUS_CML, &retry_cml) == ESP_OK && retry_cml != 0U)
                {
                    ESP_LOGE(log_tag_, "STATUS_CML persists after retry: 0x%02X", retry_cml);
                    status_ = VRStatus::ERROR;
                    return ESP_FAIL;
                }
            }
            else
            {
                ESP_LOGE(log_tag_, "STATUS_CML=0x%02X during init - unsupported fault bits", status_cml);
                status_ = VRStatus::ERROR;
                return ESP_FAIL;
            }
        }
    }

    logStrappedConfig();
    ESP_LOGI(log_tag_, "TPS546 initialized: %s (VOUT exponent=%d)", config_.name, vout_exponent_);

    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t TPS546Driver::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        ESP_LOGE(log_tag_, "Cannot start: not initialized (status=%d)", static_cast<int>(status_));
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(log_tag_, "Starting TPS546: %s (default voltage: %lu mV)", config_.name,
             config_.default_voltage);

    // Set default voltage
    esp_err_t err = setVoltage(config_.default_voltage);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to set default voltage: %s", esp_err_to_name(err));
        return err;
    }

    // Set current limit
    err = setCurrentLimit(config_.current_limit);
    if (err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to set current limit: %s", esp_err_to_name(err));
        // Non-fatal: continue with device defaults
    }

    // Enable output (GPIO + PMBus OPERATION)
    err = enable();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to enable output: %s", esp_err_to_name(err));
        return err;
    }

    // Wait for power good instead of fixed delay
    err = waitForPowerGood(5000);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Power good failed during start");
        status_ = VRStatus::FAULTED;
        return err;
    }

    running_ = true;

    ESP_LOGI(log_tag_, "TPS546 started: %s (voltage=%lu mV, output enabled)", config_.name,
             target_voltage_mv_);

    return ESP_OK;
}

esp_err_t TPS546Driver::stop()
{
    ESP_LOGI(log_tag_, "Stopping TPS546: %s", config_.name);

    // Disable output
    esp_err_t err = disable();
    if (err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to disable output during stop: %s", esp_err_to_name(err));
    }

    running_ = false;
    status_ = VRStatus::READY;

    ESP_LOGI(log_tag_, "TPS546 stopped: %s", config_.name);

    return ESP_OK;
}

// ===== IVoltageRegulator Interface =====

uint32_t TPS546Driver::getVoltageStepUv() const
{
    int8_t exponent = vout_exponent_;
    if (exponent >= 0 || exponent < -20)
    {
        exponent = -9;
    }
    return 1000000U >> static_cast<uint32_t>(-exponent);
}

esp_err_t TPS546Driver::setVoltage(uint32_t voltage_mv)
{
    // Validate range
    if (voltage_mv < config_.min_voltage || voltage_mv > config_.max_voltage)
    {
        ESP_LOGE(log_tag_, "Voltage %lu mV out of range [%lu, %lu]", voltage_mv, config_.min_voltage,
                 config_.max_voltage);
        return ESP_ERR_INVALID_ARG;
    }

    // Convert to PMBus format and write
    uint16_t pmbus_value = mvToPMBus(voltage_mv);

    ESP_LOGI(log_tag_, "Setting voltage: %lu mV (PMBus: 0x%04X)", voltage_mv, pmbus_value);

    esp_err_t err = writeRegister16(TPS546Reg::VOUT_COMMAND, pmbus_value);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to write VOUT_COMMAND: %s", esp_err_to_name(err));
        return err;
    }

    target_voltage_mv_ = voltage_mv;

    return ESP_OK;
}

esp_err_t TPS546Driver::setCurrentLimit(uint32_t current_ma)
{
    // Validate against IC absolute maximum current
    if (config_.max_current > 0 && current_ma > config_.max_current)
    {
        ESP_LOGE(log_tag_, "Current limit %lu mA exceeds IC maximum %lu mA", current_ma,
                 config_.max_current);
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t phase = 0xFF;
    if (readRegister8(TPS546Reg::PHASE, &phase) != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to read PHASE, applying current limit without phase quantization");
    }

    // Datasheet 7.6.39: when PHASE != FFh, analog OCL supports 8 A..62 A in 2 A steps
    // and values are rounded up to next supported value.
    uint32_t programmed_ma = current_ma;
    static constexpr uint32_t K_PER_PHASE_MIN_MA = 8000;
    if (phase != 0xFF)
    {
        if (programmed_ma < K_PER_PHASE_MIN_MA)
        {
            ESP_LOGW(log_tag_, "Current limit %lu mA below per-phase minimum %lu mA; clamping",
                     static_cast<unsigned long>(programmed_ma),
                     static_cast<unsigned long>(K_PER_PHASE_MIN_MA));
            programmed_ma = K_PER_PHASE_MIN_MA;
        }
        const uint32_t rounded_ma =
            ((programmed_ma + K_OC_STEP_MA - 1U) / K_OC_STEP_MA) * K_OC_STEP_MA;
        if (rounded_ma != programmed_ma)
        {
            ESP_LOGW(
                log_tag_, "Current limit %lu mA not aligned to %lu mA step; rounding to %lu mA",
                static_cast<unsigned long>(programmed_ma), static_cast<unsigned long>(K_OC_STEP_MA),
                static_cast<unsigned long>(rounded_ma));
            programmed_ma = rounded_ma;
        }
    }

    ESP_LOGI(log_tag_, "Setting current limit: request=%lu mA programmed=%lu mA (PHASE=0x%02X)",
             static_cast<unsigned long>(current_ma), static_cast<unsigned long>(programmed_ma),
             phase);

    // Convert mA to amps, then to PMBus Linear11 format.
    float current_a = static_cast<float>(programmed_ma) / 1000.0f;
    uint16_t pmbus_value = floatToLinear11(current_a);

    ESP_LOGD(log_tag_, "Current limit: %.3f A (Linear11: 0x%04X)", current_a, pmbus_value);

    esp_err_t err = writeRegister16(TPS546Reg::IOUT_OC_FAULT_LIMIT, pmbus_value);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to write IOUT_OC_FAULT_LIMIT: %s", esp_err_to_name(err));
        return err;
    }

    // Read back applied value to capture device quantization/implementation differences.
    uint16_t readback_raw = 0;
    if (readRegister16(TPS546Reg::IOUT_OC_FAULT_LIMIT, &readback_raw) == ESP_OK)
    {
        const float readback_a = linear11ToFloat(readback_raw);
        if (readback_a > 0.0f)
        {
            const uint32_t readback_ma = static_cast<uint32_t>((readback_a * 1000.0f) + 0.5f);
            current_limit_ma_ = readback_ma;
            const uint32_t delta_ma = (readback_ma > current_ma) ? (readback_ma - current_ma)
                                                                 : (current_ma - readback_ma);
            if (delta_ma > 100U)
            {
                ESP_LOGW(
                    log_tag_,
                    "Applied current limit differs from request: request=%lu mA readback=%lu mA",
                    static_cast<unsigned long>(current_ma),
                    static_cast<unsigned long>(readback_ma));
            }
        }
        else
        {
            current_limit_ma_ = programmed_ma;
        }
    }
    else
    {
        current_limit_ma_ = programmed_ma;
    }

    // The strapped warning (40 A) can sit at or above the board's fault limit, where it never
    // comes first. The fault limit protects the rail, so a failure here is not fatal.
    if (current_limit_ma_ > K_OC_STEP_MA)
    {
        const float warn_a = static_cast<float>(current_limit_ma_ - K_OC_STEP_MA) / 1000.0f;
        err = writeRegister16(TPS546Reg::IOUT_OC_WARN_LIMIT,
                              floatToLinear11(warn_a, K_LIMIT_EXPONENT));
        if (err != ESP_OK)
        {
            ESP_LOGW(log_tag_, "Failed to write IOUT_OC_WARN_LIMIT: %s", esp_err_to_name(err));
        }
    }

    return ESP_OK;
}

esp_err_t TPS546Driver::enable()
{
    waitForMinimumOffTime();
    ESP_LOGI(log_tag_, "Enabling output: %s", config_.name);

    // Assert enable GPIO if configured (hardware enable)
    if (config_.enable_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.enable_pin, 1);
    }

    // Send PMBus OPERATION command to enable output (0x80 = output ON)
    esp_err_t err = writeRegister8(TPS546Reg::OPERATION, 0x80);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to enable via PMBus: %s", esp_err_to_name(err));
        return err;
    }

    output_enabled_ = true;
    status_ = VRStatus::ENABLED;

    ESP_LOGI(log_tag_, "Output enabled: %s", config_.name);

    return ESP_OK;
}

esp_err_t TPS546Driver::disable()
{
    ESP_LOGI(log_tag_, "Disabling output: %s", config_.name);

    esp_err_t result = ESP_OK;

    // Send PMBus OPERATION command to disable output (0x00 = output OFF)
    esp_err_t err = writeRegister8(TPS546Reg::OPERATION, 0x00);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to disable via PMBus: %s", esp_err_to_name(err));
        result = err;
        // Continue to deassert GPIO even if PMBus fails
    }

    // Deassert enable GPIO if configured (hardware disable)
    if (config_.enable_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.enable_pin, 0);
    }
    if (output_enabled_)
    {
        rail_off_since_us_ = esp_timer_get_time();
    }

    output_enabled_ = false;
    if (status_ == VRStatus::ENABLED)
    {
        status_ = VRStatus::READY;
    }

    if (result == ESP_OK)
    {
        ESP_LOGI(log_tag_, "Output disabled: %s", config_.name);
    }

    return result;
}

// Telemetry order for one refresh pass. READ_VIN, READ_IOUT and
// READ_TEMPERATURE_1 are LINEAR11; READ_VOUT is ULINEAR16 scaled by VOUT_MODE.
// The part has no READ_POUT or READ_PIN, so output power is computed and input
// power stays unsupported.
esp_err_t TPS546Driver::refreshTelemetryLocked() const
{
    esp_err_t first_err = ESP_OK;
    bool any_ok = false;
    bool iout_accepted = false;

    struct Field
    {
        uint8_t reg;
        float min_value;
        float max_value;
        float *out;
        bool vout_mode;
    };

    const Field fields[] = {
        {TPS546Reg::READ_VIN, K_VIN_MIN_V, K_VIN_MAX_V, &telemetry_.vin_v, false},
        {TPS546Reg::READ_VOUT, K_VOUT_MIN_V, K_VOUT_MAX_V, &telemetry_.vout_v, true},
        {TPS546Reg::READ_IOUT, K_IOUT_MIN_A, K_IOUT_MAX_A, &telemetry_.iout_a, false},
        {TPS546Reg::READ_TEMPERATURE_1, K_TEMP_MIN_C, K_TEMP_MAX_C, &telemetry_.temp_c, false},
    };

    for (const Field &field : fields)
    {
        uint16_t raw = 0U;
        const esp_err_t err = readRegister16(field.reg, &raw);
        if (err != ESP_OK)
        {
            if (first_err == ESP_OK)
            {
                first_err = err;
            }
            continue;
        }

        any_ok = true;
        const float value = field.vout_mode ? (static_cast<float>(pmbusToMv(raw)) / 1000.0f)
                                            : linear11ToFloat(raw);

        // On rejection the previous good value is deliberately kept.
        const bool accepted = acceptReading(value, field.min_value, field.max_value, field.out);
        if (field.reg == TPS546Reg::READ_IOUT)
        {
            iout_accepted = accepted;
        }
    }

    // At no load the current sense reads slightly negative; -1 means "no sample" to callers.
    if (iout_accepted && (telemetry_.iout_a < 0.0f))
    {
        telemetry_.iout_a = 0.0f;
    }

    // No READ_POUT on this part; derive it from the same sample so power is
    // consistent with the voltage and current reported alongside it.
    if ((telemetry_.vout_v >= 0.0f) && (telemetry_.iout_a >= 0.0f))
    {
        telemetry_.pout_w = telemetry_.vout_v * telemetry_.iout_a;
    }

    uint16_t status_word = 0U;
    if (readRegister16(TPS546Reg::STATUS_WORD, &status_word) == ESP_OK)
    {
        telemetry_.status_word = status_word;
        telemetry_.status_word_valid = true;
        any_ok = true;
    }
    else
    {
        telemetry_.status_word_valid = false;
    }

    telemetry_.sampled_at = xTaskGetTickCount();
    telemetry_.valid = any_ok;

    // Fault decoding is part of the sample, so the STATUS_VOUT/IOUT/INPUT/
    // TEMPERATURE/CML sub-reads happen once per refresh, not once per caller.
    (void)updateFaultStatusLocked();

    return any_ok ? ESP_OK : first_err;
}

esp_err_t TPS546Driver::clearFaults()
{
    ESP_LOGI(log_tag_, "Clearing faults: %s", config_.name);

    esp_err_t err = sendCommand(TPS546Reg::CLEAR_FAULTS);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to clear faults: %s", esp_err_to_name(err));
        return err;
    }

    if (!lock())
    {
        return ESP_ERR_TIMEOUT;
    }

    fault_flags_ = 0;

    // Update status if we were faulted
    if (status_ == VRStatus::FAULTED)
    {
        status_ = output_enabled_ ? VRStatus::ENABLED : VRStatus::READY;
    }

    // Force the next read to resample rather than replay the pre-clear status.
    invalidateTelemetryLocked();

    unlock();
    return ESP_OK;
}

// ===== Private Methods =====

esp_err_t TPS546Driver::validateDeviceId()
{
    // IC_DEVICE_ID (0xAD) returns 6 bytes identifying the TPS546 variant.
    // The datasheet prints both 6D (Table 7-6) and 6B (Table 7-90) for byte 4; the log line
    // below shows which one a part returns. Accepted:
    //   TPS546D24A: 54 49 54 6D 24 41
    //   TPS546D24S: 54 49 54 6D 24 62
    // Retry a couple of times for POR completion. The base class already
    // retries each transaction 3x with backoff, so a larger outer loop only
    // multiplies the attempts.
    static constexpr int K_MAX_RETRIES = 2;
    static constexpr int K_RETRY_DELAY_MS = 3;

    // An absent or unpowered regulator must not reset a bus shared with the
    // display and fan controller, repeatedly, during boot.
    const EscalationGuard no_escalation(this);
    static constexpr uint8_t K_EXPECTED_ID_D24_A[] = {0x54, 0x49, 0x54, 0x6D, 0x24, 0x41};
    static constexpr uint8_t K_EXPECTED_ID_D24_S[] = {0x54, 0x49, 0x54, 0x6D, 0x24, 0x62};
    static constexpr size_t K_EXPECTED_ID_LEN = sizeof(K_EXPECTED_ID_D24_A);
    const uint8_t *const expected_id =
        (variant_ == Variant::D24S) ? K_EXPECTED_ID_D24_S : K_EXPECTED_ID_D24_A;
    static constexpr size_t K_DEVICE_ID_FRAME_LEN = K_EXPECTED_ID_LEN + 1U;

    for (int attempt = 0; attempt < K_MAX_RETRIES; attempt++)
    {
        uint8_t raw[K_DEVICE_ID_FRAME_LEN] = {};
        const uint8_t cmd = TPS546Reg::IC_DEVICE_ID;
        esp_err_t err = writeReadWithRecovery(&cmd, 1U, raw, sizeof(raw));
        if (err == ESP_OK && raw[0] >= K_EXPECTED_ID_LEN)
        {
            const uint8_t *id_buf = &raw[1];
            ESP_LOGI(log_tag_, "IC_DEVICE_ID: %02X %02X %02X %02X %02X %02X (len=%u)", id_buf[0],
                     id_buf[1], id_buf[2], id_buf[3], id_buf[4], id_buf[5],
                     static_cast<unsigned>(raw[0]));

            if (memcmp(id_buf, expected_id, K_EXPECTED_ID_LEN) == 0)
            {
                return ESP_OK;
            }

            ESP_LOGE(log_tag_, "IC_DEVICE_ID mismatch: expected 54 49 54 6D 24 %02X",
                     expected_id[K_EXPECTED_ID_LEN - 1U]);
            return ESP_FAIL;
        }

        if (attempt < K_MAX_RETRIES - 1)
        {
            vTaskDelay(pdMS_TO_TICKS(K_RETRY_DELAY_MS));
        }
    }

    ESP_LOGE(log_tag_, "Failed to read IC_DEVICE_ID after %d attempts", K_MAX_RETRIES);
    return ESP_FAIL;
}

esp_err_t TPS546Driver::programInputOverVoltageLimit()
{
    if (config_.vin_ov_fault_limit_voltage == 0U)
    {
        return ESP_OK;
    }
    const float limit_v = static_cast<float>(config_.vin_ov_fault_limit_voltage) / 1000.0f;
    const esp_err_t err =
        writeRegister16(TPS546Reg::VIN_OV_FAULT_LIMIT, floatToLinear11(limit_v, K_LIMIT_EXPONENT));
    if (err != ESP_OK)
    {
        return err;
    }
    return writeRegister8(TPS546Reg::VIN_OV_FAULT_RESPONSE, K_VIN_OV_SHUT_DOWN_AND_RETRY);
}

float TPS546Driver::getInputOverVoltageLimitV() const
{
    if (config_.vin_ov_fault_limit_voltage == 0U)
    {
        return -1.0f;
    }
    return static_cast<float>(config_.vin_ov_fault_limit_voltage) / 1000.0f;
}

void TPS546Driver::logStrappedConfig() const
{
    uint16_t frequency = 0U;
    uint16_t scale_loop = 0U;
    uint16_t vout_min = 0U;
    uint16_t vout_max = 0U;
    uint16_t oc_warn = 0U;
    uint16_t oc_fault = 0U;
    uint16_t vin_ov = 0U;
    // A failed read is already logged by the base class and shows as 0 here.
    (void)readRegister16(TPS546Reg::FREQUENCY_SWITCH, &frequency);
    (void)readRegister16(TPS546Reg::VOUT_SCALE_LOOP, &scale_loop);
    (void)readRegister16(TPS546Reg::VOUT_MIN, &vout_min);
    (void)readRegister16(TPS546Reg::VOUT_MAX, &vout_max);
    (void)readRegister16(TPS546Reg::IOUT_OC_WARN_LIMIT, &oc_warn);
    (void)readRegister16(TPS546Reg::IOUT_OC_FAULT_LIMIT, &oc_fault);
    (void)readRegister16(TPS546Reg::VIN_OV_FAULT_LIMIT, &vin_ov);
    ESP_LOGI(log_tag_,
             "Settings: %.0f kHz, scale loop %.3f, VOUT %lu-%lu mV, OC warn %.0f A fault %.0f A, "
             "VIN OV %.2f V",
             static_cast<double>(linear11ToFloat(frequency)),
             static_cast<double>(linear11ToFloat(scale_loop)),
             static_cast<unsigned long>(pmbusToMv(vout_min)),
             static_cast<unsigned long>(pmbusToMv(vout_max)),
             static_cast<double>(linear11ToFloat(oc_warn)),
             static_cast<double>(linear11ToFloat(oc_fault)),
             static_cast<double>(linear11ToFloat(vin_ov)));
}

uint16_t TPS546Driver::mvToPMBus(uint32_t voltage_mv) const
{
    // PMBus VOUT format: mantissa = voltage / 2^exponent
    // For exponent = -9: mantissa = voltage_V * 512
    // voltage_mv / 1000.0 * (1 << (-vout_exponent_))
    double voltage_v = static_cast<double>(voltage_mv) / 1000.0;
    double scale = pow(2.0, -vout_exponent_);
    uint16_t mantissa = static_cast<uint16_t>(voltage_v * scale + 0.5);

    return mantissa;
}

uint32_t TPS546Driver::pmbusToMv(uint16_t pmbus_value) const
{
    // Reverse of mvToPMBus
    double scale = pow(2.0, vout_exponent_);
    double voltage_v = static_cast<double>(pmbus_value) * scale;
    uint32_t voltage_mv = static_cast<uint32_t>(voltage_v * 1000.0 + 0.5);

    return voltage_mv;
}

esp_err_t TPS546Driver::waitForPowerGood(uint32_t timeout_ms)
{
    // STATUS_WORD bit 11 is PGOOD# (active-low: 0 = power good, 1 = not good)
    static constexpr uint16_t PGOOD_MASK = (1U << 11);
    static constexpr uint32_t POLL_INTERVAL_MS = 5;

    // Wall-clock deadline. Counting only the poll interval ignored the time
    // spent in the STATUS_WORD read, so on a failing bus this "5 second" wait
    // could block startup for minutes while repeatedly tripping bus recovery.
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    while ((xTaskGetTickCount() - start_tick) < timeout_ticks)
    {
        uint16_t status_word = 0;
        esp_err_t err = readRegister16(TPS546Reg::STATUS_WORD, &status_word);
        if (err == ESP_OK && (status_word & PGOOD_MASK) == 0)
        {
            ESP_LOGI(log_tag_, "Power good after %lu ms",
                     static_cast<unsigned long>(pdTICKS_TO_MS(xTaskGetTickCount() - start_tick)));
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }

    ESP_LOGE(log_tag_, "Power good timeout after %lu ms", static_cast<unsigned long>(timeout_ms));
    return ESP_ERR_TIMEOUT;
}

esp_err_t TPS546Driver::updateFaultStatusLocked() const
{
    // STATUS_WORD comes from the shared refresh pass, so repeated getStatus()
    // calls from the gateway, thermal loop and UI cost nothing extra.
    if (!telemetry_.status_word_valid)
    {
        fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
        status_ = VRStatus::FAULTED;
        return ESP_ERR_INVALID_STATE;
    }

    const uint16_t status_word = telemetry_.status_word;

    // STATUS_WORD high-byte bits are summary indicators (§7.6.55).
    // Read the detail registers to determine specific fault causes.
    fault_flags_ = 0;

    // PGOOD# (bit 11) or OFF (bit 6) — only a rail we switched on can lose power good.
    // Counted with the rail off, it left the driver FAULTED and start() refused to re-arm.
    if (output_enabled_ && ((status_word & (K_STATUS_WORD_PG_NEGATED | K_STATUS_BYTE_OFF)) != 0U))
    {
        fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    }

    // VOUT summary (bit 15) — read STATUS_VOUT for OV/UV detail (§7.6.56)
    if (status_word & (1U << 15))
    {
        uint8_t status_vout = 0;
        if (readRegister8(TPS546Reg::STATUS_VOUT, &status_vout) == ESP_OK)
        {
            if ((status_vout & 0x80U) != 0U)
            { // bit7=OVF only: bit6=OVW latches and is not a fault
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_VOLTAGE);
            }
            if (output_enabled_ && ((status_vout & 0x10U) != 0U))
            { // bit4=UVF only: bit5=UVW latches and is not a fault; off, 0 V is normal
                fault_flags_ |= static_cast<uint16_t>(VRFault::UNDER_VOLTAGE);
            }
        }
    }

    // IOUT summary (bit 14) — read STATUS_IOUT for OC detail (§7.6.57)
    if (status_word & (1U << 14))
    {
        uint8_t status_iout = 0;
        if (readRegister8(TPS546Reg::STATUS_IOUT, &status_iout) == ESP_OK)
        {
            if ((status_iout & 0x80U) != 0U)
            { // bit7=OCF: the rail tripped
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT);
            }
            if ((status_iout & 0x20U) != 0U)
            { // bit5=OCW: near the limit, still running
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT_WARN);
            }
        }
    }

    // INPUT summary (bit 13) or VIN_UV (bit 3) — read STATUS_INPUT for the supply (§7.6.58)
    if ((status_word & (K_STATUS_WORD_INPUT | K_STATUS_BYTE_VIN_UV)) != 0U)
    {
        uint8_t status_input = 0U;
        if (readRegister8(TPS546Reg::STATUS_INPUT, &status_input) == ESP_OK)
        {
            if ((status_input & K_STATUS_INPUT_VIN_OV_FAULT) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_OV);
            }
            if ((status_input & K_STATUS_INPUT_VIN_UV_WARN) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_UV_WARN);
            }
            if ((status_input & (K_STATUS_INPUT_VIN_UV_FAULT | K_STATUS_INPUT_LOW_VIN)) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_UV_FAULT);
            }
        }
    }

    // TEMPERATURE summary (STATUS_BYTE bit 2) — read STATUS_TEMPERATURE (§7.6.59)
    if (status_word & (1U << 2))
    {
        uint8_t status_temp = 0;
        if (readRegister8(TPS546Reg::STATUS_TEMPERATURE, &status_temp) == ESP_OK)
        {
            if (status_temp & 0xC0)
            { // bit7=OTF, bit6=OTW
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_TEMP);
            }
        }
    }

    // CML summary (STATUS_BYTE bit 1) — read STATUS_CML (§7.6.60).
    // The CML bit latches until CLEAR_FAULTS, so on its own it would report a
    // communication fault forever after one historical glitch. Gate it on the
    // transport actually failing recently.
    if ((status_word & (1U << 1)) && recentCommunicationFailure())
    {
        uint8_t status_cml = 0;
        if (readRegister8(TPS546Reg::STATUS_CML, &status_cml) == ESP_OK)
        {
            if (status_cml != 0)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            }
        }
    }

    if (vrFlagsHaveFault(fault_flags_))
    {
        ESP_LOGW(log_tag_, "Fault detected: STATUS_WORD=0x%04X, flags=0x%04X", status_word,
                 fault_flags_);
        status_ = VRStatus::FAULTED;
    }
    else if (status_ != VRStatus::ERROR)
    {
        status_ = output_enabled_ ? VRStatus::ENABLED : VRStatus::READY;
    }

    return ESP_OK;
}

} // namespace PMVoltageRegulator
