// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ssd1306_driver.cpp
 * @brief SSD1306 OLED Display Driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ssd1306_driver.h"
#include "helpers/memory/heap_caps_helper.h"
#include "ui_devices/display/display_registry.h"
#include "core/generated/board_capacity.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <array>
#include <cstring>
#include <optional>

static const char *TAG = "SSD1306";
static constexpr uint8_t kI2CAddressMin = 0x08;
static constexpr uint8_t kI2CAddressMax = 0x77;
static constexpr uint8_t kProvisioningDimContrast = 0x40U;
static constexpr size_t kFramebufferI2cChunkSize = 128U;

namespace PMDisplay
{

// ===== Auto-registration =====

static bool s_registered = []()
{
    DisplayRegistry::instance().registerDriver(
        "ssd1306", [](const BoardConfig::DisplayConfig &cfg) -> IDisplayDriver *
        {
            // One slot per display the board declares, at least one.
            static constexpr size_t kPoolSize =
                (BoardConfig::kDisplayConfigCount > 0U) ? BoardConfig::kDisplayConfigCount : 1U;
            static std::array<std::optional<SSD1306Driver>, kPoolSize> s_pool;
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

SSD1306Driver::SSD1306Driver(const BoardConfig::DisplayConfig &config)
{
    if (config.name != nullptr)
    {
        name_ = config.name;
    }
    if (config.i2c_bus != nullptr)
    {
        i2c_bus_id_ = config.i2c_bus;
    }
    i2c_address_ = config.i2c_address;
    if (config.width > 0)
    {
        width_ = config.width;
    }
    if (config.height > 0)
    {
        height_ = config.height;
    }
}

SSD1306Driver::~SSD1306Driver()
{
    if (running_)
    {
        stop();
    }
    releaseRenderBuffers();
}

void *SSD1306Driver::allocateDisplayBuffer(size_t size, const char *buffer_name)
{
    if (size == 0U)
    {
        ESP_LOGE(TAG, "Cannot allocate zero-sized %s buffer", buffer_name);
        return nullptr;
    }

    void *ptr = PMHelpers::heapCapsMallocPreferExternal(size, false);
    if (ptr == nullptr)
    {
        ESP_LOGE(TAG, "Failed to allocate %s buffer (%u bytes)", buffer_name,
                 static_cast<unsigned int>(size));
    }
    return ptr;
}

void SSD1306Driver::releaseRenderBuffers()
{
    if (framebuffer_ != nullptr)
    {
        heap_caps_free(framebuffer_);
        framebuffer_ = nullptr;
    }
    if (tx_chunk_buffer_ != nullptr)
    {
        heap_caps_free(tx_chunk_buffer_);
        tx_chunk_buffer_ = nullptr;
    }
    framebuffer_size_ = 0U;
    tx_chunk_buffer_size_ = 0U;
}

esp_err_t SSD1306Driver::allocateRenderBuffers()
{
    releaseRenderBuffers();

    const uint8_t pages = static_cast<uint8_t>(height_ / 8U);
    if (pages == 0U || width_ == 0U)
    {
        ESP_LOGE(TAG, "Invalid geometry for framebuffer allocation: %ux%u", width_, height_);
        return ESP_ERR_INVALID_ARG;
    }

    framebuffer_size_ = static_cast<size_t>(width_) * static_cast<size_t>(pages);
    tx_chunk_buffer_size_ = kFramebufferI2cChunkSize + 1U;

    framebuffer_ = static_cast<uint8_t *>(allocateDisplayBuffer(framebuffer_size_, "framebuffer"));
    tx_chunk_buffer_ =
        static_cast<uint8_t *>(allocateDisplayBuffer(tx_chunk_buffer_size_, "I2C tx chunk"));

    if (framebuffer_ == nullptr || tx_chunk_buffer_ == nullptr)
    {
        releaseRenderBuffers();
        return ESP_ERR_NO_MEM;
    }

    std::memset(framebuffer_, 0, framebuffer_size_);
    std::memset(tx_chunk_buffer_, 0, tx_chunk_buffer_size_);
    return ESP_OK;
}

// ===== IComponent Interface =====

const char *SSD1306Driver::getName() const
{
    return name_;
}

esp_err_t SSD1306Driver::initialize()
{
    ESP_LOGI(TAG, "Initializing SSD1306 display: %s (bus=%s, addr=0x%02X, %ux%u)", name_,
             i2c_bus_id_ ? i2c_bus_id_ : "null", i2c_address_, width_, height_);

    // Get I2C bus
    if (i2c_bus_id_ == nullptr)
    {
        ESP_LOGE(TAG, "I2C bus ID is null");
        return ESP_ERR_INVALID_ARG;
    }
    if (i2c_address_ < kI2CAddressMin || i2c_address_ > kI2CAddressMax)
    {
        ESP_LOGE(TAG, "Invalid I2C address 0x%02X (must be 0x08..0x77)", i2c_address_);
        return ESP_ERR_INVALID_ARG;
    }

    i2c_bus_ = PMHAL::I2CBus::get(i2c_bus_id_);
    if (i2c_bus_ == nullptr)
    {
        ESP_LOGE(TAG, "I2C bus '%s' not found", i2c_bus_id_);
        return ESP_ERR_NOT_FOUND;
    }

    // Add device to I2C bus
    esp_err_t err = i2c_bus_->addDevice(i2c_address_, &dev_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to add I2C device: %s", esp_err_to_name(err));
        return err;
    }

    err = allocateRenderBuffers();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to allocate display buffers: %s", esp_err_to_name(err));
        return err;
    }

    // Initialize display hardware
    err = initDisplay();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize display: %s", esp_err_to_name(err));
        return err;
    }

    // Clear display
    clear();
    err = sendFramebuffer();
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to clear display: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "SSD1306 display initialized");
    return ESP_OK;
}

esp_err_t SSD1306Driver::start()
{
    if (running_)
    {
        return ESP_OK;
    }

    // Power on display
    esp_err_t err = setPower(true);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to power on display: %s", esp_err_to_name(err));
    }

    running_ = true;
    ESP_LOGI(TAG, "SSD1306 display started");
    return ESP_OK;
}

esp_err_t SSD1306Driver::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    running_ = false;

    // Power off display
    setPower(false);

    ESP_LOGI(TAG, "SSD1306 display stopped");
    return ESP_OK;
}

bool SSD1306Driver::isRunning() const
{
    return running_;
}

// ===== IDisplayDriver Interface =====

esp_err_t SSD1306Driver::clear()
{
    if (framebuffer_ == nullptr || framebuffer_size_ == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    std::memset(framebuffer_, 0, framebuffer_size_);
    return ESP_OK;
}

esp_err_t SSD1306Driver::refresh()
{
    return sendFramebuffer();
}

esp_err_t SSD1306Driver::setPower(bool on)
{
    esp_err_t err = sendCommand(on ? SSD1306Cmd::DISPLAY_ON : SSD1306Cmd::DISPLAY_OFF);
    if (err == ESP_OK)
    {
        display_on_ = on;
        if (on)
        {
            const uint8_t target =
                provisioning_contrast_active_ ? kProvisioningDimContrast : normal_contrast_;
            (void)applyContrastImmediate(target);
        }
    }
    return err;
}

esp_err_t SSD1306Driver::setContrast(uint8_t contrast)
{
    normal_contrast_ = contrast;
    if (provisioning_contrast_active_)
    {
        return ESP_OK;
    }
    return applyContrastImmediate(normal_contrast_);
}

esp_err_t SSD1306Driver::applyContrastImmediate(uint8_t contrast)
{
    uint8_t cmds[] = {SSD1306Cmd::SET_CONTRAST, contrast};
    return sendCommands(cmds, sizeof(cmds));
}

esp_err_t SSD1306Driver::setProvisioningDim(bool dim)
{
    if (dim)
    {
        if (!provisioning_contrast_active_)
        {
            (void)applyContrastImmediate(kProvisioningDimContrast);
            provisioning_contrast_active_ = true;
        }
    }
    else if (provisioning_contrast_active_)
    {
        (void)applyContrastImmediate(normal_contrast_);
        provisioning_contrast_active_ = false;
    }
    else
    {
        // Not dimmed: nothing to undo.
    }
    return ESP_OK;
}

esp_err_t SSD1306Driver::showFrame(const DisplayRenderFrame &frame)
{
    if (frame.framebuffer == nullptr || frame.framebuffer_format != DisplayFramebufferFormat::MONO_VLSB)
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
    if (framebuffer_ == nullptr || framebuffer_size_ < expected_size)
    {
        return ESP_ERR_INVALID_STATE;
    }

    std::memcpy(framebuffer_, frame.framebuffer, expected_size);
    return ESP_OK;
}

// ===== I2C Communication =====

esp_err_t SSD1306Driver::sendCommand(uint8_t cmd)
{
    // I2C protocol for SSD1306: control byte 0x00 = command, then command byte
    uint8_t buf[2] = {0x00, cmd};
    return i2c_bus_->write(dev_handle_, buf, sizeof(buf));
}

esp_err_t SSD1306Driver::sendCommands(const uint8_t *cmds, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        esp_err_t err = sendCommand(cmds[i]);
        if (err != ESP_OK)
        {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t SSD1306Driver::sendFramebuffer()
{
    if (framebuffer_ == nullptr || tx_chunk_buffer_ == nullptr || framebuffer_size_ == 0U ||
        tx_chunk_buffer_size_ <= 1U)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Set column address range: 0 to 127
    uint8_t col_cmd[] = {SSD1306Cmd::SET_COLUMN_ADDR, 0, static_cast<uint8_t>(width_ - 1)};
    esp_err_t err = sendCommands(col_cmd, sizeof(col_cmd));
    if (err != ESP_OK)
    {
        return err;
    }

    // Set page address range: 0 to (pages-1)
    const uint8_t pages = static_cast<uint8_t>(height_ / 8U);
    uint8_t page_cmd[] = {SSD1306Cmd::SET_PAGE_ADDR, 0, static_cast<uint8_t>(pages - 1)};
    err = sendCommands(page_cmd, sizeof(page_cmd));
    if (err != ESP_OK)
    {
        return err;
    }

    // Send framebuffer data in chunks (I2C has limited transaction size)
    // Control byte 0x40 = data stream
    const size_t chunk_payload_size = tx_chunk_buffer_size_ - 1U;
    tx_chunk_buffer_[0] = 0x40; // Data control byte

    const size_t fb_size = framebuffer_size_;
    for (size_t offset = 0; offset < fb_size; offset += chunk_payload_size)
    {
        size_t remaining = fb_size - offset;
        size_t send_len = (remaining < chunk_payload_size) ? remaining : chunk_payload_size;
        std::memcpy(&tx_chunk_buffer_[1], &framebuffer_[offset], send_len);
        err = i2c_bus_->write(dev_handle_, tx_chunk_buffer_, send_len + 1U);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    return ESP_OK;
}

esp_err_t SSD1306Driver::initDisplay()
{
    // COM pin config: 0x02 = sequential for 128x32, 0x12 = alternative for 128x64
    const uint8_t com_pins = (height_ <= 32) ? 0x02 : 0x12;

    const uint8_t init_cmds[] = {
        SSD1306Cmd::DISPLAY_OFF,
        SSD1306Cmd::SET_CLOCK_DIV,
        0x80,
        SSD1306Cmd::SET_MUX_RATIO,
        static_cast<uint8_t>(height_ - 1),
        SSD1306Cmd::SET_DISPLAY_OFFSET,
        0x00,
        SSD1306Cmd::SET_START_LINE,
        SSD1306Cmd::CHARGE_PUMP,
        0x14,
        SSD1306Cmd::SET_MEMORY_MODE,
        0x00,                         // Horizontal addressing mode
        SSD1306Cmd::SET_SEG_REMAP,    // Column address 0 = SEG0
        SSD1306Cmd::SET_COM_SCAN_INC, // COM0 -> COM[N-1] scan
        SSD1306Cmd::SET_COM_PINS,
        com_pins,
        SSD1306Cmd::SET_CONTRAST,
        0xCF,
        SSD1306Cmd::SET_PRECHARGE,
        0xF1,
        SSD1306Cmd::SET_VCOMH_DESELECT,
        0x40,
        SSD1306Cmd::ENTIRE_DISPLAY_RAM,
        SSD1306Cmd::NORMAL_DISPLAY,
    };

    return sendCommands(init_cmds, sizeof(init_cmds));
}

} // namespace PMDisplay

