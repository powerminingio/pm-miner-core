// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ds4412_driver.cpp
 * @brief DS4412 feedback-trim voltage regulator driver implementation
 *
 * The DS4412 is not a standalone regulator. This driver treats it as a
 * voltage-control backend by converting absolute rail targets into DAC
 * source/sink current around the board's zero-current nominal voltage.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ds4412_driver.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "voltage_regulator/vr_registry.h"
#include <array>
#include <cmath>
#include <optional>

static const char *const TAG = "DS4412";

namespace PMVoltageRegulator
{

namespace
{

static constexpr uint8_t K_DS4412_I2C_ADDRESS = 0x48U;
static constexpr uint8_t K_OUT0_REGISTER = 0xF8U;
static constexpr uint8_t K_OUT1_REGISTER = 0xF9U;
static constexpr uint8_t K_MAX_MAGNITUDE_STEPS = 15U;
static constexpr uint32_t K_RFS_MIN_OHMS = 2250U;
static constexpr uint32_t K_RFS_MAX_OHMS = 9000U;
static constexpr double K_VRFS_VOLTS = 0.607;
static constexpr double K_FULL_SCALE_GAIN = 15.0 / 1.974;

static uint8_t encodeStepsToRegister(int8_t signed_steps)
{
    if (signed_steps == 0)
    {
        return 0U;
    }

    uint8_t magnitude = static_cast<uint8_t>((signed_steps > 0) ? signed_steps : -signed_steps);
    uint8_t value = static_cast<uint8_t>(magnitude & 0x0FU);
    if (signed_steps < 0)
    {
        value = static_cast<uint8_t>(value | 0x80U);
    }
    return value;
}

} // namespace

static bool s_registered_ds4412 = []()
{
    VRRegistry::instance().registerDriver(
        "ds4412", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            // Driver-owned board fields; generated per instance name.
            const BoardConfig::Ds4412Params *params = BoardConfig::findDs4412Params(config.name);
            if (params == nullptr)
            {
                ESP_LOGE(TAG, "No DS4412 driver params generated for '%s'",
                         (config.name != nullptr) ? config.name : "(null)");
                return nullptr;
            }
            static std::array<std::optional<DS4412Driver>, 8U> s_pool;
            for (auto &slot : s_pool)
            {
                if (!slot.has_value())
                {
                    slot.emplace(config, *params);
                    return &slot.value();
                }
            }
            return nullptr;
        });
    return true;
}();

DS4412Driver::DS4412Driver(const BoardConfig::VRConfig &config,
                           const BoardConfig::Ds4412Params &params)
    : config_(config), params_(params), target_voltage_mv_(config.default_voltage)
{
    ESP_LOGI(TAG, "DS4412 driver created: %s (bus=%s, output=%u, addr=0x%02X)", config_.name,
             (config_.i2c_bus != nullptr) ? config_.i2c_bus : "null",
             static_cast<unsigned>(params_.output_channel), config_.i2c_address);
}

DS4412Driver::~DS4412Driver()
{
    disconnectI2CBus();
}

const char *DS4412Driver::getName() const
{
    return config_.name;
}

esp_err_t DS4412Driver::initialize()
{
    ESP_LOGI(TAG, "Initializing DS4412: %s", config_.name);
    status_ = VRStatus::INITIALIZING;

    esp_err_t err = validateHardwareConfig();
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    err = connectI2CBus();
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    if (config_.enable_pin != GPIO_NUM_NC)
    {
        err = configureEnablePin(GPIO_MODE_INPUT_OUTPUT, 0U);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to configure enable GPIO %d: %s", config_.enable_pin,
                     esp_err_to_name(err));
            status_ = VRStatus::ERROR;
            return err;
        }
        (void)gpio_set_drive_capability(config_.enable_pin, GPIO_DRIVE_CAP_3);
    }

    err = writeOutputRegister(K_OUT0_REGISTER, 0U);
    if (err == ESP_OK)
    {
        err = writeOutputRegister(K_OUT1_REGISTER, 0U);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to program DS4412 outputs to zero current: %s",
                 esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    applied_steps_ = 0;
    communication_fault_ = false;
    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t DS4412Driver::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = setVoltage(config_.default_voltage);
    if (err != ESP_OK)
    {
        return err;
    }

    err = enable();
    if (err != ESP_OK)
    {
        return err;
    }

    running_ = true;
    return ESP_OK;
}

esp_err_t DS4412Driver::stop()
{
    esp_err_t err = ESP_OK;
    if (output_enabled_)
    {
        err = disable();
    }
    running_ = false;
    if (status_ != VRStatus::ERROR && status_ != VRStatus::FAULTED)
    {
        status_ = VRStatus::READY;
    }
    return err;
}

bool DS4412Driver::isRunning() const
{
    return running_;
}

esp_err_t DS4412Driver::setVoltage(uint32_t voltage_mv)
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (voltage_mv < config_.min_voltage || voltage_mv > config_.max_voltage)
    {
        ESP_LOGE(TAG, "Voltage %lu mV out of range [%lu, %lu]",
                 static_cast<unsigned long>(voltage_mv),
                 static_cast<unsigned long>(config_.min_voltage),
                 static_cast<unsigned long>(config_.max_voltage));
        return ESP_ERR_INVALID_ARG;
    }

    int8_t signed_steps = 0;
    uint32_t applied_voltage_mv = config_.default_voltage;
    esp_err_t err = encodeVoltageTarget(voltage_mv, &signed_steps, &applied_voltage_mv);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeOutputRegister(getSelectedOutputRegister(), encodeStepsToRegister(signed_steps));
    if (err != ESP_OK)
    {
        communication_fault_ = true;
        status_ = VRStatus::FAULTED;
        return err;
    }

    applied_steps_ = signed_steps;
    target_voltage_mv_ = applied_voltage_mv;
    communication_fault_ = false;
    if (output_enabled_)
    {
        status_ = VRStatus::ENABLED;
    }
    else
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

uint32_t DS4412Driver::getVoltage() const
{
    return target_voltage_mv_;
}

esp_err_t DS4412Driver::setVoltageTrimSteps(int32_t trim_steps)
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }
    // The DAC has 15 steps per polarity. An out-of-range request is refused, not clamped: a caller
    // told ESP_OK would persist and display a trim the hardware never applied.
    if (trim_steps < -static_cast<int32_t>(K_MAX_MAGNITUDE_STEPS) ||
        trim_steps > static_cast<int32_t>(K_MAX_MAGNITUDE_STEPS))
    {
        ESP_LOGW(TAG, "DS4412 trim %ld out of range [%d, %d]", static_cast<long>(trim_steps),
                 -static_cast<int>(K_MAX_MAGNITUDE_STEPS),
                 static_cast<int>(K_MAX_MAGNITUDE_STEPS));
        return ESP_ERR_INVALID_ARG;
    }
    const int8_t signed_steps = static_cast<int8_t>(trim_steps);
    const double voltage_step_mv = getVoltageStepMv();
    if (voltage_step_mv <= 0.0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const int32_t applied_mv_signed = static_cast<int32_t>(std::lround(
        static_cast<double>(config_.default_voltage) +
        (static_cast<double>(signed_steps) * voltage_step_mv)));
    if (applied_mv_signed < 0)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t applied_mv = static_cast<uint32_t>(applied_mv_signed);

    esp_err_t err = writeOutputRegister(getSelectedOutputRegister(), encodeStepsToRegister(signed_steps));
    if (err != ESP_OK)
    {
        communication_fault_ = true;
        status_ = VRStatus::FAULTED;
        return err;
    }

    applied_steps_ = signed_steps;
    target_voltage_mv_ = applied_mv;
    communication_fault_ = false;
    if (output_enabled_)
    {
        status_ = VRStatus::ENABLED;
    }
    else
    {
        status_ = VRStatus::READY;
    }

    ESP_LOGI(TAG, "DS4412 trim set to %ld steps (%lumV)", static_cast<long>(signed_steps),
             static_cast<unsigned long>(applied_mv));
    return ESP_OK;
}

int32_t DS4412Driver::getVoltageTrimSteps() const
{
    return static_cast<int32_t>(applied_steps_);
}

esp_err_t DS4412Driver::getVoltageTrimStepsRange(int32_t *out_min_steps,
                                                 int32_t *out_max_steps) const
{
    if (out_min_steps == nullptr || out_max_steps == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_min_steps = -static_cast<int32_t>(K_MAX_MAGNITUDE_STEPS);
    *out_max_steps = static_cast<int32_t>(K_MAX_MAGNITUDE_STEPS);
    return ESP_OK;
}

esp_err_t DS4412Driver::setCurrentLimit(uint32_t current_ma)
{
    (void)current_ma;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t DS4412Driver::enable()
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (config_.enable_pin == GPIO_NUM_NC)
    {
        esp_err_t err = setVoltage(target_voltage_mv_);
        if (err != ESP_OK)
        {
            return err;
        }
    }
    else
    {
        esp_err_t err = setEnableLevel(true);
        if (err != ESP_OK)
        {
            status_ = VRStatus::ERROR;
            return err;
        }
    }

    if (config_.stabilization_delay_ms > 0U)
    {
        vTaskDelay(pdMS_TO_TICKS(config_.stabilization_delay_ms));
    }

    output_enabled_ = true;
    communication_fault_ = false;
    status_ = VRStatus::ENABLED;
    return ESP_OK;
}

esp_err_t DS4412Driver::disable()
{
    if (status_ == VRStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    if (config_.enable_pin == GPIO_NUM_NC)
    {
        err = writeOutputRegister(getSelectedOutputRegister(), 0U);
        if (err == ESP_OK)
        {
            applied_steps_ = 0;
        }
    }
    else
    {
        err = setEnableLevel(false);
    }

    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    output_enabled_ = false;
    if (communication_fault_)
    {
        status_ = VRStatus::FAULTED;
    }
    else
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

bool DS4412Driver::supportsOutputGating() const
{
    // The DS4412 is a current DAC trimming somebody else's feedback divider, not
    // a power switch. Without an enable pin, disable() can only zero the trim
    // (see disable() above) -- the rail stays energised at its nominal voltage.
    // Callers that need the rail actually de-energised must not count on us.
    return config_.enable_pin != GPIO_NUM_NC;
}

bool DS4412Driver::isEnabled() const
{
    return output_enabled_;
}

float DS4412Driver::getOutputVoltage() const
{
    return static_cast<float>(target_voltage_mv_) / 1000.0f;
}

bool DS4412Driver::hasOutputVoltageTelemetry() const
{
    // The DS4412 is a two-channel current DAC used here as a margining trim; it has no
    // voltage readback path at all. getOutputVoltage() therefore returns the commanded
    // setpoint, which callers must not mistake for a measurement.
    return false;
}

float DS4412Driver::getOutputCurrent() const
{
    return -1.0f;
}

float DS4412Driver::getTemperature() const
{
    return -1.0f;
}

bool DS4412Driver::isFaulted() const
{
    return communication_fault_;
}

uint16_t DS4412Driver::getFaults() const
{
    if (communication_fault_)
    {
        return static_cast<uint16_t>(VRFault::COMMUNICATION);
    }
    return 0U;
}

esp_err_t DS4412Driver::clearFaults()
{
    communication_fault_ = false;
    if (output_enabled_)
    {
        status_ = VRStatus::ENABLED;
    }
    else
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

esp_err_t DS4412Driver::waitForPowerGood(uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (!output_enabled_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return communication_fault_ ? ESP_FAIL : ESP_OK;
}

VRStatus DS4412Driver::getStatus() const
{
    if (communication_fault_)
    {
        return VRStatus::FAULTED;
    }
    return status_;
}

esp_err_t DS4412Driver::connectI2CBus()
{
    if (config_.i2c_bus == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (config_.i2c_address != K_DS4412_I2C_ADDRESS)
    {
        ESP_LOGE(TAG, "DS4412 address must be 0x%02X, got 0x%02X", K_DS4412_I2C_ADDRESS,
                 config_.i2c_address);
        return ESP_ERR_INVALID_ARG;
    }

    i2c_bus_ = PMHAL::I2CBus::get(config_.i2c_bus);
    if (i2c_bus_ == nullptr)
    {
        ESP_LOGE(TAG, "I2C bus '%s' not found", config_.i2c_bus);
        return ESP_ERR_NOT_FOUND;
    }

    return reconnectI2CBus();
}

esp_err_t DS4412Driver::reconnectI2CBus()
{
    if (i2c_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (dev_handle_ != nullptr)
    {
        (void)i2c_bus_->removeDevice(dev_handle_);
        dev_handle_ = nullptr;
    }

    return i2c_bus_->addDevice(K_DS4412_I2C_ADDRESS, &dev_handle_);
}

void DS4412Driver::disconnectI2CBus()
{
    if (i2c_bus_ != nullptr && dev_handle_ != nullptr)
    {
        (void)i2c_bus_->removeDevice(dev_handle_);
        dev_handle_ = nullptr;
    }
}

esp_err_t DS4412Driver::configureEnablePin(gpio_mode_t mode, uint32_t initial_level)
{
    if (config_.enable_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    gpio_config_t gpio_cfg = {};
    gpio_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.enable_pin));
    gpio_cfg.mode = mode;
    gpio_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_cfg.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&gpio_cfg);
    if (err != ESP_OK)
    {
        return err;
    }

    return gpio_set_level(config_.enable_pin, initial_level);
}

esp_err_t DS4412Driver::setEnableLevel(bool enabled)
{
    if (config_.enable_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }
    return gpio_set_level(config_.enable_pin, enabled ? 1U : 0U);
}

esp_err_t DS4412Driver::writeOutputRegister(uint8_t reg, uint8_t value)
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t data[2] = {reg, value};
    esp_err_t err = i2c_bus_->write(dev_handle_, data, sizeof(data));
    if (err != ESP_ERR_INVALID_STATE)
    {
        return err;
    }

    err = reconnectI2CBus();
    if (err != ESP_OK)
    {
        return err;
    }

    return i2c_bus_->write(dev_handle_, data, sizeof(data));
}

esp_err_t DS4412Driver::encodeVoltageTarget(uint32_t voltage_mv, int8_t *out_steps,
                                            uint32_t *out_applied_voltage_mv) const
{
    if (out_steps == nullptr || out_applied_voltage_mv == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const double voltage_step_mv = getVoltageStepMv();
    if (voltage_step_mv <= 0.0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const int32_t delta_mv =
        static_cast<int32_t>(voltage_mv) - static_cast<int32_t>(config_.default_voltage);
    const double ideal_steps = static_cast<double>(delta_mv) / voltage_step_mv;
    long rounded_steps = std::lround(ideal_steps);
    if (rounded_steps > static_cast<long>(K_MAX_MAGNITUDE_STEPS) ||
        rounded_steps < -static_cast<long>(K_MAX_MAGNITUDE_STEPS))
    {
        ESP_LOGE(TAG, "Voltage %lu mV requires %ld DAC steps, beyond DS4412 range",
                 static_cast<unsigned long>(voltage_mv), rounded_steps);
        return ESP_ERR_INVALID_ARG;
    }

    *out_steps = static_cast<int8_t>(rounded_steps);
    *out_applied_voltage_mv = static_cast<uint32_t>(
        std::lround(static_cast<double>(config_.default_voltage) +
                    (static_cast<double>(*out_steps) * voltage_step_mv)));
    return ESP_OK;
}

uint32_t DS4412Driver::getSelectedFsResistorOhms() const
{
    return (params_.output_channel == 0U) ? params_.fs0_resistor_ohms
                                                 : params_.fs1_resistor_ohms;
}

uint8_t DS4412Driver::getSelectedOutputRegister() const
{
    return (params_.output_channel == 0U) ? K_OUT0_REGISTER : K_OUT1_REGISTER;
}

double DS4412Driver::getFullScaleCurrentUa() const
{
    const uint32_t rfs_ohms = getSelectedFsResistorOhms();
    if (rfs_ohms == 0U)
    {
        return 0.0;
    }

    return ((K_VRFS_VOLTS / static_cast<double>(rfs_ohms)) * K_FULL_SCALE_GAIN) * 1000000.0;
}

double DS4412Driver::getVoltageStepMv() const
{
    const double full_scale_current_ua = getFullScaleCurrentUa();
    if (full_scale_current_ua <= 0.0)
    {
        return 0.0;
    }

    return (full_scale_current_ua / static_cast<double>(K_MAX_MAGNITUDE_STEPS)) *
           (static_cast<double>(params_.feedback_upper_resistor_ohms) / 1000.0);
}

esp_err_t DS4412Driver::validateHardwareConfig() const
{
    if (config_.default_voltage == 0U)
    {
        ESP_LOGE(TAG, "DS4412 requires non-zero default_voltage");
        return ESP_ERR_INVALID_ARG;
    }

    if (params_.output_channel > 1U)
    {
        ESP_LOGE(TAG, "Invalid DS4412 output channel: %u",
                 static_cast<unsigned>(params_.output_channel));
        return ESP_ERR_INVALID_ARG;
    }

    if (params_.feedback_upper_resistor_ohms == 0U)
    {
        ESP_LOGE(TAG, "DS4412 feedback_upper_resistor_ohms must be non-zero");
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t selected_fs = getSelectedFsResistorOhms();
    if (selected_fs < K_RFS_MIN_OHMS || selected_fs > K_RFS_MAX_OHMS)
    {
        ESP_LOGE(TAG, "DS4412 selected FS resistor must be within [%lu, %lu] ohms",
                 static_cast<unsigned long>(K_RFS_MIN_OHMS),
                 static_cast<unsigned long>(K_RFS_MAX_OHMS));
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t other_fs = (params_.output_channel == 0U)
                                  ? params_.fs1_resistor_ohms
                                  : params_.fs0_resistor_ohms;
    if (other_fs != 0U && (other_fs < K_RFS_MIN_OHMS || other_fs > K_RFS_MAX_OHMS))
    {
        ESP_LOGE(TAG, "DS4412 unused-channel FS resistor must be 0 or within [%lu, %lu] ohms",
                 static_cast<unsigned long>(K_RFS_MIN_OHMS),
                 static_cast<unsigned long>(K_RFS_MAX_OHMS));
        return ESP_ERR_INVALID_ARG;
    }

    const double full_scale_delta_mv =
        getFullScaleCurrentUa() *
        (static_cast<double>(params_.feedback_upper_resistor_ohms) / 1000.0);
    const double min_supported_mv = static_cast<double>(config_.default_voltage) - full_scale_delta_mv;
    const double max_supported_mv = static_cast<double>(config_.default_voltage) + full_scale_delta_mv;

    if (static_cast<double>(config_.min_voltage) < min_supported_mv - 0.5 ||
        static_cast<double>(config_.max_voltage) > max_supported_mv + 0.5)
    {
        ESP_LOGE(TAG,
                 "Configured voltage range [%lu, %lu] exceeds DS4412 achievable span [%.1f, %.1f]",
                 static_cast<unsigned long>(config_.min_voltage),
                 static_cast<unsigned long>(config_.max_voltage), min_supported_mv,
                 max_supported_mv);
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

} // namespace PMVoltageRegulator
