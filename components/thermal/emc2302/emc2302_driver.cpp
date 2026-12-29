// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file emc2302_driver.cpp
 * @brief EMC2302 I2C fan controller driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "thermal/emc2302/emc2302_driver.h"
#include "esp_log.h"
#include <algorithm>

static const char *const TAG = "EMC2302";

namespace PMThermal
{

EMC2302FanDriver::EMC2302FanDriver(const BoardConfig::FanConfig &fan_config)
    : name_(fan_config.name), i2c_bus_id_(fan_config.i2c_bus), i2c_address_(fan_config.i2c_address),
      channel_(fan_config.pwm_channel), default_speed_(fan_config.default_speed)
{
    ESP_LOGI(TAG, "EMC2302 driver created: %s (addr=0x%02X bus=%s ch=%u)", name_, i2c_address_,
             i2c_bus_id_ ? i2c_bus_id_ : "null", static_cast<unsigned>(channel_));
}

EMC2302FanDriver::~EMC2302FanDriver()
{
    if (running_)
    {
        stop();
    }
}

const char *EMC2302FanDriver::getName() const
{
    return name_;
}

esp_err_t EMC2302FanDriver::initialize()
{
    ESP_LOGI(TAG, "Initializing EMC2302: %s", name_);

    // Checked before attach() so a bad channel never adds the device to the bus.
    if (channel_ >= kChannelCount)
    {
        ESP_LOGE(TAG, "Invalid fan channel %u (expected 0..1)", static_cast<unsigned>(channel_));
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = device_.attach(i2c_bus_id_, i2c_address_, TAG);
    if (err != ESP_OK)
    {
        return err;
    }

    err = verifyChipId();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "EMC2302 ID verification failed");
        return err;
    }

    err = configureControllerDefaults();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "EMC2302 default configuration failed");
        return err;
    }

    return ESP_OK;
}

esp_err_t EMC2302FanDriver::start()
{
    esp_err_t err = setSpeed(default_speed_);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set default fan speed for %s: %s", name_, esp_err_to_name(err));
        return err;
    }

    running_ = true;
    return ESP_OK;
}

esp_err_t EMC2302FanDriver::stop()
{
    // Keep cooling on shutdown path.
    setSpeed(100U);
    running_ = false;
    return ESP_OK;
}

bool EMC2302FanDriver::isRunning() const
{
    return running_;
}

esp_err_t EMC2302FanDriver::setSpeed(uint8_t speed_percent)
{
    if (!device_.isAttached())
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (speed_percent > 100U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = writeRegister(fanDriveReg(channel_), speedToDrive(speed_percent));
    if (err != ESP_OK)
    {
        return err;
    }

    speed_percent_ = speed_percent;
    return ESP_OK;
}

uint8_t EMC2302FanDriver::getSpeed() const
{
    return speed_percent_;
}

uint16_t EMC2302FanDriver::getRPM() const
{
    if (!running_)
    {
        return 0U;
    }

    uint16_t raw_tach = 0U;
    if (readTachRaw(&raw_tach) != ESP_OK)
    {
        return 0U;
    }
    if (raw_tach == 0U || isOpenTachRaw(raw_tach))
    {
        return 0U;
    }

    uint16_t tach_count = static_cast<uint16_t>(raw_tach >> kTachUnusedBits);
    if (tach_count == 0U)
    {
        return 0U;
    }

    uint32_t rpm = kRPMFactor / tach_count;
    if (rpm <= kTachRangeMin)
    {
        return 0U;
    }
    rpm *= kTachCountMultiplier;

    if (rpm > UINT16_MAX)
    {
        return UINT16_MAX;
    }
    return static_cast<uint16_t>(rpm);
}

esp_err_t EMC2302FanDriver::getStatus(FanStatus *status) const
{
    if (status == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    status->speed_percent = speed_percent_;
    status->rpm = getRPM();
    status->stalled = isStalled();
    status->present = isPresent();
    return ESP_OK;
}

bool EMC2302FanDriver::isStalled() const
{
    if (!running_ || speed_percent_ == 0U)
    {
        return false;
    }
    if (!isPresent())
    {
        return false;
    }

    uint8_t fail_status = 0U;
    if (readRegister(EMC2302Reg::FAN_DRIVE_FAIL_STATUS, &fail_status) == ESP_OK)
    {
        if (((fail_status >> channel_) & 0x01U) != 0U)
        {
            return true;
        }
    }

    return getRPM() < kStallRPMThreshold;
}

bool EMC2302FanDriver::isPresent() const
{
    if (!running_)
    {
        return false;
    }

    uint16_t raw_tach = 0U;
    if (readTachRaw(&raw_tach) != ESP_OK)
    {
        return false;
    }
    return !isOpenTachRaw(raw_tach);
}

// An unattached device fails with ESP_ERR_INVALID_STATE and no warning: no transfer
// was attempted.
esp_err_t EMC2302FanDriver::writeRegister(uint8_t reg, uint8_t value)
{
    const esp_err_t err = device_.write8(reg, value);
    if ((err != ESP_OK) && device_.isAttached())
    {
        ESP_LOGW(TAG, "Failed to write reg 0x%02X on %s: %s", reg, name_, esp_err_to_name(err));
    }
    return err;
}

esp_err_t EMC2302FanDriver::readRegister(uint8_t reg, uint8_t *value) const
{
    const esp_err_t err = device_.read8(reg, value);
    if ((err != ESP_OK) && device_.isAttached())
    {
        ESP_LOGW(TAG, "Failed to read reg 0x%02X on %s: %s", reg, name_, esp_err_to_name(err));
    }
    return err;
}

esp_err_t EMC2302FanDriver::readTachRaw(uint16_t *raw_tach) const
{
    if (raw_tach == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t high_reg = fanTachReg(channel_);
    uint8_t high = 0U;
    uint8_t low = 0U;

    esp_err_t err = readRegister(high_reg, &high);
    if (err != ESP_OK)
    {
        return err;
    }

    err = readRegister(static_cast<uint8_t>(high_reg + 1U), &low);
    if (err != ESP_OK)
    {
        return err;
    }

    *raw_tach = static_cast<uint16_t>((static_cast<uint16_t>(high) << 8U) | low);
    return ESP_OK;
}

esp_err_t EMC2302FanDriver::verifyChipId()
{
    uint8_t product_id = 0U;
    uint8_t manufacturer_id = 0U;

    esp_err_t err = readRegister(EMC2302Reg::PRODUCT_ID, &product_id);
    if (err != ESP_OK)
    {
        return err;
    }
    err = readRegister(EMC2302Reg::MANUFACTURER_ID, &manufacturer_id);
    if (err != ESP_OK)
    {
        return err;
    }

    ESP_LOGI(TAG, "EMC2302 ID: product=0x%02X manufacturer=0x%02X", product_id, manufacturer_id);

    if (product_id != EMC2302ID::PRODUCT_ID)
    {
        ESP_LOGE(TAG, "Unexpected EMC2302 product ID: 0x%02X", product_id);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (manufacturer_id != EMC2302ID::MANUFACTURER_ID)
    {
        ESP_LOGE(TAG, "Unexpected EMC2302 manufacturer ID: 0x%02X", manufacturer_id);
        return ESP_ERR_INVALID_RESPONSE;
    }

    return ESP_OK;
}

esp_err_t EMC2302FanDriver::configureControllerDefaults()
{
    // NerdQAxe-class boards use push-pull PWM outputs at ~19.53kHz and
    // direct manual duty control (5-edge tach sampling).
    esp_err_t err = writeRegister(EMC2302Reg::PWM_POLARITY, 0x00U);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister(EMC2302Reg::OUTPUT_CONFIG, kFanChannelMask);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister(EMC2302Reg::BASE_FREQ_F123, kBaseFreq19k53kHz);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister(fanConfig1Reg(0U), kFanConfig1Manual5Edge);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister(fanConfig1Reg(1U), kFanConfig1Manual5Edge);
    if (err != ESP_OK)
    {
        return err;
    }

    ESP_LOGI(TAG, "Configured EMC2302 defaults (push-pull PWM, 19.53kHz, manual mode)");
    return ESP_OK;
}

uint8_t EMC2302FanDriver::speedToDrive(uint8_t speed_percent) const
{
    if (speed_percent == 0U)
    {
        return 0U;
    }
    if (speed_percent >= 100U)
    {
        return 0xFFU;
    }

    return static_cast<uint8_t>((static_cast<uint32_t>(speed_percent) * 255U) / 100U);
}

} // namespace PMThermal

// ===================================================================
// Auto-registration with ThermalRegistry
// ===================================================================

#include "thermal/thermal_registry.h"
#include "esp_attr.h"
#include <array>
#include <optional>

static struct EMC2302Registrar
{
    EMC2302Registrar()
    {
        PMThermal::ThermalRegistry::instance().registerDriver(
            "emc2302",
            [](const BoardConfig::ThermalDeviceConfig &cfg) -> PMThermal::ThermalDeviceFacets
            {
                if (cfg.fan == nullptr)
                {
                    return {};
                }
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMThermal::EMC2302FanDriver>, 8U>
                    s_pool;
                for (auto &slot : s_pool)
                {
                    if (!slot.has_value())
                    {
                        slot.emplace(*cfg.fan);
                        PMThermal::EMC2302FanDriver *driver = &slot.value();
                        return {driver, nullptr, driver};
                    }
                }
                return {};
            });
    }
} emc2302_registrar;
