// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gpio_button_input_device.cpp
 * @brief GPIO button input device for physical UI input path
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ui_devices/input/gpio_button/gpio_button_input_device.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace
{

static const char *TAG = "GPIOButtonInput";
static constexpr uint32_t GPIO_BUTTON_DEFAULT_DEBOUNCE_MS = 30U;
static constexpr uint32_t GPIO_BUTTON_DEFAULT_POLL_INTERVAL_MS = 20U;
static constexpr uint32_t GPIO_BUTTON_DEFAULT_LONG_PRESS_MS = 3000U;
static constexpr uint32_t GPIO_BUTTON_DEFAULT_EXTRA_LONG_PRESS_MS = 10000U;
static constexpr uint32_t kGpioButtonTaskStackBytes = 3072U;
static constexpr UBaseType_t GPIO_BUTTON_TASK_PRIORITY = 2U;

} // namespace

namespace PMDisplayUI
{

const char *GpioButtonInputDevice::pressTypeName(PressType press_type)
{
    if (press_type == PressType::ExtraLong)
    {
        return "extra_long";
    }
    if (press_type == PressType::Long)
    {
        return "long";
    }
    return "short";
}

GpioButtonInputDevice::Config GpioButtonInputDevice::configFromBoard(
    const BoardConfig::PhysicalUiInputConfig &board_cfg, PressHandler press_handler,
    void *press_handler_context)
{
    Config cfg = {};
    cfg.name = board_cfg.name;
    cfg.pin = board_cfg.pin;
    cfg.active_low = board_cfg.active_low;
    cfg.pull_up = board_cfg.pull_up;
    cfg.pull_down = board_cfg.pull_down;
    cfg.debounce_ms = board_cfg.debounce_ms;
    cfg.poll_interval_ms = board_cfg.poll_interval_ms;
    cfg.long_press_ms = board_cfg.long_press_ms;
    cfg.extra_long_press_ms = board_cfg.extra_long_press_ms;
    cfg.press_handler = press_handler;
    cfg.press_handler_context = press_handler_context;
    return cfg;
}

GpioButtonInputDevice::GpioButtonInputDevice()
{
    config_.name = component_name_;
    config_.pin = GPIO_NUM_NC;
    config_.active_low = true;
    config_.pull_up = true;
    config_.pull_down = false;
    config_.debounce_ms = GPIO_BUTTON_DEFAULT_DEBOUNCE_MS;
    config_.poll_interval_ms = GPIO_BUTTON_DEFAULT_POLL_INTERVAL_MS;
    config_.long_press_ms = GPIO_BUTTON_DEFAULT_LONG_PRESS_MS;
    config_.extra_long_press_ms = GPIO_BUTTON_DEFAULT_EXTRA_LONG_PRESS_MS;
    config_.press_handler = nullptr;
    config_.press_handler_context = nullptr;
}

esp_err_t GpioButtonInputDevice::configure(const Config &config)
{
    if (running_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (config.name == nullptr || config.name[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (config.pin == GPIO_NUM_NC || !GPIO_IS_VALID_GPIO(config.pin))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (config.pull_up && config.pull_down)
    {
        return ESP_ERR_INVALID_ARG;
    }

    config_ = config;
    if (config_.debounce_ms == 0U)
    {
        config_.debounce_ms = GPIO_BUTTON_DEFAULT_DEBOUNCE_MS;
    }
    if (config_.poll_interval_ms == 0U)
    {
        config_.poll_interval_ms = GPIO_BUTTON_DEFAULT_POLL_INTERVAL_MS;
    }
    if (config_.long_press_ms == 0U)
    {
        config_.long_press_ms = GPIO_BUTTON_DEFAULT_LONG_PRESS_MS;
    }
    if (config_.extra_long_press_ms == 0U)
    {
        config_.extra_long_press_ms = GPIO_BUTTON_DEFAULT_EXTRA_LONG_PRESS_MS;
    }
    if (config_.extra_long_press_ms <= config_.long_press_ms)
    {
        return ESP_ERR_INVALID_ARG;
    }

    component_name_ = config_.name;
    configured_ = true;
    initialized_ = false;
    return ESP_OK;
}

esp_err_t GpioButtonInputDevice::initialize()
{
    if (!configured_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (initialized_)
    {
        return ESP_OK;
    }

    gpio_config_t button_cfg = {};
    button_cfg.intr_type = GPIO_INTR_DISABLE;
    button_cfg.mode = GPIO_MODE_INPUT;
    button_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.pin));
    button_cfg.pull_up_en = config_.pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
    button_cfg.pull_down_en = config_.pull_down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;

    esp_err_t err = gpio_config(&button_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "GPIO config failed for %s (pin %d): %s", component_name_,
                 static_cast<int>(config_.pin), esp_err_to_name(err));
        return err;
    }

    const bool raw_pressed = readRawPressed();
    stable_pressed_ = raw_pressed;
    candidate_pressed_ = raw_pressed;
    candidate_started_ms_ = static_cast<uint64_t>(esp_timer_get_time()) / 1000U;
    press_started_ms_ = raw_pressed ? candidate_started_ms_ : 0U;

    initialized_ = true;
    ESP_LOGI(TAG, "Initialized %s on pin %d (active_low=%d)", component_name_,
             static_cast<int>(config_.pin), config_.active_low ? 1 : 0);
    return ESP_OK;
}

esp_err_t GpioButtonInputDevice::start()
{
    if (running_)
    {
        return ESP_OK;
    }

    if (!initialized_)
    {
        esp_err_t init_err = initialize();
        if (init_err != ESP_OK)
        {
            return init_err;
        }
    }

    stop_requested_ = false;
    esp_err_t task_err = ESP_OK;
    task_handle_ = PMHelpers::createTaskWithDomain(
        pollTask, component_name_, kGpioButtonTaskStackBytes, this, GPIO_BUTTON_TASK_PRIORITY,
        PMHelpers::TaskMemoryDomain::Ui, &task_err);
    if (task_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create input task for %s", component_name_);
        return task_err;
    }

    running_ = true;
    ESP_LOGI(TAG, "Started %s", component_name_);
    return ESP_OK;
}

esp_err_t GpioButtonInputDevice::stop()
{
    if (running_)
    {
        stop_requested_ = true;
        TaskHandle_t task_snapshot = task_handle_;
        if (task_snapshot != nullptr)
        {
            for (int i = 0; i < 20; i++)
            {
                if (task_handle_ == nullptr)
                {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
            }

            if (task_handle_ != nullptr)
            {
                ESP_LOGW(TAG, "Input task for %s did not exit cleanly, deleting", component_name_);
                task_handle_ = nullptr;
                PMHelpers::deleteTaskWithDomain(task_snapshot);
            }
        }

        running_ = false;
        ESP_LOGI(TAG, "Stopped %s", component_name_);
    }
    return ESP_OK;
}

void GpioButtonInputDevice::pollTask(void *arg)
{
    auto *self = static_cast<GpioButtonInputDevice *>(arg);
    while (!self->stop_requested_)
    {
        self->runPollLoop();
        vTaskDelay(pdMS_TO_TICKS(self->config_.poll_interval_ms));
    }

    self->running_ = false;
    self->task_handle_ = nullptr;
    PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
}

void GpioButtonInputDevice::runPollLoop()
{
    const bool raw_pressed = readRawPressed();
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time()) / 1000U;
    applyDebounceSample(raw_pressed, now_ms);
    if (stable_pressed_)
    {
        evaluateHoldThreshold(now_ms);
    }
}

bool GpioButtonInputDevice::readRawPressed() const
{
    const int level = gpio_get_level(config_.pin);
    const bool level_high = (level != 0);
    return config_.active_low ? !level_high : level_high;
}

void GpioButtonInputDevice::applyDebounceSample(bool raw_pressed, uint64_t now_ms)
{
    if (raw_pressed != candidate_pressed_)
    {
        candidate_pressed_ = raw_pressed;
        candidate_started_ms_ = now_ms;
        return;
    }

    if (raw_pressed == stable_pressed_)
    {
        return;
    }

    const uint64_t elapsed_ms = now_ms - candidate_started_ms_;
    if (elapsed_ms < static_cast<uint64_t>(config_.debounce_ms))
    {
        return;
    }

    stable_pressed_ = raw_pressed;
    handleStableStateChange(stable_pressed_, now_ms);
}

void GpioButtonInputDevice::handleStableStateChange(bool stable_pressed, uint64_t now_ms)
{
    if (stable_pressed)
    {
        press_started_ms_ = now_ms;
        extra_long_dispatched_ = false;
        ESP_LOGI(TAG, "%s pressed", component_name_);
        return;
    }

    uint64_t held_ms = 0U;
    if (press_started_ms_ > 0U && now_ms >= press_started_ms_)
    {
        held_ms = now_ms - press_started_ms_;
    }
    press_started_ms_ = 0U;

    if (extra_long_dispatched_)
    {
        ESP_LOGI(TAG, "%s released after %lu ms (extra_long already dispatched)",
                 component_name_, static_cast<unsigned long>(held_ms));
        extra_long_dispatched_ = false;
        return;
    }

    PressType press_type = PressType::Short;
    if (held_ms >= static_cast<uint64_t>(config_.extra_long_press_ms))
    {
        press_type = PressType::ExtraLong;
    }
    else if (held_ms >= static_cast<uint64_t>(config_.long_press_ms))
    {
        press_type = PressType::Long;
    }

    ESP_LOGI(TAG, "%s released after %lu ms (%s press)", component_name_,
             static_cast<unsigned long>(held_ms), pressTypeName(press_type));

    uint32_t held_ms_u32 = UINT32_MAX;
    if (held_ms <= static_cast<uint64_t>(UINT32_MAX))
    {
        held_ms_u32 = static_cast<uint32_t>(held_ms);
    }
    dispatchPress(press_type, held_ms_u32);
}

void GpioButtonInputDevice::evaluateHoldThreshold(uint64_t now_ms)
{
    if ((config_.press_handler == nullptr) || (press_started_ms_ == 0U) || extra_long_dispatched_)
    {
        return;
    }

    if (now_ms < press_started_ms_)
    {
        return;
    }

    const uint64_t held_ms = now_ms - press_started_ms_;
    if (held_ms < static_cast<uint64_t>(config_.extra_long_press_ms))
    {
        return;
    }

    uint32_t held_ms_u32 = UINT32_MAX;
    if (held_ms <= static_cast<uint64_t>(UINT32_MAX))
    {
        held_ms_u32 = static_cast<uint32_t>(held_ms);
    }

    ESP_LOGI(TAG, "%s held for %lu ms (%s press)", component_name_,
             static_cast<unsigned long>(held_ms), pressTypeName(PressType::ExtraLong));
    extra_long_dispatched_ = true;
    dispatchPress(PressType::ExtraLong, held_ms_u32);
}

void GpioButtonInputDevice::dispatchPress(PressType press_type, uint32_t held_ms)
{
    if (config_.press_handler != nullptr)
    {
        config_.press_handler(config_.press_handler_context, component_name_, press_type, held_ms);
    }
}

} // namespace PMDisplayUI
