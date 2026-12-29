// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_button_input_router.cpp
 * @brief Host tests for PMDisplayUI::ButtonInputRouter
 */

#include "ui_devices/input/button_input_router.h"
#include "host_test.h"

using PMDisplayUI::ButtonInputRouter;
using PMDisplayUI::GpioButtonInputDevice;

namespace
{

class FakeSink : public PMDisplayUI::IButtonInputSink
{
  public:
    bool acceptsInput() const override
    {
        return running;
    }
    void requestNextScreen() override
    {
        next_screens++;
    }
    void requestPreviousScreen() override
    {
        previous_screens++;
    }

    bool running = true;
    int next_screens = 0;
    int previous_screens = 0;
};

int g_wifi_toggles = 0;
int g_factory_resets = 0;

void toggleWifi()
{
    g_wifi_toggles++;
}

void factoryReset()
{
    g_factory_resets++;
}

BoardConfig::PhysicalUiInputConfig buttonConfig(gpio_num_t pin)
{
    BoardConfig::PhysicalUiInputConfig cfg = {};
    cfg.name = "button0";
    cfg.pin = pin;
    cfg.active_low = true;
    cfg.short_press_action = BoardConfig::PhysicalUiInputAction::NextScreen;
    cfg.long_press_action = BoardConfig::PhysicalUiInputAction::WifiSetup;
    cfg.extra_long_press_action = BoardConfig::PhysicalUiInputAction::FactoryReset;
    return cfg;
}

void fresh(ButtonInputRouter &router, FakeSink &sink)
{
    g_wifi_toggles = 0;
    g_factory_resets = 0;
    router.bindHooks({toggleWifi, factoryReset});
    router.bindDisplayUi(&sink);
}

} // namespace

TEST(each_press_length_runs_its_configured_action)
{
    ButtonInputRouter router;
    FakeSink sink;
    fresh(router, sink);
    GpioButtonInputDevice button;
    ASSERT_EQ(router.addButton(button, buttonConfig(0)), ESP_OK);
    ASSERT_EQ(router.buttonCount(), 1U);

    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    ASSERT_EQ(sink.next_screens, 1);
    ASSERT_EQ(g_wifi_toggles, 0);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Long, 3000U);
    ASSERT_EQ(g_wifi_toggles, 1);
    ASSERT_EQ(g_factory_resets, 0);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::ExtraLong, 10000U);
    ASSERT_EQ(g_factory_resets, 1);
    ASSERT_EQ(sink.next_screens, 1);
    ASSERT_EQ(sink.previous_screens, 0);
}

TEST(screen_actions_wait_for_a_running_layout)
{
    ButtonInputRouter router;
    FakeSink sink;
    fresh(router, sink);
    GpioButtonInputDevice button;
    BoardConfig::PhysicalUiInputConfig cfg = buttonConfig(0);
    cfg.short_press_action = BoardConfig::PhysicalUiInputAction::PreviousScreen;
    ASSERT_EQ(router.addButton(button, cfg), ESP_OK);

    sink.running = false;
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    ASSERT_EQ(sink.previous_screens, 0);
    router.bindDisplayUi(nullptr);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    sink.running = true;
    router.bindDisplayUi(&sink);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    ASSERT_EQ(sink.previous_screens, 1);
    // The hooks do not need the layout.
    sink.running = false;
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Long, 3000U);
    ASSERT_EQ(g_wifi_toggles, 1);
}

TEST(a_button_that_fails_to_configure_leaves_its_slot)
{
    ButtonInputRouter router;
    FakeSink sink;
    fresh(router, sink);
    GpioButtonInputDevice broken;
    GpioButtonInputDevice good;
    ASSERT_TRUE(router.addButton(broken, buttonConfig(GPIO_NUM_NC)) != ESP_OK);
    ASSERT_EQ(router.buttonCount(), 0U);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    ASSERT_EQ(sink.next_screens, 0);
    ASSERT_EQ(router.addButton(good, buttonConfig(0)), ESP_OK);
    ASSERT_EQ(router.buttonCount(), 1U);
    router.routeButtonPress(0U, GpioButtonInputDevice::PressType::Short, 80U);
    ASSERT_EQ(sink.next_screens, 1);
}

TEST(press_type_names_come_from_the_button_device)
{
    ASSERT_STREQ(GpioButtonInputDevice::pressTypeName(GpioButtonInputDevice::PressType::Short),
                 "short");
    ASSERT_STREQ(GpioButtonInputDevice::pressTypeName(GpioButtonInputDevice::PressType::Long),
                 "long");
    ASSERT_STREQ(GpioButtonInputDevice::pressTypeName(GpioButtonInputDevice::PressType::ExtraLong),
                 "extra_long");
}

PM_HOST_TEST_MAIN()
