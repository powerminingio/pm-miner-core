// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file button_input_router.h
 * @brief Runs the action a button press is configured for
 *
 * Screen actions go to the bound sink, when there is one. The setup hotspot and the
 * factory reset live outside the UI, so they are hooks.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/generated/board_config.h"
#include "esp_err.h"
#include "ui_devices/input/button_input_sink.h"
#include "ui_devices/input/gpio_button/gpio_button_input_device.h"
#include <cstddef>
#include <cstdint>

namespace PMDisplayUI
{

class ButtonInputRouter
{
  public:
    static constexpr size_t kMaxInputs = 4U;

    struct Hooks
    {
        void (*toggle_wifi_setup)();       ///< WifiSetup action
        void (*request_factory_reset)();   ///< FactoryReset action
    };

    void bindHooks(const Hooks &hooks)
    {
        hooks_ = hooks;
    }
    /// The layout the screen actions act on; nullptr while there is none.
    void bindDisplayUi(IButtonInputSink *sink)
    {
        sink_ = sink;
    }

    size_t buttonCount() const
    {
        return button_count_;
    }

    /**
     * @brief Configure @p device as the next button, its presses routed here
     *
     * Counted only when the device accepts the configuration, so a button that
     * fails to configure leaves its slot to the next one.
     * @return ESP_ERR_NO_MEM when kMaxInputs buttons exist, else configure()'s result
     */
    esp_err_t addButton(GpioButtonInputDevice &device,
                        const BoardConfig::PhysicalUiInputConfig &config);

    /// Entry point the device callback forwards to (public for host tests).
    void routeButtonPress(size_t index, GpioButtonInputDevice::PressType press_type,
                          uint32_t held_ms);

    static const char *actionLabel(BoardConfig::PhysicalUiInputAction action);

  private:
    struct ButtonBinding
    {
        ButtonInputRouter *router;
        size_t index;
        const char *name;
        BoardConfig::PhysicalUiInputAction short_press_action;
        BoardConfig::PhysicalUiInputAction long_press_action;
        BoardConfig::PhysicalUiInputAction extra_long_press_action;
    };

    static void onButtonPress(void *context, const char *input_name,
                              GpioButtonInputDevice::PressType press_type, uint32_t held_ms);

    /// The bound layout when it is running, else nullptr.
    IButtonInputSink *activeSink() const;

    Hooks hooks_ = {nullptr, nullptr};
    IButtonInputSink *sink_ = nullptr;
    ButtonBinding buttons_[kMaxInputs] = {};
    size_t button_count_ = 0U;
};

} // namespace PMDisplayUI
