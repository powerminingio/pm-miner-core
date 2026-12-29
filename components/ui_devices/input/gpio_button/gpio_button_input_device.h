// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gpio_button_input_device.h
 * @brief GPIO button input device for physical UI input path
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "core/generated/board_config.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstdint>

namespace PMDisplayUI
{

class GpioButtonInputDevice : public PMCore::IComponent
{
  public:
    enum class PressType : uint8_t
    {
        Short = 0U,
        Long = 1U,
        ExtraLong = 2U
    };

    typedef void (*PressHandler)(void *context, const char *input_name, PressType press_type,
                                 uint32_t held_ms);

    /// Log name of a press: "short", "long" or "extra_long".
    static const char *pressTypeName(PressType press_type);

    struct Config
    {
        const char *name;
        gpio_num_t pin;
        bool active_low;
        bool pull_up;
        bool pull_down;
        uint32_t debounce_ms;
        uint32_t poll_interval_ms;
        uint32_t long_press_ms;
        uint32_t extra_long_press_ms;
        PressHandler press_handler;
        void *press_handler_context;
    };

    GpioButtonInputDevice();

    /**
     * @brief The Config for a board YAML button entry
     *
     * The one mapping from the generated PhysicalUiInputConfig to this device's
     * Config; the caller adds its press handler. Used by the input router and by
     * the production-test boot, so neither copies the field list.
     */
    static Config configFromBoard(const BoardConfig::PhysicalUiInputConfig &board_cfg,
                                  PressHandler press_handler, void *press_handler_context);

    esp_err_t configure(const Config &config);

    const char *getName() const override
    {
        return component_name_;
    }

    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;

    bool isRunning() const override
    {
        return running_;
    }

  private:
    static void pollTask(void *arg);
    void runPollLoop();
    bool readRawPressed() const;
    void applyDebounceSample(bool raw_pressed, uint64_t now_ms);
    void handleStableStateChange(bool stable_pressed, uint64_t now_ms);
    void evaluateHoldThreshold(uint64_t now_ms);
    void dispatchPress(PressType press_type, uint32_t held_ms);

    Config config_;
    const char *component_name_ = "gpio_button_input";
    bool configured_ = false;
    bool initialized_ = false;
    bool running_ = false;
    volatile bool stop_requested_ = false;
    TaskHandle_t task_handle_ = nullptr;
    bool stable_pressed_ = false;
    bool candidate_pressed_ = false;
    uint64_t candidate_started_ms_ = 0U;
    uint64_t press_started_ms_ = 0U;
    bool extra_long_dispatched_ = false;
};

} // namespace PMDisplayUI
