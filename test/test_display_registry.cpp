// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_display_registry.cpp
 * @brief Host-based tests for the display registry (the shared driver-registry contract)
 */

#include "ui_devices/display/display_registry.h"
#include "host_test.h"
#include "contracts/driver_registry_contract.h"

namespace
{

class FakeDisplayDriver : public PMDisplay::IDisplayDriver
{
  public:
    explicit FakeDisplayDriver(const char *name) : name_(name)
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

    esp_err_t clear() override
    {
        return ESP_OK;
    }
    esp_err_t refresh() override
    {
        return ESP_OK;
    }
    esp_err_t setPower(bool) override
    {
        return ESP_OK;
    }
    esp_err_t setContrast(uint8_t) override
    {
        return ESP_OK;
    }
    esp_err_t showFrame(const PMDisplay::DisplayRenderFrame &) override
    {
        return ESP_OK;
    }
    uint16_t getWidth() const override
    {
        return 128U;
    }
    uint16_t getHeight() const override
    {
        return 64U;
    }
    PMDisplay::DisplayFramebufferFormat getFramebufferFormat() const override
    {
        return PMDisplay::DisplayFramebufferFormat::MONO_VLSB;
    }
    uint16_t getFramebufferStride() const override
    {
        return 128U;
    }
    size_t getFramebufferSize() const override
    {
        return 1024U;
    }

  private:
    const char *name_;
};

struct DisplayFamily
{
    using Registry = PMDisplay::DisplayRegistry;
    static constexpr const char *kPlatformPrefix = "test_display_";

    static BoardConfig::DisplayConfig makeConfig(const char *name)
    {
        BoardConfig::DisplayConfig cfg = {};
        cfg.platform = "ssd1306";
        cfg.name = name;
        cfg.i2c_bus = "i2c0";
        cfg.i2c_address = 0x3CU;
        cfg.width = 128U;
        cfg.height = 64U;
        return cfg;
    }
    static PMDisplay::IDisplayDriver *make(const char *name)
    {
        return new FakeDisplayDriver(name);
    }
    static const char *nameOf(PMDisplay::IDisplayDriver *driver)
    {
        return driver->getName();
    }
};

} // namespace

TEST(display_registry_meets_the_driver_registry_contract)
{
    PMTestContracts::runDriverRegistryContract<DisplayFamily>();
}

PM_HOST_TEST_MAIN()
