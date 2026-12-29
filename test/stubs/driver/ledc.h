// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF LEDC stub for PWM fan host tests
#pragma once

#include "esp_err.h"
#include <cstdint>

typedef int ledc_channel_t;
typedef int ledc_timer_t;
typedef int ledc_mode_t;
typedef int ledc_timer_bit_t;

static constexpr ledc_channel_t LEDC_CHANNEL_0 = 0;
static constexpr ledc_channel_t LEDC_CHANNEL_7 = 7;
static constexpr ledc_timer_t LEDC_TIMER_0 = 0;
static constexpr ledc_timer_t LEDC_TIMER_3 = 3;
static constexpr ledc_mode_t LEDC_LOW_SPEED_MODE = 0;
static constexpr ledc_timer_bit_t LEDC_TIMER_8_BIT = 8;
static constexpr int LEDC_AUTO_CLK = 0;

typedef struct
{
    int gpio_num;
    ledc_mode_t speed_mode;
    ledc_channel_t channel;
    ledc_timer_t timer_sel;
    uint32_t duty;
    uint32_t hpoint;
    struct
    {
        uint32_t output_invert : 1;
    } flags;
} ledc_channel_config_t;

typedef struct
{
    ledc_mode_t speed_mode;
    ledc_timer_bit_t duty_resolution;
    ledc_timer_t timer_num;
    uint32_t freq_hz;
    int clk_cfg;
} ledc_timer_config_t;

namespace test_stubs
{
namespace ledc
{

struct State
{
    uint32_t timer_config_calls = 0U;
    uint32_t channel_config_calls = 0U;
    ledc_timer_config_t last_timer_config = {};
    ledc_channel_config_t last_channel_config = {};
    uint32_t last_duty = 0U;
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    state() = {};
}

} // namespace ledc
} // namespace test_stubs

inline esp_err_t ledc_timer_config(const ledc_timer_config_t *config)
{
    auto &s = test_stubs::ledc::state();
    s.timer_config_calls++;
    if (config != nullptr)
    {
        s.last_timer_config = *config;
    }
    return ESP_OK;
}

inline esp_err_t ledc_channel_config(const ledc_channel_config_t *config)
{
    auto &s = test_stubs::ledc::state();
    s.channel_config_calls++;
    if (config != nullptr)
    {
        s.last_channel_config = *config;
    }
    return ESP_OK;
}

inline esp_err_t ledc_set_duty(ledc_mode_t, ledc_channel_t, uint32_t duty)
{
    auto &s = test_stubs::ledc::state();
    s.last_duty = duty;
    return ESP_OK;
}

inline esp_err_t ledc_update_duty(ledc_mode_t, ledc_channel_t)
{
    return ESP_OK;
}
