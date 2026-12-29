// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pixel_led_registry.cpp
 * @brief Host-based tests for the pixel LED registry (the shared driver-registry contract)
 */

#include "ui_devices/pixel_led/pixel_led_registry.h"
#include "host_test.h"
#include "contracts/driver_registry_contract.h"

namespace
{

class FakePixelLedDriver : public PMPixelLed::IPixelLedDriver
{
  public:
    explicit FakePixelLedDriver(const char *name) : name_(name)
    {
    }

    const char *getName() const override
    {
        return name_;
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t setPixel(uint8_t, const uint8_t[PMPixelLed::kPixelLedGrbChannels]) override
    {
        return ESP_OK;
    }
    esp_err_t clear() override
    {
        return ESP_OK;
    }
    esp_err_t refresh() override
    {
        return ESP_OK;
    }

  private:
    const char *name_;
};

struct PixelLedFamily
{
    using Registry = PMPixelLed::PixelLedRegistry;
    static constexpr const char *kPlatformPrefix = "test_pixel_led_";

    static BoardConfig::PixelLedStringConfig makeConfig(const char *name)
    {
        BoardConfig::PixelLedStringConfig cfg = {};
        cfg.platform = "ws2812b";
        cfg.name = name;
        cfg.data_pin = static_cast<gpio_num_t>(21);
        cfg.led_count = 4U;
        return cfg;
    }
    static PMPixelLed::IPixelLedDriver *make(const char *name)
    {
        return new FakePixelLedDriver(name);
    }
    static const char *nameOf(PMPixelLed::IPixelLedDriver *driver)
    {
        return driver->getName();
    }
};

} // namespace

TEST(pixel_led_registry_meets_the_driver_registry_contract)
{
    PMTestContracts::runDriverRegistryContract<PixelLedFamily>();
}

PM_HOST_TEST_MAIN()
