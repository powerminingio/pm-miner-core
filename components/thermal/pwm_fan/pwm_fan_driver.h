// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pwm_fan_driver.h
 * @brief GPIO-based PWM Fan Controller Driver
 *
 * Direct GPIO fan control using ESP32 LEDC for PWM generation and
 * PCNT for tachometer readback.  Compliant with the Intel 4-wire fan
 * specification (25 kHz PWM, 2 pulses per revolution).
 *
 * Key characteristics:
 *  - PWM frequency: 25 kHz (Intel spec, ±5%)
 *  - Duty resolution: 8-bit (256 steps, ~0.4% granularity)
 *  - Tachometer: supports up to 2 tachometer inputs for monitoring
 *    two fans driven from the same PWM signal.  When a tach_pin is
 *    GPIO_NUM_NC, that input is disabled.
 *  - All PWM fans share LEDC_TIMER_0; each fan uses a unique LEDC channel.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "thermal/fan_interface.h"
#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "freertos/timers.h"
#include <cstdint>

namespace PMThermal
{

/**
 * @brief GPIO-based PWM Fan Controller
 *
 * Implements IFanController for boards that drive fans directly from
 * an ESP32 GPIO pin rather than through an I2C fan-controller chip
 * (e.g. EMC2101).
 *
 * Uses the LEDC peripheral for 25 kHz PWM generation and the PCNT
 * (Pulse Counter) peripheral for tachometer readback.
 */
class PWMFanDriver : public PMCore::IComponent, public IFanController
{
  public:
    /**
     * @brief Construct PWM fan driver from board configuration
     *
     * @param fan_config Fan configuration (must have platform == "pwm")
     */
    explicit PWMFanDriver(const BoardConfig::FanConfig &fan_config);

    ~PWMFanDriver() override;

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
    // ---- Shared LEDC timer (initialized once for all PWM fans) ----
    static esp_err_t initSharedTimer();
    static bool s_timer_initialized_;

    // ---- Tachometer measurement (FreeRTOS software timer callback) ----
    static void tachTimerCallback(TimerHandle_t timer);
    void measureRPM();
    esp_err_t configurePCNT(uint8_t index, gpio_num_t pin);

    static constexpr uint8_t MAX_TACH_INPUTS = 2U;

    // ---- Configuration ----
    const char *name_;
    gpio_num_t pwm_pin_;
    gpio_num_t tach_pins_[MAX_TACH_INPUTS];
    ledc_channel_t ledc_channel_;
    uint8_t default_speed_;
    uint8_t tach_count_ = 0; ///< Number of active tachometer inputs

    // ---- PCNT handles (esp_driver_pcnt) — one per tach input ----
    pcnt_unit_handle_t pcnt_units_[MAX_TACH_INPUTS] = {nullptr, nullptr};
    pcnt_channel_handle_t pcnt_channels_[MAX_TACH_INPUTS] = {nullptr, nullptr};

    // ---- Tachometer periodic timer (shared for all tach inputs) ----
    TimerHandle_t tach_timer_ = nullptr;
    StaticTimer_t tach_timer_storage_ = {};

    // ---- Runtime state ----
    bool running_ = false;
    uint8_t speed_percent_ = 0;
    volatile uint16_t rpm_[MAX_TACH_INPUTS] = {0, 0}; ///< Per-fan RPM
    /// Whether this tach input has ever produced a pulse. A configured tach
    /// that has never counted anything means "no RPM signal", which is not
    /// the same as "fan stopped" -- see isStalled().
    volatile bool tach_seen_[MAX_TACH_INPUTS] = {false, false};
    uint32_t tach_rounds_ = 0U; ///< measureRPM() calls, for the one-shot warning
    int64_t last_tach_time_us_ = 0;

    // ---- Intel 4-wire fan spec constants ----
    static constexpr uint32_t PWM_FREQUENCY_HZ = 25000U; ///< 25 kHz
    static constexpr ledc_timer_t LEDC_TIMER_SEL = LEDC_TIMER_0;
    static constexpr ledc_mode_t LEDC_SPEED_MODE = LEDC_LOW_SPEED_MODE;
    static constexpr ledc_timer_bit_t LEDC_DUTY_RES = LEDC_TIMER_8_BIT; ///< 256 steps
    static constexpr uint32_t DUTY_MAX = 255U;                          ///< (2^8) - 1
    static constexpr uint32_t TACH_INTERVAL_MS = 1000U;                 ///< RPM window
    static constexpr uint32_t PULSES_PER_REV = 2U;                      ///< Intel spec
    static constexpr uint32_t TACH_GLITCH_FILTER_NS = 10000U;           ///< Reject short tach noise
    static constexpr uint16_t STALL_RPM_THRESHOLD = 100U;
    static constexpr int PCNT_HIGH_LIMIT = 30000; ///< Overflow guard
};

} // namespace PMThermal
