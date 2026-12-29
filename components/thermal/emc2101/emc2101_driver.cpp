// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file emc2101_driver.cpp
 * @brief EMC2101 Temperature Sensor and Fan Controller Driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "emc2101_driver.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cmath>
#include <cstring>

static const char *TAG = "EMC2101";
// The ID registers are read once at init, before the chip has necessarily finished
// power-on reset. Retry the transport a couple of times before declaring the part absent.
static constexpr int kChipIdReadAttempts = 3;
static constexpr uint32_t kChipIdRetryDelayMs = 10;

namespace PMThermal
{

// ===== Construction / Destruction =====

EMC2101Driver::EMC2101Driver(const BoardConfig::TempSensorConfig &temp_config)
    : name_(temp_config.name), i2c_bus_id_(temp_config.i2c_bus),
      i2c_address_(temp_config.i2c_address), update_interval_ms_(temp_config.update_interval),
      has_temp_config_(true), has_fan_config_(false)
{

    ESP_LOGI(TAG, "EMC2101 driver created (temp): %s (addr=0x%02X, bus=%s)", name_, i2c_address_,
             i2c_bus_id_ ? i2c_bus_id_ : "null");
}

EMC2101Driver::EMC2101Driver(const BoardConfig::FanConfig &fan_config)
    : name_(fan_config.name), fan_name_(fan_config.name), i2c_bus_id_(fan_config.i2c_bus),
      i2c_address_(fan_config.i2c_address), default_fan_speed_(fan_config.default_speed),
      has_temp_config_(false), has_fan_config_(true)
{

    ESP_LOGI(TAG, "EMC2101 driver created (fan): %s (addr=0x%02X, bus=%s)", name_, i2c_address_,
             i2c_bus_id_ ? i2c_bus_id_ : "null");
}

EMC2101Driver::EMC2101Driver(const BoardConfig::TempSensorConfig &temp_config,
                             const BoardConfig::FanConfig &fan_config)
    : name_(temp_config.name), fan_name_(fan_config.name), i2c_bus_id_(temp_config.i2c_bus),
      i2c_address_(temp_config.i2c_address), update_interval_ms_(temp_config.update_interval),
      default_fan_speed_(fan_config.default_speed), has_temp_config_(true), has_fan_config_(true)
{

    ESP_LOGI(TAG, "EMC2101 driver created (temp+fan): %s (addr=0x%02X, bus=%s)", name_,
             i2c_address_, i2c_bus_id_ ? i2c_bus_id_ : "null");
}

EMC2101Driver::~EMC2101Driver()
{
    if (running_)
    {
        stop();
    }
}

// ===== IComponent Interface =====

const char *EMC2101Driver::getName() const
{
    return name_;
}

esp_err_t EMC2101Driver::initialize()
{
    ESP_LOGI(TAG, "Initializing EMC2101: %s", name_);

    // Check the bus and address and add this device to the bus
    esp_err_t err = device_.attach(i2c_bus_id_, i2c_address_, TAG);
    if (err != ESP_OK)
    {
        return err;
    }

    // Verify chip identity
    err = verifyChipId();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Chip ID verification failed");
        return err;
    }

    // Configure chip for operation
    err = configureChip();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Chip configuration failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "EMC2101 initialized: %s", name_);

    return ESP_OK;
}

esp_err_t EMC2101Driver::start()
{
    ESP_LOGI(TAG, "Starting EMC2101: %s", name_);

    // Set default fan speed if fan config is available
    if (has_fan_config_)
    {
        esp_err_t err = setSpeed(default_fan_speed_);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to set default fan speed: %s", esp_err_to_name(err));
        }
    }

    sensor_valid_ = true;
    running_ = true;

    ESP_LOGI(TAG, "EMC2101 started: %s", name_);

    return ESP_OK;
}

esp_err_t EMC2101Driver::stop()
{
    ESP_LOGI(TAG, "Stopping EMC2101: %s", name_);

    // Set fan to maximum speed for safety (keep cooling on shutdown)
    if (has_fan_config_)
    {
        setSpeed(100U);
    }

    running_ = false;
    sensor_valid_ = false;

    ESP_LOGI(TAG, "EMC2101 stopped: %s", name_);

    return ESP_OK;
}

bool EMC2101Driver::isRunning() const
{
    return running_;
}

// ===== ITemperatureSensor Interface =====

float EMC2101Driver::getTemperature() const
{
    if (!running_ || !sensor_valid_)
    {
        return NAN;
    }

    uint8_t temp_high = 0;
    uint8_t temp_low = 0;
    esp_err_t err = readRegister(EMC2101Reg::EXTERNAL_TEMP_HIGH, &temp_high);
    if (err != ESP_OK)
    {
        return NAN;
    }
    err = readRegister(EMC2101Reg::EXTERNAL_TEMP_LOW, &temp_low);
    if (err != ESP_OK)
    {
        return NAN;
    }

    // 0x7F in high byte indicates diode fault (open/short)
    if (temp_high == 0x7F)
    {
        ESP_LOGW(TAG, "External diode fault detected");
        return NAN;
    }

    // Convert: high byte is signed integer, low byte bits [7:5] are 0.125 steps
    float temperature = static_cast<float>(static_cast<int8_t>(temp_high));
    temperature += static_cast<float>((temp_low >> 5) & 0x07) * 0.125f;
    return temperature;
}

bool EMC2101Driver::isValid() const
{
    return running_ && sensor_valid_;
}

// ===== IFanController Interface =====

esp_err_t EMC2101Driver::setSpeed(uint8_t speed_percent)
{
    if (speed_percent > 100U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGD(TAG, "Setting fan speed: %u%%", speed_percent);

    uint8_t pwm_value = speedToPWM(speed_percent);
    esp_err_t err = writeRegister(EMC2101Reg::FAN_SETTING, pwm_value);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to write fan speed: %s", esp_err_to_name(err));
        return err;
    }

    fan_speed_percent_ = speed_percent;

    return ESP_OK;
}

uint8_t EMC2101Driver::getSpeed() const
{
    return fan_speed_percent_;
}

const char *EMC2101Driver::getFanName() const
{
    // getName() is the component-registry identity, which for the combo temp+fan
    // instantiation is the temperature sensor's name. Fan telemetry wants the name the
    // board gave the fan, so /api/status does not label the fan "asic_temp".
    return (fan_name_ != nullptr) ? fan_name_ : name_;
}

uint16_t EMC2101Driver::getRPM() const
{
    if (!running_)
    {
        return 0;
    }

    // EMC2101 requires reading LSB first (latches MSB)
    uint8_t tach_lsb = 0;
    uint8_t tach_msb = 0;
    esp_err_t err = readRegister(EMC2101Reg::TACH_LSB, &tach_lsb);
    if (err != ESP_OK)
        return 0;
    err = readRegister(EMC2101Reg::TACH_MSB, &tach_msb);
    if (err != ESP_OK)
        return 0;

    uint16_t tach_count = (static_cast<uint16_t>(tach_msb) << 8) | tach_lsb;
    if (tach_count == 0xFFFF || tach_count == 0)
        return 0;

    return tachCountToRPM(tach_count);
}

esp_err_t EMC2101Driver::getStatus(FanStatus *status) const
{
    if (status == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    status->speed_percent = fan_speed_percent_;
    status->rpm = getRPM();
    status->stalled = isStalled();
    status->present = isPresent();

    return ESP_OK;
}

bool EMC2101Driver::isStalled() const
{
    if (!running_ || fan_speed_percent_ == 0)
    {
        return false;
    }

    // Fan is stalled if commanded to run but RPM reads near zero
    uint16_t rpm = getRPM();
    return (fan_speed_percent_ > 0 && rpm < 100);
}

bool EMC2101Driver::isPresent() const
{
    if (!running_)
    {
        return false;
    }

    // Read tach registers — 0xFFFF means no fan detected (open circuit)
    uint8_t tach_lsb = 0;
    uint8_t tach_msb = 0;
    if (readRegister(EMC2101Reg::TACH_LSB, &tach_lsb) != ESP_OK)
        return false;
    if (readRegister(EMC2101Reg::TACH_MSB, &tach_msb) != ESP_OK)
        return false;

    uint16_t tach_count = (static_cast<uint16_t>(tach_msb) << 8) | tach_lsb;
    return (tach_count != 0xFFFF);
}

// ===== Private Methods =====

// An unattached device fails with ESP_ERR_INVALID_STATE and no warning: no transfer
// was attempted.
esp_err_t EMC2101Driver::writeRegister(uint8_t reg, uint8_t value)
{
    const esp_err_t err = device_.write8(reg, value);
    if ((err != ESP_OK) && device_.isAttached())
    {
        ESP_LOGW(TAG, "Failed to write register 0x%02X: %s", reg, esp_err_to_name(err));
    }

    return err;
}

esp_err_t EMC2101Driver::readRegister(uint8_t reg, uint8_t *value) const
{
    const esp_err_t err = device_.read8(reg, value);
    if ((err != ESP_OK) && device_.isAttached())
    {
        ESP_LOGW(TAG, "Failed to read register 0x%02X: %s", reg, esp_err_to_name(err));
    }

    return err;
}

esp_err_t EMC2101Driver::verifyChipId()
{
    uint8_t product_id = 0;
    uint8_t manufacturer_id = 0;
    esp_err_t err = ESP_FAIL;

    // Retry only on transport failure; a successful read of an unexpected value is a
    // real mismatch and must fail immediately rather than spin.
    for (int attempt = 1; attempt <= kChipIdReadAttempts; attempt++)
    {
        err = readRegister(EMC2101Reg::PRODUCT_ID, &product_id);
        if (err == ESP_OK)
        {
            err = readRegister(EMC2101Reg::MANUFACTURER_ID, &manufacturer_id);
        }
        if (err == ESP_OK)
        {
            break;
        }
        if (attempt < kChipIdReadAttempts)
        {
            vTaskDelay(pdMS_TO_TICKS(kChipIdRetryDelayMs));
        }
    }

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to read ID registers after %d attempts: %s", kChipIdReadAttempts,
                 esp_err_to_name(err));
        return err;
    }

    const char *variant = (product_id == EMC2101ID::PRODUCT_ID_R) ? " (EMC2101-R)" : "";
    ESP_LOGI(TAG, "EMC2101 ID: product=0x%02X%s, manufacturer=0x%02X", product_id, variant,
             manufacturer_id);

    if (product_id != EMC2101ID::PRODUCT_ID && product_id != EMC2101ID::PRODUCT_ID_R)
    {
        ESP_LOGE(TAG, "Unexpected product ID: 0x%02X (expected 0x%02X or 0x%02X)", product_id,
                 EMC2101ID::PRODUCT_ID, EMC2101ID::PRODUCT_ID_R);
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (manufacturer_id != EMC2101ID::MANUFACTURER_ID)
    {
        ESP_LOGE(TAG, "Unexpected manufacturer ID: 0x%02X (expected 0x%02X)", manufacturer_id,
                 EMC2101ID::MANUFACTURER_ID);
        return ESP_ERR_INVALID_RESPONSE;
    }

    return ESP_OK;
}

esp_err_t EMC2101Driver::configureChip()
{
    ESP_LOGI(TAG, "Configuring EMC2101: %s", name_);

    // Set conversion rate based on update_interval_ms_
    // EMC2101 Conversion Rate Register (0x04) mapping per datasheet:
    //   0x00 = 1/16 Hz (16s), 0x01 = 1/8 Hz (8s), 0x02 = 1/4 Hz (4s),
    //   0x03 = 1/2 Hz (2s),   0x04 = 1 Hz (1s),   0x05 = 2 Hz (500ms),
    //   0x06 = 4 Hz (250ms),  0x07 = 8 Hz (125ms), 0x08 = 16 Hz (62.5ms),
    //   0x09 = 32 Hz (31.25ms)
    if (has_temp_config_)
    {
        uint8_t rate = 0x04; // 1 Hz default
        if (update_interval_ms_ <= 32)
            rate = 0x09; // 32 Hz
        else if (update_interval_ms_ <= 63)
            rate = 0x08; // 16 Hz
        else if (update_interval_ms_ <= 125)
            rate = 0x07; // 8 Hz
        else if (update_interval_ms_ <= 250)
            rate = 0x06; // 4 Hz
        else if (update_interval_ms_ <= 500)
            rate = 0x05; // 2 Hz
        else if (update_interval_ms_ <= 1000)
            rate = 0x04; // 1 Hz
        else if (update_interval_ms_ <= 2000)
            rate = 0x03; // 1/2 Hz
        else if (update_interval_ms_ <= 4000)
            rate = 0x02; // 1/4 Hz
        else if (update_interval_ms_ <= 8000)
            rate = 0x01; // 1/8 Hz
        else
            rate = 0x00; // 1/16 Hz

        esp_err_t err = writeRegister(EMC2101Reg::CONVERSION_RATE, rate);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to set conversion rate: %s", esp_err_to_name(err));
            return err;
        }
    }

    // Configure the fan driver for direct (non-LUT) control by default.
    if (has_fan_config_)
    {
        // FAN_CONFIG (0x4Ah) bit 5 is PROG, not a DAC select: 1 bypasses the Fan Control
        // Look-Up Table so writes to FAN_SETTING (0x4Ch) drive the output immediately
        // (datasheet Register 5-14). Every other bit is deliberately cleared: POLARITY 0 is
        // non-inverted, which is also what the 10k ALERT/TACH pull-up selects as the POR
        // default on the EMC2101-R (Table 4-1), CLK_SEL/CLK_OVR 0 keeps the 360 kHz PWM
        // base clock, and TACH_M 00 is the only mode that clock supports (Table 5-4 note).
        uint8_t fan_config = 0;
        fan_config |= (1 << 5); // PROG: drive from FAN_SETTING, bypass the LUT
        esp_err_t err = writeRegister(EMC2101Reg::FAN_CONFIG, fan_config);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to set fan config: %s", esp_err_to_name(err));
            return err;
        }

        // Bypass the spin-up routine. The chip runs it on every FAN_SETTING change from 00h
        // to non-zero (datasheet 5.17), and its POR value 3Fh means 100 % drive for up to
        // 3.2 s. The fan powers up at 0 % (10k ALERT/TACH pull-up, Table 4-1), so start()'s
        // first duty write would otherwise kick it to full speed on every cold boot. That
        // write is default_speed (50 % or more on every board using this driver), which
        // starts the fan without a kick.
        err = writeRegister(EMC2101Reg::FAN_SPIN_UP, kFanSpinUpBypass);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to bypass fan spin-up: %s", esp_err_to_name(err));
            return err;
        }

        // Repurpose the ALERT/TACH pin as the tachometer input. Without this the pin stays
        // an open-drain interrupt output (CONFIGURATION 0x03h bit 2 ALT_TCH, POR 0), the
        // tach counter never runs, and TACH_LSB/MSB read 0xFFFF forever -- which is why
        // fan RPM read 0 with present=false and a false stall on every board using this
        // driver. Read-modify-write, never a blind write: bit 4 of the same register is
        // DAC, which would switch the FAN pin from PWM to an analog DAC output and break
        // fan control outright.
        //
        // This gives up the hardware ALERT output, which the driver does not use. On
        // Bitcube BM1373 the pin is physically wired to the fan tach (with a 10k pull-up),
        // so nothing is lost.
        uint8_t chip_config = 0;
        err = readRegister(EMC2101Reg::CONFIGURATION, &chip_config);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to read configuration: %s", esp_err_to_name(err));
            return err;
        }
        chip_config |= kConfigAltTch;
        err = writeRegister(EMC2101Reg::CONFIGURATION, chip_config);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to enable tachometer input: %s", esp_err_to_name(err));
            return err;
        }

        // FAN_SETTING is 6-bit, but its full scale is 2 x PWM_F -- not 63. At the POR
        // PWM_F of 0x17 (23) full scale is 46, so a 0..63 mapping would overdrive every
        // commanded percentage (50% becomes 67% duty) and saturate above ~73%. Datasheet
        // Table 5-7 pins the relation: at PWM_F 0x1F a FAN_SETTING of 0x2E (46) is 74.2%
        // duty, i.e. 46/62. Derive the scale from the device rather than writing 0x4D, so
        // the PWM carrier frequency stays wherever the part left it.
        uint8_t pwm_f = 0;
        err = readRegister(EMC2101Reg::PWM_FREQ, &pwm_f);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to read PWM frequency: %s", esp_err_to_name(err));
            return err;
        }
        pwm_full_scale_ = pwmFullScale(pwm_f);
        ESP_LOGD(TAG, "PWM_F=0x%02X -> FAN_SETTING full scale %u", pwm_f, pwm_full_scale_);
    }

    ESP_LOGI(TAG, "EMC2101 configured: %s", name_);

    return ESP_OK;
}

uint8_t EMC2101Driver::pwmFullScale(uint8_t pwm_f)
{
    // Duty = FAN_SETTING / (2 x PWM_F), with PWM_F the low 5 bits of 0x4Dh (datasheet
    // Register 5-17 and Table 5-7). Clamp to the register's own 6-bit ceiling so a
    // PWM_F above 0x1F cannot ask for a FAN_SETTING that does not fit.
    const uint8_t pwm_f_bits = static_cast<uint8_t>(pwm_f & 0x1FU);
    if (pwm_f_bits == 0U)
    {
        return kFanSettingMax; // 0 would make the duty undefined; fall back to the ceiling
    }
    const uint16_t scale = static_cast<uint16_t>(2U * pwm_f_bits);
    return (scale > kFanSettingMax) ? kFanSettingMax : static_cast<uint8_t>(scale);
}

uint8_t EMC2101Driver::speedToPWM(uint8_t speed_percent) const
{
    // 0 = off, pwm_full_scale_ = 100% duty. Writing the raw 6-bit ceiling instead would
    // overdrive every value below 100%, since full scale is 2 x PWM_F (see configureChip).
    if (speed_percent == 0)
    {
        return 0;
    }
    if (speed_percent >= 100)
    {
        return pwm_full_scale_;
    }
    return static_cast<uint8_t>((static_cast<uint16_t>(speed_percent) * pwm_full_scale_) /
                                100U);
}

uint16_t EMC2101Driver::tachCountToRPM(uint16_t tach_count) const
{
    if (tach_count == 0 || tach_count == 0xFFFF)
    {
        return 0;
    }

    // EMC2101 datasheet (DS20006703, section 5.14, Equation 5-2):
    // RPM = 5,400,000 / TACH_COUNT, TACH_COUNT being TACH[15:0].
    static constexpr uint32_t RPM_NUMERATOR = 5400000;

    uint16_t rpm = static_cast<uint16_t>(RPM_NUMERATOR / tach_count);
    return rpm;
}

} // namespace PMThermal

// ===================================================================
// Auto-registration with ThermalRegistry
// ===================================================================

#include "thermal/thermal_registry.h"
#include "esp_attr.h"
#include <array>
#include <optional>

static struct EMC2101Registrar
{
    EMC2101Registrar()
    {
        PMThermal::ThermalRegistry::instance().registerDriver(
            "emc2101",
            [](const BoardConfig::ThermalDeviceConfig &cfg) -> PMThermal::ThermalDeviceFacets
            {
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMThermal::EMC2101Driver>, 8U>
                    s_pool;
                for (auto &slot : s_pool)
                {
                    if (slot.has_value())
                    {
                        continue;
                    }
                    if (cfg.sensor != nullptr && cfg.fan != nullptr)
                    {
                        slot.emplace(*cfg.sensor, *cfg.fan);
                    }
                    else if (cfg.sensor != nullptr)
                    {
                        slot.emplace(*cfg.sensor);
                    }
                    else if (cfg.fan != nullptr)
                    {
                        slot.emplace(*cfg.fan);
                    }
                    else
                    {
                        return {};
                    }
                    PMThermal::EMC2101Driver *driver = &slot.value();
                    // The part always drives a fan, so a sensor-configured
                    // device exposes the fan facet even without a fan entry.
                    // Fan-only never exposes the sensor facet: an absent
                    // external diode reads invalid and would trip the
                    // all-sensors fail-safe.
                    PMThermal::ITemperatureSensor *sensor =
                        (cfg.sensor != nullptr) ? driver : nullptr;
                    return {driver, sensor, driver};
                }
                return {};
            });
    }
} emc2101_registrar;
