// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file dcs_panel.h
 * @brief What drivers of MIPI DCS panels share: the opcodes, the reset pulse, the
 * address-window bytes and the LEDC backlight
 *
 * Bus transfer, the init sequences and orientation stay in each driver.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstddef>
#include <cstdint>

namespace PMDisplay
{

/** The MIPI DCS commands both controllers implement. */
namespace DcsCmd
{
static constexpr uint8_t SWRESET = 0x01U;
static constexpr uint8_t SLPOUT = 0x11U;
static constexpr uint8_t NORON = 0x13U;
static constexpr uint8_t INVOFF = 0x20U;
static constexpr uint8_t INVON = 0x21U;
static constexpr uint8_t DISPOFF = 0x28U;
static constexpr uint8_t DISPON = 0x29U;
static constexpr uint8_t CASET = 0x2AU;
static constexpr uint8_t RASET = 0x2BU;
static constexpr uint8_t RAMWR = 0x2CU;
static constexpr uint8_t MADCTL = 0x36U;
static constexpr uint8_t COLMOD = 0x3AU;
} // namespace DcsCmd

/// The backlight PWM: its own LEDC timer and channel, 8-bit duty (the contrast byte as is), 5 kHz.
static constexpr ledc_mode_t DCS_BACKLIGHT_LEDC_MODE = LEDC_LOW_SPEED_MODE;
static constexpr ledc_timer_t DCS_BACKLIGHT_LEDC_TIMER = LEDC_TIMER_3;
static constexpr ledc_channel_t DCS_BACKLIGHT_LEDC_CHANNEL = LEDC_CHANNEL_7;
static constexpr ledc_timer_bit_t DCS_BACKLIGHT_LEDC_RESOLUTION = LEDC_TIMER_8_BIT;
static constexpr uint32_t DCS_BACKLIGHT_LEDC_FREQ_HZ = 5000U;

/**
 * @brief One command of a panel's init sequence
 *
 * The opcode, up to three parameter bytes, the wait after it, and the controller
 * variants that send it (bit n set: variant n does).
 */
struct DcsInitStep
{
    uint8_t cmd;
    uint8_t data[3];
    uint8_t len;
    uint16_t delay_ms;
    uint8_t variants;
};

/// DcsInitStep::variants for a step every variant sends.
static constexpr uint8_t DCS_ALL_VARIANTS = 0xFFU;

/**
 * @brief Send the steps variant_bit takes, in order, each followed by its wait
 *
 * write(cmd, data, len) is the driver's command-plus-parameters write (len 0: the
 * command alone). Stops at the first error and returns it.
 */
template <size_t N, typename Write>
esp_err_t dcsWriteInitSteps(const DcsInitStep (&steps)[N], uint8_t variant_bit, Write write)
{
    for (const DcsInitStep &step : steps)
    {
        if ((step.variants & variant_bit) == 0U)
        {
            continue;
        }
        const esp_err_t err = write(step.cmd, step.data, static_cast<size_t>(step.len));
        if (err != ESP_OK)
        {
            return err;
        }
        if (step.delay_ms > 0U)
        {
            vTaskDelay(pdMS_TO_TICKS(step.delay_ms));
        }
    }
    return ESP_OK;
}

/** Hardware reset: high 5 ms, low 10 ms, high, then 120 ms for the controller to come up. */
inline esp_err_t dcsResetPanel(gpio_num_t reset_pin)
{
    if (reset_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }
    (void)gpio_set_level(reset_pin, 1U);
    vTaskDelay(pdMS_TO_TICKS(5));
    (void)gpio_set_level(reset_pin, 0U);
    vTaskDelay(pdMS_TO_TICKS(10));
    (void)gpio_set_level(reset_pin, 1U);
    vTaskDelay(pdMS_TO_TICKS(120));
    return ESP_OK;
}

/** CASET and RASET parameters: start and end column/row, big-endian, panel offset applied. */
struct DcsAddressWindow
{
    uint8_t columns[4];
    uint8_t rows[4];
};

inline DcsAddressWindow dcsAddressWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t x_offset,
                                         uint16_t y_offset)
{
    const uint16_t x0 = static_cast<uint16_t>(x + x_offset);
    const uint16_t y0 = static_cast<uint16_t>(y + y_offset);
    const uint16_t x1 = static_cast<uint16_t>(x0 + w - 1U);
    const uint16_t y1 = static_cast<uint16_t>(y0 + h - 1U);
    return DcsAddressWindow{
        {static_cast<uint8_t>(x0 >> 8), static_cast<uint8_t>(x0 & 0xFFU), static_cast<uint8_t>(x1 >> 8),
         static_cast<uint8_t>(x1 & 0xFFU)},
        {static_cast<uint8_t>(y0 >> 8), static_cast<uint8_t>(y0 & 0xFFU), static_cast<uint8_t>(y1 >> 8),
         static_cast<uint8_t>(y1 & 0xFFU)}};
}

/**
 * @brief Put the backlight pin on the LEDC PWM; *out_pwm_enabled says whether it worked
 *
 * No pin: nothing to do. A failed timer or channel leaves the pin a plain GPIO
 * (dcsApplyBacklightLevel then switches it on or off).
 */
inline esp_err_t dcsConfigureBacklightPwm(gpio_num_t backlight_pin, bool *out_pwm_enabled)
{
    if (backlight_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    ledc_timer_config_t timer_cfg = {};
    timer_cfg.speed_mode = DCS_BACKLIGHT_LEDC_MODE;
    timer_cfg.timer_num = DCS_BACKLIGHT_LEDC_TIMER;
    timer_cfg.duty_resolution = DCS_BACKLIGHT_LEDC_RESOLUTION;
    timer_cfg.freq_hz = DCS_BACKLIGHT_LEDC_FREQ_HZ;
    timer_cfg.clk_cfg = LEDC_AUTO_CLK;

    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK)
    {
        *out_pwm_enabled = false;
        return err;
    }

    ledc_channel_config_t channel_cfg = {};
    channel_cfg.gpio_num = static_cast<int>(backlight_pin);
    channel_cfg.speed_mode = DCS_BACKLIGHT_LEDC_MODE;
    channel_cfg.channel = DCS_BACKLIGHT_LEDC_CHANNEL;
    channel_cfg.timer_sel = DCS_BACKLIGHT_LEDC_TIMER;
    channel_cfg.duty = 0U;
    channel_cfg.hpoint = 0U;

    err = ledc_channel_config(&channel_cfg);
    if (err != ESP_OK)
    {
        *out_pwm_enabled = false;
        return err;
    }

    *out_pwm_enabled = true;
    return ESP_OK;
}

/** Backlight level 0..255: the PWM duty, or on/off when the pin is a plain GPIO. */
inline esp_err_t dcsApplyBacklightLevel(gpio_num_t backlight_pin, bool pwm_enabled, uint8_t level)
{
    if (backlight_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    if (pwm_enabled)
    {
        const esp_err_t err =
            ledc_set_duty(DCS_BACKLIGHT_LEDC_MODE, DCS_BACKLIGHT_LEDC_CHANNEL, static_cast<uint32_t>(level));
        if (err != ESP_OK)
        {
            return err;
        }
        return ledc_update_duty(DCS_BACKLIGHT_LEDC_MODE, DCS_BACKLIGHT_LEDC_CHANNEL);
    }

    return gpio_set_level(backlight_pin, (level > 0U) ? 1U : 0U);
}

} // namespace PMDisplay
