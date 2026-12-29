// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file display_interface.h
 * @brief Display Driver Interface
 *
 * Abstract interface that all display drivers must implement, and the frame a
 * layout hands them (DisplayRenderFrame). The gateway-to-layout status contract
 * (DisplayStatus) lives in physical_ui/output/display_status.h; drivers never see it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMDisplay
{

enum class DisplayFramebufferFormat : uint8_t
{
    NONE = 0,
    MONO_VLSB = 1, // 1bpp, vertical LSB-first pages (SSD1306-compatible)
    RGB565_BE = 2, // 16bpp RGB565, MSB then LSB byte order
};

static constexpr size_t kDisplayRenderMaxLines = 10U;
static constexpr size_t kDisplayRenderMaxChars = 64U;
static constexpr size_t kDisplayRenderQrBufferBytes = 320U;

enum class DisplayRenderMode : uint8_t
{
    NONE = 0,
    TEXT = 1,
    QR = 2,
};

struct DisplayRenderLine
{
    char text[kDisplayRenderMaxChars] = {};
    uint16_t x = 0U;
    uint16_t y = 0U;
    uint16_t h = 0U;
    uint8_t scale = 1U;
    uint16_t fg = 0xFFFFU;
    uint16_t bg = 0x0000U;
};

struct DisplayRenderFrame
{
    // Text and QR composition payload of the template layouts: a layout fills it, and the same
    // layout's controller rasterises it.
    DisplayRenderMode mode = DisplayRenderMode::NONE;
    uint16_t clear_color = 0x0000U;
    uint8_t line_count = 0U;
    DisplayRenderLine lines[kDisplayRenderMaxLines] = {};

    bool qr_valid = false;
    uint8_t qr_size = 0U;
    uint8_t qr_quiet_zone = 0U;
    uint8_t qr_modules[kDisplayRenderQrBufferBytes] = {};

    // Final framebuffer payload prepared by physical_ui.
    DisplayFramebufferFormat framebuffer_format = DisplayFramebufferFormat::NONE;
    const uint8_t *framebuffer = nullptr;
    size_t framebuffer_size = 0U;
    uint16_t framebuffer_stride = 0U;
    bool framebuffer_partial_valid = false;
    uint16_t partial_x = 0U;
    uint16_t partial_y = 0U;
    uint16_t partial_w = 0U;
    uint16_t partial_h = 0U;
};

/**
 * @brief Display Driver Interface
 *
 * All display drivers must implement this interface.
 * Extends IComponent for lifecycle management through the ComponentRegistry.
 *
 * Uses non-virtual inheritance from IComponent (safe for static_cast).
 */
class IDisplayDriver : public PMCore::IComponent
{
  public:
    virtual ~IDisplayDriver() = default;

    // ===== Display Control =====

    /**
     * @brief Clear display contents
     * @return ESP_OK on success
     */
    virtual esp_err_t clear() = 0;

    /**
     * @brief Flush framebuffer to display hardware
     * @return ESP_OK on success
     */
    virtual esp_err_t refresh() = 0;

    /**
     * @brief Set display power state
     * @param on true to power on, false to power off
     * @return ESP_OK on success
     */
    virtual esp_err_t setPower(bool on) = 0;

    /**
     * @brief Set display contrast/brightness
     * @param contrast Contrast level (0-255)
     * @return ESP_OK on success
     */
    virtual esp_err_t setContrast(uint8_t contrast) = 0;

    /**
     * @brief Dim the backlight while the screen is left alone, or bring it back
     *
     * A fraction of the set brightness, not a new setting. Panels without a
     * dimmable backlight ignore it.
     */
    virtual esp_err_t setIdleDim(bool dim)
    {
        (void)dim;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Hold the panel at its provisioning dim level, or release it
     *
     * The layout decides when (presentDisplayStatus(): while the setup hotspot
     * is up); the driver owns the level and keeps it across setContrast() and
     * setPower(). Panels without a dimmable output ignore it.
     */
    virtual esp_err_t setProvisioningDim(bool dim)
    {
        (void)dim;
        return ESP_ERR_NOT_SUPPORTED;
    }

    // ===== Status Rendering =====

    /**
     * @brief Present a pre-rendered frame
     *
     * Display UI composition is owned by the physical_ui layer. Drivers only
     * present the framebuffer payload of the frame, then refresh() flushes if
     * needed.
     *
     * @param frame The frame the layout rendered (DisplayStatus::render)
     * @return ESP_OK on success
     */
    virtual esp_err_t showFrame(const DisplayRenderFrame &frame) = 0;

    // ===== Info =====

    /**
     * @brief Get display width in pixels
     * @return Width in pixels
     */
    virtual uint16_t getWidth() const = 0;

    /**
     * @brief Get display height in pixels
     * @return Height in pixels
     */
    virtual uint16_t getHeight() const = 0;

    /**
     * @brief Get native framebuffer format expected by this driver
     * @return Native framebuffer format
     */
    virtual DisplayFramebufferFormat getFramebufferFormat() const = 0;

    /**
     * @brief Whether host gamma/colour-temperature correction applies
     *
     * The correction pass operates on RGB565 framebuffers; a monochrome panel
     * has nothing to correct. Callers (the settings API, the gamma pass) ask
     * this instead of keeping panel-name lists.
     */
    virtual bool supportsGammaCorrection() const
    {
        return getFramebufferFormat() == DisplayFramebufferFormat::RGB565_BE;
    }

    /**
     * @brief Get native framebuffer stride in bytes
     * @return Framebuffer stride in bytes
     */
    virtual uint16_t getFramebufferStride() const = 0;

    /**
     * @brief Get native framebuffer size in bytes
     * @return Framebuffer size in bytes
     */
    virtual size_t getFramebufferSize() const = 0;
};

} // namespace PMDisplay
