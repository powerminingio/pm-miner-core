// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ssd1306_driver.h
 * @brief SSD1306 OLED Display Driver
 *
 * Driver for the SSD1306 I2C OLED display controller (128x64).
 * Implements IDisplayDriver to provide mining status display.
 *
 * The driver maintains an internal framebuffer and flushes it to
 * the display hardware on refresh(). Status data is provided by
 * an external UI controller via showFrame().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "ui_devices/display/display_interface.h"
#include "core/generated/board_config.h"
#include "pm_hal/i2c_bus.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMDisplay
{

/**
 * @brief SSD1306 command bytes
 */
namespace SSD1306Cmd
{
static constexpr uint8_t DISPLAY_OFF = 0xAE;
static constexpr uint8_t DISPLAY_ON = 0xAF;
static constexpr uint8_t SET_CONTRAST = 0x81;
static constexpr uint8_t ENTIRE_DISPLAY_RAM = 0xA4;
static constexpr uint8_t NORMAL_DISPLAY = 0xA6;
static constexpr uint8_t SET_MUX_RATIO = 0xA8;
static constexpr uint8_t SET_DISPLAY_OFFSET = 0xD3;
static constexpr uint8_t SET_START_LINE = 0x40;
static constexpr uint8_t SET_SEG_REMAP = 0xA0;
static constexpr uint8_t SET_COM_SCAN_INC = 0xC0;
static constexpr uint8_t SET_COM_PINS = 0xDA;
static constexpr uint8_t SET_CLOCK_DIV = 0xD5;
static constexpr uint8_t SET_PRECHARGE = 0xD9;
static constexpr uint8_t SET_VCOMH_DESELECT = 0xDB;
static constexpr uint8_t CHARGE_PUMP = 0x8D;
static constexpr uint8_t SET_MEMORY_MODE = 0x20;
static constexpr uint8_t SET_COLUMN_ADDR = 0x21;
static constexpr uint8_t SET_PAGE_ADDR = 0x22;
} // namespace SSD1306Cmd

/// Display width in pixels
static constexpr uint16_t SSD1306_WIDTH = 128;

/// Display height in pixels
static constexpr uint16_t SSD1306_HEIGHT = 64;

/**
 * @brief SSD1306 OLED Display Driver
 *
 * Implements IDisplayDriver for the SSD1306 I2C OLED controller.
 * Holds a 1-bpp framebuffer sized from the board config (128x64 or 128x32),
 * copies in the frame the layout composed and pushes it over I2C. It draws no
 * text: the layout renders with its 5x7 font (output/layout/font5x7.h).
 */
class SSD1306Driver : public IDisplayDriver
{
  public:
    /**
     * @brief Construct SSD1306 driver from display configuration
     *
     * @param config Display configuration from board config
     */
    explicit SSD1306Driver(const BoardConfig::DisplayConfig &config);

    ~SSD1306Driver() override;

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
        return DisplayFramebufferFormat::MONO_VLSB;
    }
    uint16_t getFramebufferStride() const override
    {
        return width_;
    }
    size_t getFramebufferSize() const override
    {
        const size_t page_count = static_cast<size_t>((height_ + 7U) / 8U);
        return static_cast<size_t>(width_) * page_count;
    }

  private:
    esp_err_t allocateRenderBuffers();
    void releaseRenderBuffers();
    void *allocateDisplayBuffer(size_t size, const char *buffer_name);

    /**
     * @brief Send a single command byte to the SSD1306
     * @param cmd Command byte
     * @return ESP_OK on success
     */
    esp_err_t sendCommand(uint8_t cmd);

    /**
     * @brief Send a sequence of command bytes to the SSD1306
     * @param cmds Command bytes array
     * @param len Number of command bytes
     * @return ESP_OK on success
     */
    esp_err_t sendCommands(const uint8_t *cmds, size_t len);

    /**
     * @brief Send framebuffer data to the SSD1306
     * @return ESP_OK on success
     */
    esp_err_t sendFramebuffer();

    /**
     * @brief Initialize the SSD1306 with startup command sequence
     * @return ESP_OK on success
     */
    esp_err_t initDisplay();

    /**
     * @brief Apply contrast to panel immediately
     *
     * Writes contrast command sequence without changing policy state.
     */
    esp_err_t applyContrastImmediate(uint8_t contrast);

    // Configuration
    const char *name_ = "ssd1306";
    const char *i2c_bus_id_ = nullptr;
    uint8_t i2c_address_ = 0;
    uint16_t width_ = SSD1306_WIDTH;
    uint16_t height_ = SSD1306_HEIGHT;

    // HAL
    PMHAL::I2CBus *i2c_bus_ = nullptr;
    i2c_master_dev_handle_t dev_handle_ = nullptr;

    // Render buffers prefer external RAM and fall back to internal RAM.
    uint8_t *framebuffer_ = nullptr;
    size_t framebuffer_size_ = 0U;
    uint8_t *tx_chunk_buffer_ = nullptr;
    size_t tx_chunk_buffer_size_ = 0U;

    // State
    bool running_ = false;
    bool display_on_ = false;
    uint8_t normal_contrast_ = 0xCFU;
    bool provisioning_contrast_active_ = false;
};

} // namespace PMDisplay

