// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file st7789_driver.cpp
 * @brief ST7789 TFT Display Driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "st7789_driver.h"
#include "helpers/memory/heap_caps_helper.h"
#include "ui_devices/display/display_registry.h"
#include "core/generated/board_capacity.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <array>
#include <cstring>
#include <optional>

static const char *const TAG = "ST7789";
static constexpr uint8_t kProvisioningDimBacklight = 96U;
static constexpr size_t kI80ParamChunkBytes = 32U;

namespace PMDisplay
{

namespace
{
static uint16_t normalizeRotationDeg(uint16_t rotation)
{
    if (rotation == 90U || rotation == 180U || rotation == 270U)
    {
        return rotation;
    }
    return 0U;
}

static uint8_t getMadctlForRotation(uint16_t rotation_deg)
{
    // ST7789 MADCTL bits: MY=0x80, MX=0x40, MV=0x20, BGR=0x08.
    // Board can select rotation to match panel mounting.
    switch (rotation_deg)
    {
    case 90U:
        return 0xA8; // MY | MV | BGR
    case 180U:
        return 0x08; // BGR
    case 270U:
        return 0x68; // MX | MV | BGR
    case 0U:
    default:
        return 0xC8; // MX | MY | BGR
    }
}

static ST7789Interface parseInterface(const char *iface)
{
    if (iface == nullptr)
    {
        return ST7789Interface::SPI;
    }

    if ((iface[0] == 'i' || iface[0] == 'I') && iface[1] == '8' && iface[2] == '0' &&
        iface[3] == '\0')
    {
        return ST7789Interface::I80;
    }

    return ST7789Interface::SPI;
}

// The init sequence (initDisplay), as DcsInitStep tables around the orientation and
// inversion, which depend on the board. Software reset, out of sleep, RGB565:
static constexpr DcsInitStep INIT_WAKE_STEPS[] = {
    {DcsCmd::SWRESET, {}, 0U, 150U, DCS_ALL_VARIANTS},
    {DcsCmd::SLPOUT, {}, 0U, 120U, DCS_ALL_VARIANTS},
    {DcsCmd::COLMOD, {0x55U}, 1U, 0U, DCS_ALL_VARIANTS},
};

// Then normal mode and display on.
static constexpr DcsInitStep INIT_DISPLAY_ON_STEPS[] = {
    {DcsCmd::NORON, {}, 0U, 10U, DCS_ALL_VARIANTS},
    {DcsCmd::DISPON, {}, 0U, 20U, DCS_ALL_VARIANTS},
};
} // namespace

// ===== Auto-registration =====

static bool s_registered = []()
{
    DisplayRegistry::instance().registerDriver(
        "st7789", [](const BoardConfig::DisplayConfig &cfg) -> IDisplayDriver *
        {
            // One slot per display the board declares, at least one.
            static constexpr size_t kPoolSize =
                (BoardConfig::kDisplayConfigCount > 0U) ? BoardConfig::kDisplayConfigCount : 1U;
            static std::array<std::optional<ST7789Driver>, kPoolSize> s_pool;
            for (auto &slot : s_pool)
            {
                if (!slot.has_value())
                {
                    slot.emplace(cfg);
                    return &slot.value();
                }
            }
            return nullptr;
        });
    return true;
}();

// ===== Constructor / Destructor =====

ST7789Driver::ST7789Driver(const BoardConfig::DisplayConfig &config)
{
    if (config.name != nullptr)
    {
        name_ = config.name;
    }
    if (config.width > 0U)
    {
        width_ = config.width;
    }
    if (config.height > 0U)
    {
        height_ = config.height;
    }
    interface_ = parseInterface(config.interface);
    spi_host_ = config.spi_host;
    mosi_pin_ = config.mosi_pin;
    sclk_pin_ = config.sclk_pin;
    dc_pin_ = config.dc_pin;
    cs_pin_ = config.cs_pin;
    wr_pin_ = config.wr_pin;
    rd_pin_ = config.rd_pin;
    reset_pin_ = config.reset_pin;
    backlight_pin_ = config.backlight_pin;
    power_pin_ = config.power_pin;
    data0_pin_ = config.data0_pin;
    data1_pin_ = config.data1_pin;
    data2_pin_ = config.data2_pin;
    data3_pin_ = config.data3_pin;
    data4_pin_ = config.data4_pin;
    data5_pin_ = config.data5_pin;
    data6_pin_ = config.data6_pin;
    data7_pin_ = config.data7_pin;
    if (config.spi_clock_hz > 0U)
    {
        spi_clock_hz_ = config.spi_clock_hz;
    }
    if (config.i80_pclk_hz > 0U)
    {
        i80_pclk_hz_ = config.i80_pclk_hz;
    }
    x_offset_ = config.x_offset;
    y_offset_ = config.y_offset;
    rotation_deg_ = normalizeRotationDeg(config.rotation_deg);
    invert_color_ = config.invert_color;

    // For 90/270 degree rotations the drawing axes are swapped.
    // Keep compatibility with configs that already provide rotated geometry.
    if ((rotation_deg_ == 90U || rotation_deg_ == 270U) && (height_ > width_))
    {
        const uint16_t tmp = width_;
        width_ = height_;
        height_ = tmp;
    }
}

ST7789Driver::~ST7789Driver()
{
    if (running_)
    {
        stop();
    }
    releaseRenderBuffers();
    if (i80_io_handle_ != nullptr)
    {
        esp_lcd_panel_io_del(i80_io_handle_);
        i80_io_handle_ = nullptr;
    }
    if (i80_bus_handle_ != nullptr)
    {
        esp_lcd_del_i80_bus(i80_bus_handle_);
        i80_bus_handle_ = nullptr;
    }
    if (spi_handle_ != nullptr)
    {
        spi_bus_remove_device(spi_handle_);
        spi_handle_ = nullptr;
    }
}

// ===== IComponent Interface =====

const char *ST7789Driver::getName() const
{
    return name_;
}

esp_err_t ST7789Driver::initialize()
{
    const char *const if_name = (interface_ == ST7789Interface::I80) ? "i80" : "spi";
    ESP_LOGI(TAG,
             "Initializing ST7789 display: %s (if=%s, host=%d, mosi=%d, sclk=%d, cs=%d, dc=%d, "
             "wr=%d, %ux%u, rot=%u, inv=%d)",
             name_, if_name, static_cast<int>(spi_host_), static_cast<int>(mosi_pin_),
             static_cast<int>(sclk_pin_), static_cast<int>(cs_pin_), static_cast<int>(dc_pin_),
             static_cast<int>(wr_pin_), width_, height_, static_cast<unsigned int>(rotation_deg_),
             invert_color_ ? 1 : 0);

    if (width_ == 0U || height_ == 0U)
    {
        ESP_LOGE(TAG, "Invalid geometry %ux%u", width_, height_);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = configureControlPins();
    if (err != ESP_OK)
    {
        return err;
    }

    err = (interface_ == ST7789Interface::SPI) ? initSpiBus() : initI80Bus();
    if (err != ESP_OK)
    {
        return err;
    }

    err = allocateRenderBuffers();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to allocate ST7789 render buffers: %s", esp_err_to_name(err));
        return err;
    }

    err = initDisplay();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "initDisplay failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "ST7789 display initialized");
    return ESP_OK;
}

esp_err_t ST7789Driver::configureOutputPin(gpio_num_t pin, const char *label, int level)
{
    if (pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    gpio_config_t pin_cfg = {};
    pin_cfg.mode = GPIO_MODE_OUTPUT;
    pin_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pin_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pin_cfg.intr_type = GPIO_INTR_DISABLE;
    pin_cfg.pin_bit_mask = (1ULL << pin);
    const esp_err_t err = gpio_config(&pin_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure %s pin: %s", label, esp_err_to_name(err));
        return err;
    }
    if (level >= 0)
    {
        gpio_set_level(pin, static_cast<uint32_t>(level));
    }
    return ESP_OK;
}

esp_err_t ST7789Driver::configureControlPins()
{
    esp_err_t err = configureOutputPin(reset_pin_, "reset", -1);
    if (err != ESP_OK)
    {
        return err;
    }

    // Backlight off until the panel is initialised; PWM when the LEDC takes it.
    err = configureOutputPin(backlight_pin_, "backlight", 0);
    if (err != ESP_OK)
    {
        return err;
    }
    if (backlight_pin_ != GPIO_NUM_NC)
    {
        err = configureBacklightPwm();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Backlight PWM unavailable, falling back to GPIO control: %s",
                     esp_err_to_name(err));
        }
    }

    err = configureOutputPin(power_pin_, "power", 1);
    if (err != ESP_OK)
    {
        return err;
    }
    return configureOutputPin(rd_pin_, "RD", 1);
}

esp_err_t ST7789Driver::initSpiBus()
{
    if (mosi_pin_ == GPIO_NUM_NC || sclk_pin_ == GPIO_NUM_NC || cs_pin_ == GPIO_NUM_NC ||
        dc_pin_ == GPIO_NUM_NC)
    {
        ESP_LOGE(TAG, "Missing required SPI pins (mosi/sclk/cs/dc)");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = configureOutputPin(dc_pin_, "DC", -1);
    if (err != ESP_OK)
    {
        return err;
    }

    spi_bus_config_t bus_cfg = {};
    bus_cfg.mosi_io_num = static_cast<int>(mosi_pin_);
    bus_cfg.miso_io_num = -1;
    bus_cfg.sclk_io_num = static_cast<int>(sclk_pin_);
    bus_cfg.quadwp_io_num = -1;
    bus_cfg.quadhd_io_num = -1;
    bus_cfg.max_transfer_sz =
        static_cast<int>((static_cast<uint32_t>(width_) * 32U * 2U) + 8U);

    err = spi_bus_initialize(spi_host_, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t dev_cfg = {};
    dev_cfg.clock_speed_hz = static_cast<int>(spi_clock_hz_);
    dev_cfg.mode = 0;
    dev_cfg.spics_io_num = static_cast<int>(cs_pin_);
    dev_cfg.queue_size = 4;
    dev_cfg.flags = SPI_DEVICE_HALFDUPLEX;

    err = spi_bus_add_device(spi_host_, &dev_cfg, &spi_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t ST7789Driver::initI80Bus()
{
    if (dc_pin_ == GPIO_NUM_NC || cs_pin_ == GPIO_NUM_NC || wr_pin_ == GPIO_NUM_NC ||
        data0_pin_ == GPIO_NUM_NC || data1_pin_ == GPIO_NUM_NC || data2_pin_ == GPIO_NUM_NC ||
        data3_pin_ == GPIO_NUM_NC || data4_pin_ == GPIO_NUM_NC || data5_pin_ == GPIO_NUM_NC ||
        data6_pin_ == GPIO_NUM_NC || data7_pin_ == GPIO_NUM_NC)
    {
        ESP_LOGE(TAG, "Missing required i80 pins (dc/cs/wr/data0..data7)");
        return ESP_ERR_INVALID_ARG;
    }
    if (i80_pclk_hz_ == 0U)
    {
        ESP_LOGE(TAG, "Invalid i80_pclk_hz=0");
        return ESP_ERR_INVALID_ARG;
    }

    esp_lcd_i80_bus_config_t bus_cfg = {};
    bus_cfg.dc_gpio_num = dc_pin_;
    bus_cfg.wr_gpio_num = wr_pin_;
    bus_cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    bus_cfg.data_gpio_nums[0] = data0_pin_;
    bus_cfg.data_gpio_nums[1] = data1_pin_;
    bus_cfg.data_gpio_nums[2] = data2_pin_;
    bus_cfg.data_gpio_nums[3] = data3_pin_;
    bus_cfg.data_gpio_nums[4] = data4_pin_;
    bus_cfg.data_gpio_nums[5] = data5_pin_;
    bus_cfg.data_gpio_nums[6] = data6_pin_;
    bus_cfg.data_gpio_nums[7] = data7_pin_;
    bus_cfg.bus_width = 8;
    bus_cfg.max_transfer_bytes =
        static_cast<size_t>(static_cast<uint32_t>(width_) * 32U * sizeof(uint16_t));
    bus_cfg.dma_burst_size = 64;

    esp_err_t err = esp_lcd_new_i80_bus(&bus_cfg, &i80_bus_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_lcd_new_i80_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_io_i80_config_t io_cfg = {};
    io_cfg.cs_gpio_num = cs_pin_;
    io_cfg.pclk_hz = i80_pclk_hz_;
    io_cfg.trans_queue_depth = 4;
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    io_cfg.dc_levels.dc_idle_level = 0;
    io_cfg.dc_levels.dc_cmd_level = 0;
    io_cfg.dc_levels.dc_dummy_level = 0;
    io_cfg.dc_levels.dc_data_level = 1;

    err = esp_lcd_new_panel_io_i80(i80_bus_handle_, &io_cfg, &i80_io_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_i80 failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t ST7789Driver::start()
{
    if (running_)
    {
        return ESP_OK;
    }

    esp_err_t err = setPower(true);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to power on display: %s", esp_err_to_name(err));
    }

    running_ = true;
    ESP_LOGI(TAG, "ST7789 display started");
    return ESP_OK;
}

esp_err_t ST7789Driver::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    running_ = false;
    setPower(false);
    ESP_LOGI(TAG, "ST7789 display stopped");
    return ESP_OK;
}

bool ST7789Driver::isRunning() const
{
    return running_;
}

// ===== IDisplayDriver Interface =====

esp_err_t ST7789Driver::clear()
{
    return fillRect(0, 0, width_, height_, ST7789Color::BLACK);
}

esp_err_t ST7789Driver::refresh()
{
    // Immediate mode rendering; no separate framebuffer flush required.
    return ESP_OK;
}

esp_err_t ST7789Driver::setPower(bool on)
{
    if (interface_ == ST7789Interface::SPI && spi_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (interface_ == ST7789Interface::I80 && i80_io_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (on && power_pin_ != GPIO_NUM_NC)
    {
        gpio_set_level(power_pin_, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t err = writeCommand(on ? ST7789Cmd::DISPON : ST7789Cmd::DISPOFF);
    if (err != ESP_OK)
    {
        return err;
    }

    if (backlight_pin_ != GPIO_NUM_NC)
    {
        const uint8_t target =
            on ? (provisioning_contrast_active_ ? kProvisioningDimBacklight : normal_contrast_)
               : 0U;
        (void)applyBacklightLevel(target);
    }
    if (!on && power_pin_ != GPIO_NUM_NC)
    {
        gpio_set_level(power_pin_, 0);
    }

    display_on_ = on;
    return ESP_OK;
}

esp_err_t ST7789Driver::setContrast(uint8_t contrast)
{
    normal_contrast_ = contrast;
    if (provisioning_contrast_active_ || !display_on_)
    {
        return ESP_OK;
    }
    return applyBacklightLevel(normal_contrast_);
}

esp_err_t ST7789Driver::setProvisioningDim(bool dim)
{
    if (dim)
    {
        if (!provisioning_contrast_active_)
        {
            (void)applyBacklightLevel(kProvisioningDimBacklight);
            provisioning_contrast_active_ = true;
        }
    }
    else if (provisioning_contrast_active_)
    {
        (void)applyBacklightLevel(normal_contrast_);
        provisioning_contrast_active_ = false;
    }
    else
    {
        // Not dimmed: nothing to undo.
    }
    return ESP_OK;
}

esp_err_t ST7789Driver::showFrame(const DisplayRenderFrame &frame)
{
    if (frame.framebuffer == nullptr ||
        frame.framebuffer_format != DisplayFramebufferFormat::RGB565_BE)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const uint16_t expected_stride = getFramebufferStride();
    if (frame.framebuffer_stride != expected_stride)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t expected_size = getFramebufferSize();
    if (frame.framebuffer_size < expected_size)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    return pushFramebuffer(frame.framebuffer, frame.framebuffer_size, frame.framebuffer_stride);
}

// ===== ST7789 bus helpers =====

esp_err_t ST7789Driver::initDisplay()
{
    esp_err_t err = resetDisplay();
    if (err != ESP_OK)
    {
        return err;
    }

    const auto write = [this](uint8_t cmd, const uint8_t *data, size_t len)
    { return writeCommandWithData(cmd, data, len); };
    err = dcsWriteInitSteps(INIT_WAKE_STEPS, DCS_ALL_VARIANTS, write);
    if (err != ESP_OK)
    {
        return err;
    }

    const uint8_t madctl = getMadctlForRotation(rotation_deg_);
    err = writeCommandWithData(DcsCmd::MADCTL, &madctl, 1);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeCommand(invert_color_ ? DcsCmd::INVON : DcsCmd::INVOFF);
    if (err != ESP_OK)
    {
        return err;
    }

    err = dcsWriteInitSteps(INIT_DISPLAY_ON_STEPS, DCS_ALL_VARIANTS, write);
    if (err != ESP_OK)
    {
        return err;
    }

    err = clear();
    if (err != ESP_OK)
    {
        return err;
    }

    if (backlight_pin_ != GPIO_NUM_NC)
    {
        (void)applyBacklightLevel(normal_contrast_);
    }
    display_on_ = true;

    return ESP_OK;
}

esp_err_t ST7789Driver::resetDisplay()
{
    return dcsResetPanel(reset_pin_);
}

esp_err_t ST7789Driver::configureBacklightPwm()
{
    return dcsConfigureBacklightPwm(backlight_pin_, &backlight_pwm_enabled_);
}

esp_err_t ST7789Driver::applyBacklightLevel(uint8_t contrast)
{
    return dcsApplyBacklightLevel(backlight_pin_, backlight_pwm_enabled_, contrast);
}

void *ST7789Driver::allocateDisplayBuffer(size_t size, bool require_dma, const char *buffer_name)
{
    if (size == 0U)
    {
        ESP_LOGE(TAG, "Cannot allocate zero-sized %s buffer", buffer_name);
        return nullptr;
    }

    void *buffer = nullptr;
    if (interface_ == ST7789Interface::I80 && i80_io_handle_ != nullptr)
    {
        uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#if CONFIG_SPIRAM
        if (PMHelpers::hasExternalRam() && !require_dma)
        {
            caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        }
#if SOC_PSRAM_DMA_CAPABLE
        if (PMHelpers::hasExternalRam() && require_dma)
        {
            caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA;
        }
#endif
#endif
        if (require_dma && ((caps & MALLOC_CAP_DMA) == 0U))
        {
            caps |= MALLOC_CAP_DMA;
        }
        buffer = esp_lcd_i80_alloc_draw_buffer(i80_io_handle_, size, caps);
        if (buffer == nullptr)
        {
            ESP_LOGE(TAG, "Failed to allocate %s buffer (%u bytes, caps=0x%08lx)", buffer_name,
                     static_cast<unsigned int>(size), static_cast<unsigned long>(caps));
        }
    }
    else
    {
        buffer = PMHelpers::heapCapsMallocPreferExternal(size, require_dma);
    }

    if (buffer == nullptr)
    {
        ESP_LOGE(TAG, "Failed to allocate %s buffer (%u bytes, require_dma=%s)", buffer_name,
                 static_cast<unsigned int>(size), require_dma ? "true" : "false");
    }
    return buffer;
}

void ST7789Driver::releaseRenderBuffers()
{
    if (render_buffer_ != nullptr)
    {
        heap_caps_free(render_buffer_);
        render_buffer_ = nullptr;
    }
    render_buffer_bytes_ = 0U;
}

esp_err_t ST7789Driver::allocateRenderBuffers()
{
    releaseRenderBuffers();

    render_buffer_ = static_cast<uint8_t *>(
        allocateDisplayBuffer(K_RENDER_BUFFER_BYTES, true, "render"));
    if (render_buffer_ == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    render_buffer_bytes_ = K_RENDER_BUFFER_BYTES;

    std::memset(render_buffer_, 0, render_buffer_bytes_);
    return ESP_OK;
}

esp_err_t ST7789Driver::writeCommand(uint8_t cmd)
{
    if (interface_ == ST7789Interface::I80)
    {
        if (i80_io_handle_ == nullptr)
        {
            return ESP_ERR_INVALID_STATE;
        }
        return esp_lcd_panel_io_tx_param(i80_io_handle_, static_cast<int>(cmd), nullptr, 0U);
    }

    if (spi_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    gpio_set_level(dc_pin_, 0);

    spi_transaction_t tx = {};
    tx.length = 8;
    tx.tx_buffer = &cmd;
    return spi_device_transmit(spi_handle_, &tx);
}

esp_err_t ST7789Driver::writeData(const uint8_t *data, size_t len)
{
    if (data == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (len == 0U)
    {
        return ESP_OK;
    }

    if (interface_ == ST7789Interface::I80)
    {
        if (i80_io_handle_ == nullptr)
        {
            return ESP_ERR_INVALID_STATE;
        }
        // i80 tx_param() is for command parameters. Keep payload small and polling.

        size_t offset = 0U;
        while (offset < len)
        {
            size_t chunk = len - offset;
            if (chunk > kI80ParamChunkBytes)
            {
                chunk = kI80ParamChunkBytes;
            }

            esp_err_t err = esp_lcd_panel_io_tx_param(i80_io_handle_, -1, data + offset, chunk);
            if (err != ESP_OK)
            {
                return err;
            }
            offset += chunk;
        }
        return ESP_OK;
    }

    if (spi_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    gpio_set_level(dc_pin_, 1);

    spi_transaction_t tx = {};
    tx.length = static_cast<uint32_t>(len * 8U);
    tx.tx_buffer = data;
#if CONFIG_SPIRAM
    if (PMHelpers::isExternalRamPointer(data))
    {
        tx.flags |= SPI_TRANS_DMA_USE_PSRAM;
    }
#endif
    return spi_device_transmit(spi_handle_, &tx);
}

esp_err_t ST7789Driver::writePixels(const uint8_t *data, size_t len)
{
    if (data == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (len == 0U)
    {
        return ESP_OK;
    }

    if (interface_ == ST7789Interface::I80)
    {
        if (i80_io_handle_ == nullptr)
        {
            return ESP_ERR_INVALID_STATE;
        }
        return esp_lcd_panel_io_tx_color(i80_io_handle_, -1, data, len);
    }

    return writeData(data, len);
}

esp_err_t ST7789Driver::writeCommandWithData(uint8_t cmd, const uint8_t *data, size_t len)
{
    esp_err_t err = writeCommand(cmd);
    if (err != ESP_OK || len == 0U)
    {
        return err;
    }
    return writeData(data, len);
}

esp_err_t ST7789Driver::setAddressWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (w == 0U || h == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const DcsAddressWindow window = dcsAddressWindow(x, y, w, h, x_offset_, y_offset_);
    esp_err_t err = writeCommandWithData(DcsCmd::CASET, window.columns, sizeof(window.columns));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeCommandWithData(DcsCmd::RASET, window.rows, sizeof(window.rows));
    if (err != ESP_OK)
    {
        return err;
    }

    return writeCommand(DcsCmd::RAMWR);
}

esp_err_t ST7789Driver::fillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (x >= width_ || y >= height_ || w == 0U || h == 0U)
    {
        return ESP_OK;
    }

    uint16_t draw_w = w;
    uint16_t draw_h = h;
    if (static_cast<uint32_t>(x) + draw_w > width_)
    {
        draw_w = static_cast<uint16_t>(width_ - x);
    }
    if (static_cast<uint32_t>(y) + draw_h > height_)
    {
        draw_h = static_cast<uint16_t>(height_ - y);
    }

    esp_err_t err = setAddressWindow(x, y, draw_w, draw_h);
    if (err != ESP_OK)
    {
        return err;
    }

    if (render_buffer_ == nullptr || render_buffer_bytes_ < 2U)
    {
        return ESP_ERR_INVALID_STATE;
    }

    size_t chunk_pixels = K_FILL_CHUNK_PIXELS;
    const size_t max_chunk_pixels = render_buffer_bytes_ / 2U;
    if (chunk_pixels > max_chunk_pixels)
    {
        chunk_pixels = max_chunk_pixels;
    }
    if (chunk_pixels == 0U)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    const uint8_t msb = static_cast<uint8_t>(color >> 8);
    const uint8_t lsb = static_cast<uint8_t>(color & 0xFFU);
    for (size_t i = 0; i < chunk_pixels; i++)
    {
        render_buffer_[(i * 2U)] = msb;
        render_buffer_[(i * 2U) + 1U] = lsb;
    }

    size_t remaining = static_cast<size_t>(draw_w) * static_cast<size_t>(draw_h);
    while (remaining > 0U)
    {
        const size_t send_pixels = (remaining < chunk_pixels) ? remaining : chunk_pixels;
        err = writePixels(render_buffer_, send_pixels * 2U);
        if (err != ESP_OK)
        {
            return err;
        }
        remaining -= send_pixels;
    }

    return ESP_OK;
}

esp_err_t ST7789Driver::pushFramebuffer(const uint8_t *framebuffer, size_t framebuffer_size,
                                        uint16_t framebuffer_stride)
{
    if (framebuffer == nullptr || framebuffer_stride == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t required_size = static_cast<size_t>(framebuffer_stride) * static_cast<size_t>(height_);
    if (framebuffer_size < required_size)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    uint16_t y = 0U;
    while (y < height_)
    {
        uint16_t rows = K_FRAME_PUSH_CHUNK_ROWS;
        if (static_cast<uint16_t>(y + rows) > height_)
        {
            rows = static_cast<uint16_t>(height_ - y);
        }

        esp_err_t err = setAddressWindow(0U, y, width_, rows);
        if (err != ESP_OK)
        {
            return err;
        }

        const size_t offset = static_cast<size_t>(y) * static_cast<size_t>(framebuffer_stride);
        const size_t chunk_bytes = static_cast<size_t>(rows) * static_cast<size_t>(framebuffer_stride);
        err = writePixels(framebuffer + offset, chunk_bytes);
        if (err != ESP_OK)
        {
            return err;
        }
        y = static_cast<uint16_t>(y + rows);
    }

    return ESP_OK;
}

} // namespace PMDisplay

