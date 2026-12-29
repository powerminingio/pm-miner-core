// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file button_input_router.cpp
 * @brief Runs the action a button press is configured for
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ui_devices/input/button_input_router.h"
#include "esp_log.h"
#include <cstdint>

namespace PMDisplayUI
{

namespace
{

const char *TAG = "PhysicalUiInput";

} // namespace

const char *ButtonInputRouter::actionLabel(BoardConfig::PhysicalUiInputAction action)
{
    if (action == BoardConfig::PhysicalUiInputAction::FactoryReset)
    {
        return "FactoryReset";
    }
    if (action == BoardConfig::PhysicalUiInputAction::NextScreen)
    {
        return "NextScreen";
    }
    if (action == BoardConfig::PhysicalUiInputAction::PreviousScreen)
    {
        return "PreviousScreen";
    }
    if (action == BoardConfig::PhysicalUiInputAction::WifiSetup)
    {
        return "WifiSetup";
    }
    return "None";
}

esp_err_t ButtonInputRouter::addButton(GpioButtonInputDevice &device,
                                           const BoardConfig::PhysicalUiInputConfig &config)
{
    if (button_count_ >= kMaxInputs)
    {
        return ESP_ERR_NO_MEM;
    }

    ButtonBinding &binding = buttons_[button_count_];
    binding.router = this;
    binding.index = button_count_;
    binding.name = config.name;
    binding.short_press_action = config.short_press_action;
    binding.long_press_action = config.long_press_action;
    binding.extra_long_press_action = config.extra_long_press_action;

    const GpioButtonInputDevice::Config button_cfg =
        GpioButtonInputDevice::configFromBoard(config, onButtonPress, &binding);
    const esp_err_t err = device.configure(button_cfg);
    if (err == ESP_OK)
    {
        button_count_++;
    }
    return err;
}

IButtonInputSink *ButtonInputRouter::activeSink() const
{
    if ((sink_ == nullptr) || !sink_->acceptsInput())
    {
        return nullptr;
    }
    return sink_;
}

void ButtonInputRouter::onButtonPress(void *context, const char *input_name,
                                          GpioButtonInputDevice::PressType press_type,
                                          uint32_t held_ms)
{
    (void)input_name;
    if (context == nullptr)
    {
        return;
    }
    const ButtonBinding *binding = static_cast<const ButtonBinding *>(context);
    binding->router->routeButtonPress(binding->index, press_type, held_ms);
}

void ButtonInputRouter::routeButtonPress(size_t index,
                                             GpioButtonInputDevice::PressType press_type,
                                             uint32_t held_ms)
{
    if (index >= button_count_)
    {
        return;
    }
    const ButtonBinding &binding = buttons_[index];
    BoardConfig::PhysicalUiInputAction action = binding.short_press_action;
    if (press_type == GpioButtonInputDevice::PressType::ExtraLong)
    {
        action = binding.extra_long_press_action;
    }
    else if (press_type == GpioButtonInputDevice::PressType::Long)
    {
        action = binding.long_press_action;
    }
    else
    {
        // Short press: the short action.
    }

    ESP_LOGI(TAG, "Input %s %s press (%lu ms) action=%s", binding.name,
             GpioButtonInputDevice::pressTypeName(press_type), static_cast<unsigned long>(held_ms),
             actionLabel(action));

    if (action == BoardConfig::PhysicalUiInputAction::FactoryReset)
    {
        if (hooks_.request_factory_reset != nullptr)
        {
            hooks_.request_factory_reset();
        }
        return;
    }
    if (action == BoardConfig::PhysicalUiInputAction::WifiSetup)
    {
        if (hooks_.toggle_wifi_setup != nullptr)
        {
            hooks_.toggle_wifi_setup();
        }
        return;
    }
    if ((action == BoardConfig::PhysicalUiInputAction::NextScreen) ||
        (action == BoardConfig::PhysicalUiInputAction::PreviousScreen))
    {
        IButtonInputSink *sink = activeSink();
        if (sink == nullptr)
        {
            ESP_LOGW(TAG, "Physical UI controller missing for input action %s",
                     actionLabel(action));
            return;
        }

        if (action == BoardConfig::PhysicalUiInputAction::NextScreen)
        {
            sink->requestNextScreen();
        }
        else
        {
            sink->requestPreviousScreen();
        }
    }
}

} // namespace PMDisplayUI
