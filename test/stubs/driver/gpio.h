// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF gpio.h stub for host tests
#pragma once

#include "esp_err.h"
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

typedef int gpio_num_t;
typedef int gpio_mode_t;
typedef int gpio_pullup_t;
typedef int gpio_pulldown_t;
typedef int gpio_pull_mode_t;
typedef int gpio_int_type_t;
typedef int gpio_drive_cap_t;

static constexpr gpio_num_t GPIO_NUM_NC = -1;

// ESP32-S3 pin map (every board is an S3): GPIO 0-21 and 26-48 exist; 22-25 do not.
// Every existing pin can drive an output, as SOC_GPIO_VALID_OUTPUT_GPIO_MASK says.
#define GPIO_IS_VALID_GPIO(pin) \
    (((pin) >= 0) && ((pin) <= 48) && (((pin) < 22) || ((pin) > 25)))
#define GPIO_IS_VALID_OUTPUT_GPIO(pin) GPIO_IS_VALID_GPIO(pin)

static constexpr gpio_mode_t GPIO_MODE_INPUT = 0;
static constexpr gpio_mode_t GPIO_MODE_OUTPUT = 1;
static constexpr gpio_mode_t GPIO_MODE_INPUT_OUTPUT = 2;
static constexpr gpio_mode_t GPIO_MODE_OUTPUT_OD = 3;

static constexpr gpio_pullup_t GPIO_PULLUP_ENABLE = 1;
static constexpr gpio_pullup_t GPIO_PULLUP_DISABLE = 0;
static constexpr gpio_pulldown_t GPIO_PULLDOWN_ENABLE = 1;
static constexpr gpio_pulldown_t GPIO_PULLDOWN_DISABLE = 0;
static constexpr gpio_pull_mode_t GPIO_PULLUP_ONLY = 1;
static constexpr gpio_pull_mode_t GPIO_PULLDOWN_ONLY = 2;
static constexpr gpio_pull_mode_t GPIO_PULLUP_PULLDOWN = 3;
static constexpr gpio_pull_mode_t GPIO_FLOATING = 4;
static constexpr gpio_int_type_t GPIO_INTR_POSEDGE = 1;
static constexpr gpio_int_type_t GPIO_INTR_NEGEDGE = 2;
static constexpr gpio_int_type_t GPIO_INTR_DISABLE = 0;
static constexpr gpio_drive_cap_t GPIO_DRIVE_CAP_3 = 3;

typedef void (*gpio_isr_t)(void *);

typedef struct
{
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    gpio_pullup_t pull_up_en;
    gpio_pulldown_t pull_down_en;
    gpio_int_type_t intr_type;
} gpio_config_t;

namespace test_stubs
{
namespace gpio
{

struct State
{
    std::vector<gpio_config_t> configs;
    std::vector<std::pair<gpio_num_t, uint32_t>> set_levels;
    std::vector<gpio_num_t> reset_pins;
    std::vector<std::pair<gpio_num_t, gpio_mode_t>> set_directions;
    std::vector<std::pair<gpio_num_t, gpio_drive_cap_t>> set_drive_caps;
    std::vector<std::pair<gpio_num_t, gpio_pull_mode_t>> set_pull_modes;
    struct IsrHandler
    {
        gpio_num_t pin;
        gpio_isr_t handler;
        void *args;
    };
    std::vector<IsrHandler> isr_handlers;
    std::vector<gpio_num_t> intr_enabled;
    std::vector<gpio_num_t> intr_disabled;
    std::vector<gpio_num_t> isr_removed;
    std::vector<int> isr_service_flags;
    std::deque<esp_err_t> config_results;
    std::deque<esp_err_t> set_pull_mode_results;
    std::deque<int> get_level_results;
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    State &s = state();
    s.configs.clear();
    s.set_levels.clear();
    s.reset_pins.clear();
    s.set_directions.clear();
    s.set_drive_caps.clear();
    s.set_pull_modes.clear();
    s.isr_handlers.clear();
    s.intr_enabled.clear();
    s.intr_disabled.clear();
    s.isr_removed.clear();
    s.isr_service_flags.clear();
    s.config_results.clear();
    s.set_pull_mode_results.clear();
    s.get_level_results.clear();
}

inline void queueConfigResult(esp_err_t err)
{
    state().config_results.push_back(err);
}

inline void queueSetPullModeResult(esp_err_t err)
{
    state().set_pull_mode_results.push_back(err);
}

inline void queueGetLevelResult(int level)
{
    state().get_level_results.push_back(level);
}

inline void triggerIsr(gpio_num_t pin)
{
    State &s = state();
    for (const auto &entry : s.isr_handlers)
    {
        if (entry.pin == pin && entry.handler != nullptr)
        {
            entry.handler(entry.args);
        }
    }
}

} // namespace gpio
} // namespace test_stubs

inline esp_err_t gpio_config(const gpio_config_t *cfg)
{
    if (cfg == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.configs.push_back(*cfg);
    if (!s.config_results.empty())
    {
        esp_err_t err = s.config_results.front();
        s.config_results.pop_front();
        return err;
    }
    return ESP_OK;
}

inline esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level)
{
    // ESP-IDF rejects a pin that cannot drive an output (GPIO_NUM_NC included).
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin))
    {
        return ESP_ERR_INVALID_ARG;
    }
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.set_levels.push_back({pin, level});
    return ESP_OK;
}

inline esp_err_t gpio_reset_pin(gpio_num_t pin)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.reset_pins.push_back(pin);
    return ESP_OK;
}

inline esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.set_directions.push_back({pin, mode});
    return ESP_OK;
}

inline esp_err_t gpio_set_drive_capability(gpio_num_t pin, gpio_drive_cap_t strength)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.set_drive_caps.push_back({pin, strength});
    return ESP_OK;
}

inline esp_err_t gpio_set_pull_mode(gpio_num_t pin, gpio_pull_mode_t pull_mode)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.set_pull_modes.push_back({pin, pull_mode});
    if (!s.set_pull_mode_results.empty())
    {
        esp_err_t err = s.set_pull_mode_results.front();
        s.set_pull_mode_results.pop_front();
        return err;
    }
    return ESP_OK;
}

inline int gpio_get_level(gpio_num_t pin)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    if (!s.get_level_results.empty())
    {
        int val = s.get_level_results.front();
        s.get_level_results.pop_front();
        return val;
    }

    for (auto it = s.set_levels.rbegin(); it != s.set_levels.rend(); ++it)
    {
        if (it->first == pin)
        {
            return static_cast<int>(it->second);
        }
    }
    return 0;
}

inline esp_err_t gpio_install_isr_service(int intr_alloc_flags)
{
    // Recorded so a test can check the AGENTS.md zero-flag-mask rule at runtime.
    test_stubs::gpio::state().isr_service_flags.push_back(intr_alloc_flags);
    return ESP_OK;
}

inline esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t handler, void *args)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.isr_handlers.push_back({pin, handler, args});
    return ESP_OK;
}

inline esp_err_t gpio_isr_handler_remove(gpio_num_t pin)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.isr_removed.push_back(pin);
    return ESP_OK;
}

inline esp_err_t gpio_intr_enable(gpio_num_t pin)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.intr_enabled.push_back(pin);
    return ESP_OK;
}

inline esp_err_t gpio_intr_disable(gpio_num_t pin)
{
    test_stubs::gpio::State &s = test_stubs::gpio::state();
    s.intr_disabled.push_back(pin);
    return ESP_OK;
}
