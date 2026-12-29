// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pwm_fan_driver.cpp
 * @brief GPIO-based PWM Fan Controller Driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "thermal/pwm_fan/pwm_fan_driver.h"
#include "pm_hal/gpio_manager.h"
#include "esp_log.h"
#include <algorithm>

static const char *TAG = "PWMFan";

namespace PMThermal
{

bool PWMFanDriver::s_timer_initialized_ = false;

// =========================================================================
// Construction / Destruction
// =========================================================================

PWMFanDriver::PWMFanDriver(const BoardConfig::FanConfig &fan_config)
    : name_(fan_config.name), pwm_pin_(fan_config.pwm_pin),
      tach_pins_{fan_config.tach_pin, fan_config.tach_pin_2},
      ledc_channel_(static_cast<ledc_channel_t>(fan_config.pwm_channel)),
      default_speed_(fan_config.default_speed)
{
    // Count active tachometer inputs
    tach_count_ = 0;
    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC)
        {
            ++tach_count_;
        }
    }
}

PWMFanDriver::~PWMFanDriver()
{
    if (running_)
    {
        stop();
    }

    if (tach_timer_ != nullptr)
    {
        (void)xTimerStop(tach_timer_, 0U);
        tach_timer_ = nullptr;
    }

    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (pcnt_channels_[i] != nullptr)
        {
            pcnt_del_channel(pcnt_channels_[i]);
            pcnt_channels_[i] = nullptr;
        }
        if (pcnt_units_[i] != nullptr)
        {
            pcnt_unit_stop(pcnt_units_[i]);
            pcnt_unit_disable(pcnt_units_[i]);
            pcnt_del_unit(pcnt_units_[i]);
            pcnt_units_[i] = nullptr;
        }
    }
}

// =========================================================================
// IComponent
// =========================================================================

const char *PWMFanDriver::getName() const
{
    return name_;
}

esp_err_t PWMFanDriver::initialize()
{
    ESP_LOGI(TAG, "Initializing PWM fan: %s (pwm=GPIO%d, tach1=GPIO%d, tach2=GPIO%d, ch=%u)", name_,
             static_cast<int>(pwm_pin_), static_cast<int>(tach_pins_[0]),
             static_cast<int>(tach_pins_[1]), static_cast<unsigned>(ledc_channel_));

    // ---- Allocate GPIO pins ----
    auto &gpio = PMHAL::GPIOManager::instance();

    esp_err_t err = gpio.allocate(pwm_pin_, PMHAL::GPIOUsage::PWM, name_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to allocate PWM pin GPIO%d: %s", static_cast<int>(pwm_pin_),
                 esp_err_to_name(err));
        return err;
    }

    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC)
        {
            err = gpio.allocate(tach_pins_[i], PMHAL::GPIOUsage::INPUT, name_);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to allocate tach pin %u GPIO%d: %s", static_cast<unsigned>(i),
                         static_cast<int>(tach_pins_[i]), esp_err_to_name(err));
                return err;
            }
        }
    }

    // ---- Configure shared LEDC timer (idempotent) ----
    err = initSharedTimer();
    if (err != ESP_OK)
    {
        return err;
    }

    // ---- Configure LEDC channel for this fan ----
    ledc_channel_config_t ch_cfg = {};
    ch_cfg.gpio_num = pwm_pin_;
    ch_cfg.speed_mode = LEDC_SPEED_MODE;
    ch_cfg.channel = ledc_channel_;
    ch_cfg.timer_sel = LEDC_TIMER_SEL;
    ch_cfg.duty = 0;
    ch_cfg.hpoint = 0;
    ch_cfg.flags.output_invert = 1; // Active-low: high duty → fan off

    err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "LEDC channel config failed: %s", esp_err_to_name(err));
        return err;
    }

    // ---- Configure PCNT for each tachometer input ----
    bool any_tach = false;
    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC)
        {
            err = configurePCNT(i, tach_pins_[i]);
            if (err != ESP_OK)
            {
                return err;
            }
            any_tach = true;
        }
    }

    // ---- Create periodic timer for RPM measurement (if any tach) ----
    if (any_tach)
    {
        tach_timer_ =
            xTimerCreateStatic(name_, pdMS_TO_TICKS(TACH_INTERVAL_MS), pdTRUE, this,
                               &PWMFanDriver::tachTimerCallback, &tach_timer_storage_);
        if (tach_timer_ == nullptr)
        {
            ESP_LOGE(TAG, "Tach timer creation failed");
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG, "PWM fan initialized: %s (%u tach inputs)", name_, tach_count_);
    return ESP_OK;
}

esp_err_t PWMFanDriver::start()
{
    // Apply default fan speed
    esp_err_t err = setSpeed(default_speed_);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set default speed: %s", esp_err_to_name(err));
    }

    // Start tachometer measurement timer
    if (tach_timer_ != nullptr)
    {
        last_tach_time_us_ = esp_timer_get_time();
        if (xTimerStart(tach_timer_, 0U) != pdPASS)
        {
            ESP_LOGW(TAG, "Tach timer start failed");
        }
    }

    running_ = true;
    ESP_LOGI(TAG, "PWM fan started: %s (speed=%u%%)", name_, default_speed_);
    return ESP_OK;
}

esp_err_t PWMFanDriver::stop()
{
    ESP_LOGI(TAG, "Stopping PWM fan: %s", name_);

    // Stop tach timer first
    if (tach_timer_ != nullptr)
    {
        (void)xTimerStop(tach_timer_, 0U);
    }

    // Set fan to maximum speed for safety (keep cooling during shutdown)
    setSpeed(100U);

    running_ = false;
    return ESP_OK;
}

bool PWMFanDriver::isRunning() const
{
    return running_;
}

// =========================================================================
// IFanController
// =========================================================================

esp_err_t PWMFanDriver::setSpeed(uint8_t speed_percent)
{
    if (speed_percent > 100U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // Convert percentage to LEDC duty: 0% → 0, 100% → DUTY_MAX
    uint32_t duty = (static_cast<uint32_t>(speed_percent) * DUTY_MAX) / 100U;

    esp_err_t err = ledc_set_duty(LEDC_SPEED_MODE, ledc_channel_, duty);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "LEDC set duty failed: %s", esp_err_to_name(err));
        return err;
    }

    err = ledc_update_duty(LEDC_SPEED_MODE, ledc_channel_);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "LEDC update duty failed: %s", esp_err_to_name(err));
        return err;
    }

    speed_percent_ = speed_percent;
    return ESP_OK;
}

uint8_t PWMFanDriver::getSpeed() const
{
    return speed_percent_;
}

uint16_t PWMFanDriver::getRPM() const
{
    if (tach_count_ == 0U)
    {
        return 0;
    }
    // Return minimum RPM across all active tach inputs (conservative for thermal safety)
    uint16_t min_rpm = UINT16_MAX;
    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC)
        {
            min_rpm = std::min(min_rpm, static_cast<uint16_t>(rpm_[i]));
        }
    }
    return (min_rpm == UINT16_MAX) ? 0U : min_rpm;
}

esp_err_t PWMFanDriver::getStatus(FanStatus *status) const
{
    if (status == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    status->speed_percent = speed_percent_;
    status->rpm = getRPM();
    status->stalled = isStalled();
    status->present = isPresent();
    status->has_tach = (tach_pins_[0] != GPIO_NUM_NC) || (tach_pins_[1] != GPIO_NUM_NC);
    return ESP_OK;
}

bool PWMFanDriver::isStalled() const
{
    if (!running_ || speed_percent_ == 0U)
    {
        return false;
    }
    // Stalled if any tach input that has EVER produced a pulse now reads stopped.
    // A tach that has never counted anything is an absent or unwired sense line,
    // not a stalled fan: reporting a stall there leaves the flag asserted for the
    // life of the board (as it did on pm_bitcube, where the fan is audibly
    // spinning and responds to PWM while the tach counts nothing), which trains
    // everyone to ignore a flag that is supposed to mean something.
    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC && tach_seen_[i] &&
            rpm_[i] < STALL_RPM_THRESHOLD)
        {
            return true;
        }
    }
    return false;
}

bool PWMFanDriver::isPresent() const
{
    if (!running_)
    {
        return false;
    }
    if (tach_count_ == 0U)
    {
        return true; // Assume present when no tachometer
    }
    // Present if at least one active tach shows the fan is running (or speed is 0)
    if (speed_percent_ == 0U)
    {
        return true;
    }
    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (tach_pins_[i] != GPIO_NUM_NC && rpm_[i] > 0U)
        {
            return true;
        }
    }
    return false;
}

// =========================================================================
// Private — LEDC shared timer
// =========================================================================

esp_err_t PWMFanDriver::initSharedTimer()
{
    if (s_timer_initialized_)
    {
        return ESP_OK;
    }

    ledc_timer_config_t timer_cfg = {};
    timer_cfg.speed_mode = LEDC_SPEED_MODE;
    timer_cfg.duty_resolution = LEDC_DUTY_RES;
    timer_cfg.timer_num = LEDC_TIMER_SEL;
    timer_cfg.freq_hz = PWM_FREQUENCY_HZ;
    timer_cfg.clk_cfg = LEDC_AUTO_CLK;

    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "LEDC timer config failed: %s", esp_err_to_name(err));
        return err;
    }

    s_timer_initialized_ = true;
    ESP_LOGI(TAG, "LEDC timer configured: %lu Hz, %u-bit",
             static_cast<unsigned long>(PWM_FREQUENCY_HZ), static_cast<unsigned>(LEDC_DUTY_RES));
    return ESP_OK;
}

// =========================================================================
// Private — PCNT tachometer
// =========================================================================

esp_err_t PWMFanDriver::configurePCNT(uint8_t index, gpio_num_t pin)
{
    // Create PCNT unit
    pcnt_unit_config_t unit_cfg = {};
    unit_cfg.low_limit = -1;
    unit_cfg.high_limit = PCNT_HIGH_LIMIT;

    esp_err_t err = pcnt_new_unit(&unit_cfg, &pcnt_units_[index]);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT unit[%u] creation failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    // Create PCNT channel on tach pin
    pcnt_chan_config_t chan_cfg = {};
    chan_cfg.edge_gpio_num = pin;
    chan_cfg.level_gpio_num = -1;

    err = pcnt_new_channel(pcnt_units_[index], &chan_cfg, &pcnt_channels_[index]);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT channel[%u] creation failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    err = gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Tach GPIO%d pull-up config failed: %s", static_cast<int>(pin),
                 esp_err_to_name(err));
        return err;
    }

    pcnt_glitch_filter_config_t filter_cfg = {};
    filter_cfg.max_glitch_ns = TACH_GLITCH_FILTER_NS;
    err = pcnt_unit_set_glitch_filter(pcnt_units_[index], &filter_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT tachometer[%u] glitch filter config failed: %s",
                 static_cast<unsigned>(index), esp_err_to_name(err));
        return err;
    }

    // Count rising edges, ignore falling edges
    err = pcnt_channel_set_edge_action(pcnt_channels_[index], PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                       PCNT_CHANNEL_EDGE_ACTION_HOLD);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT edge action[%u] config failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    err = pcnt_channel_set_level_action(pcnt_channels_[index], PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                        PCNT_CHANNEL_LEVEL_ACTION_KEEP);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT level action[%u] config failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    // Enable and start PCNT
    err = pcnt_unit_enable(pcnt_units_[index]);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT enable[%u] failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    err = pcnt_unit_clear_count(pcnt_units_[index]);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT clear[%u] failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    err = pcnt_unit_start(pcnt_units_[index]);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "PCNT start[%u] failed: %s", static_cast<unsigned>(index),
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "PCNT tachometer[%u] configured on GPIO%d (pull-up, filter=%lu ns)",
             static_cast<unsigned>(index), static_cast<int>(pin),
             static_cast<unsigned long>(TACH_GLITCH_FILTER_NS));
    return ESP_OK;
}

void PWMFanDriver::tachTimerCallback(TimerHandle_t timer)
{
    auto *self = static_cast<PWMFanDriver *>(pvTimerGetTimerID(timer));
    self->measureRPM();
}

void PWMFanDriver::measureRPM()
{
    tach_rounds_++;
    int64_t now_us = esp_timer_get_time();
    int64_t elapsed_us = now_us - last_tach_time_us_;
    last_tach_time_us_ = now_us;

    for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
    {
        if (pcnt_units_[i] == nullptr)
        {
            continue;
        }

        int pulse_count = 0;
        pcnt_unit_get_count(pcnt_units_[i], &pulse_count);
        pcnt_unit_clear_count(pcnt_units_[i]);

        if (elapsed_us <= 0 || pulse_count <= 0)
        {
            rpm_[i] = 0;
            continue;
        }
        tach_seen_[i] = true;

        // RPM = (pulse_count / PULSES_PER_REV) * (60,000,000 / elapsed_us)
        uint64_t rpm_calc = (static_cast<uint64_t>(pulse_count) * 60000000ULL) /
                            (PULSES_PER_REV * static_cast<uint64_t>(elapsed_us));

        rpm_[i] = (rpm_calc > UINT16_MAX) ? UINT16_MAX : static_cast<uint16_t>(rpm_calc);
    }

    if (tach_rounds_ == 10U && tach_count_ > 0U)
    {
        bool any_seen = false;
        for (uint8_t i = 0; i < MAX_TACH_INPUTS; ++i)
        {
            any_seen = any_seen || tach_seen_[i];
        }
        if (!any_seen)
        {
            ESP_LOGW(TAG,
                     "%s: no tachometer pulses after %lu measurement windows at %u%% "
                     "duty -- RPM is unavailable, not zero. Check the tach wire before "
                     "the GPIO.",
                     name_, static_cast<unsigned long>(tach_rounds_),
                     static_cast<unsigned>(speed_percent_));
        }
    }
}

} // namespace PMThermal

// ===================================================================
// Auto-registration with ThermalRegistry
// ===================================================================

#include "thermal/thermal_registry.h"
#include "esp_attr.h"
#include <array>
#include <optional>

static struct PwmFanRegistrar
{
    PwmFanRegistrar()
    {
        PMThermal::ThermalRegistry::instance().registerDriver(
            "pwm",
            [](const BoardConfig::ThermalDeviceConfig &cfg) -> PMThermal::ThermalDeviceFacets
            {
                if (cfg.fan == nullptr)
                {
                    return {};
                }
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMThermal::PWMFanDriver>, 8U>
                    s_pool;
                for (auto &slot : s_pool)
                {
                    if (!slot.has_value())
                    {
                        slot.emplace(*cfg.fan);
                        PMThermal::PWMFanDriver *driver = &slot.value();
                        return {driver, nullptr, driver};
                    }
                }
                return {};
            });
    }
} pwm_fan_registrar;
