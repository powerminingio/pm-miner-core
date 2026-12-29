// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file st7789_driver.h
 * @brief ST7789 TFT Display Driver (SPI and Intel 8080 i80)
 *
 * Driver for ST7789 color TFT displays connected over SPI or i80 bus.
 * Implements IDisplayDriver for runtime mining status rendering.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "ui_devices/display/dcs_panel.h"
#include "ui_devices/display/display_interface.h"
#include "core/generated/board_config.h"
#include "driver/spi_master.h"
#include "esp_lcd_io_i80.h"
#include "esp_lcd_panel_io.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMDisplay
{

/// The ST7789 needs only the shared DCS commands.
namespace ST7789Cmd = DcsCmd;

namespace ST7789Color
{
static constexpr uint16_t BLACK = 0x0000;
} // namespace ST7789Color

enum class ST7789Interface : uint8_t
{
    SPI = 0,
    I80 = 1,
};

class ST7789Driver : public IDisplayDriver
{
  public:
    explicit ST7789Driver(const BoardConfig::DisplayConfig &config);
    ~ST7789Driver() override;

    // ===== IComponent Interface =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== IDisplayDriver Interface =====
    esp_err_t clear() override;
    esp_err_t refresh() override;
    esp_err_t setPower(bool on) override;
    esp_err_t setContrast(uint8_t contrast) override;
    esp_err_t setProvisioningDim(bool dim) override;
    esp_err_t showFrame(const DisplayRenderFrame &frame) override;
    uint16_t getWidth() const override
    {
        return width_;
    }
    uint16_t getHeight() const override
    {
        return height_;
    }
    DisplayFramebufferFormat getFramebufferFormat() const override
    {
        return DisplayFramebufferFormat::RGB565_BE;
    }
    uint16_t getFramebufferStride() const override
    {
        return static_cast<uint16_t>(width_ * 2U);
    }
    size_t getFramebufferSize() const override
    {
        return static_cast<size_t>(width_) * static_cast<size_t>(height_) * 2U;
    }

  private:
    /** One control pin as a push-pull output, then driven to level (level < 0: left as is). */
    esp_err_t configureOutputPin(gpio_num_t pin, const char *label, int level);
    /** Reset, backlight (off, then PWM), power (on) and RD (high) pins. */
    esp_err_t configureControlPins();
    esp_err_t initSpiBus();
    esp_err_t initI80Bus();
    esp_err_t initDisplay();
    esp_err_t resetDisplay();
    esp_err_t writeCommand(uint8_t cmd);
    esp_err_t writeData(const uint8_t *data, size_t len);
    esp_err_t writePixels(const uint8_t *data, size_t len);
    esp_err_t writeCommandWithData(uint8_t cmd, const uint8_t *data, size_t len);
    esp_err_t setAddressWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
    esp_err_t fillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
    esp_err_t pushFramebuffer(const uint8_t *framebuffer, size_t framebuffer_size,
                              uint16_t framebuffer_stride);
    esp_err_t configureBacklightPwm();
    esp_err_t applyBacklightLevel(uint8_t contrast);
    esp_err_t allocateRenderBuffers();
    void releaseRenderBuffers();
    void *allocateDisplayBuffer(size_t size, bool require_dma, const char *buffer_name);

    const char *name_ = "st7789";
    uint16_t width_ = 240;
    uint16_t height_ = 240;
    ST7789Interface interface_ = ST7789Interface::SPI;
    spi_host_device_t spi_host_ = SPI2_HOST;
    gpio_num_t mosi_pin_ = GPIO_NUM_NC;
    gpio_num_t sclk_pin_ = GPIO_NUM_NC;
    gpio_num_t dc_pin_ = GPIO_NUM_NC;
    gpio_num_t cs_pin_ = GPIO_NUM_NC;
    gpio_num_t wr_pin_ = GPIO_NUM_NC;
    gpio_num_t rd_pin_ = GPIO_NUM_NC;
    gpio_num_t reset_pin_ = GPIO_NUM_NC;
    gpio_num_t backlight_pin_ = GPIO_NUM_NC;
    gpio_num_t power_pin_ = GPIO_NUM_NC;
    gpio_num_t data0_pin_ = GPIO_NUM_NC;
    gpio_num_t data1_pin_ = GPIO_NUM_NC;
    gpio_num_t data2_pin_ = GPIO_NUM_NC;
    gpio_num_t data3_pin_ = GPIO_NUM_NC;
    gpio_num_t data4_pin_ = GPIO_NUM_NC;
    gpio_num_t data5_pin_ = GPIO_NUM_NC;
    gpio_num_t data6_pin_ = GPIO_NUM_NC;
    gpio_num_t data7_pin_ = GPIO_NUM_NC;
    uint32_t spi_clock_hz_ = 40000000U;
    uint32_t i80_pclk_hz_ = 10000000U;
    uint16_t x_offset_ = 0;
    uint16_t y_offset_ = 0;
    uint16_t rotation_deg_ = 0;
    bool invert_color_ = false;

    spi_device_handle_t spi_handle_ = nullptr;
    esp_lcd_i80_bus_handle_t i80_bus_handle_ = nullptr;
    esp_lcd_panel_io_handle_t i80_io_handle_ = nullptr;

    bool running_ = false;
    bool display_on_ = false;
    bool backlight_pwm_enabled_ = false;
    uint8_t normal_contrast_ = 255U;
    bool provisioning_contrast_active_ = false;
    static constexpr size_t K_FILL_CHUNK_PIXELS = 256U;
    static constexpr size_t K_RENDER_BUFFER_BYTES = K_FILL_CHUNK_PIXELS * 2U;
    static constexpr uint16_t K_FRAME_PUSH_CHUNK_ROWS = 32U;
    uint8_t *render_buffer_ = nullptr;
    size_t render_buffer_bytes_ = 0U;

};

} // namespace PMDisplay

