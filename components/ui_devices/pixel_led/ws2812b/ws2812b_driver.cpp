// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ws2812b_driver.cpp
 * @brief WS2812B addressable RGB LED string driver (RMT peripheral)
 *
 * The RMT shapes every bit in hardware from symbol words (ws2812b_symbols.h), so a refresh
 * takes no CPU time while the frame goes out and never turns interrupts off. The GPIO
 * bit-bang it replaces held core 0's interrupts off for ~120 us per refresh.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ws2812b_driver.h"
#include "ws2812b_symbols.h"

#include "ui_devices/pixel_led/pixel_led_registry.h"
#include "core/generated/board_capacity.h"

#include "pm_hal/gpio_manager.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "soc/soc_caps.h"

#include <cstring>

static const char *TAG = "WS2812B";

namespace PMPixelLed
{

namespace
{

// One slot per LED string the board declares, at least one.
static constexpr uint8_t kMaxDriverInstances = static_cast<uint8_t>(kMaxPixelLedStrings);
static constexpr size_t kFrameWords = ws2812FrameWords(kMaxLedsPerString * kPixelLedGrbChannels);
// A whole frame sits in RMT memory, so interrupt latency (a flash write, other ISRs) cannot
// underrun it mid-frame: 4 LEDs take 97 words, 3 of the 4 TX blocks.
// shortcut: a frame over 4 blocks (more than 7 LEDs) refills from the ISR and can glitch under
// long interrupt latency; give such a board's channel with_dma.
static constexpr size_t kMaxRmtWords = static_cast<size_t>(SOC_RMT_MEM_WORDS_PER_CHANNEL) * 4U;
// The previous frame goes out in ~0.4 ms; waiting longer means the RMT is stuck.
static constexpr int kRefreshWaitMs = 10;

static Ws2812bDriver s_driver_pool[kMaxDriverInstances] = {};
static bool s_driver_slot_used[kMaxDriverInstances] = {};
// What the RMT reads while a frame goes out: in PSRAM, as no IRAM-safe ISR reads it.
EXT_RAM_BSS_ATTR static uint32_t s_symbol_pool[kMaxDriverInstances][kFrameWords] = {};

static bool s_registered = []()
{
    PixelLedRegistry::instance().registerDriver(
        "ws2812b", [](const BoardConfig::PixelLedStringConfig &cfg) -> IPixelLedDriver *
        {
            for (uint8_t index = 0U; index < kMaxDriverInstances; index++)
            {
                if (!s_driver_slot_used[index])
                {
                    if (s_driver_pool[index].allocateSlot(cfg, s_symbol_pool[index], kFrameWords))
                    {
                        s_driver_slot_used[index] = true;
                        return &s_driver_pool[index];
                    }
                }
            }
            return nullptr;
        });
    return true;
}();

/** The words in ws2812b_symbols.h are rmt_symbol_word_t as the IDF lays it out. */
bool symbolLayoutMatches()
{
    rmt_symbol_word_t symbol = {};
    symbol.level0 = 1U;
    symbol.duration0 = kWs2812T1hTicks;
    symbol.level1 = 0U;
    symbol.duration1 = kWs2812T1lTicks;
    return symbol.val == kWs2812Bit1;
}

/** RMT memory for a frame of @p words: whole 48-word blocks, all four at most. */
size_t rmtMemoryWords(size_t words)
{
    const size_t block = static_cast<size_t>(SOC_RMT_MEM_WORDS_PER_CHANNEL);
    const size_t rounded = (((words + block) - 1U) / block) * block;
    return (rounded < kMaxRmtWords) ? rounded : kMaxRmtWords;
}

} // namespace

Ws2812bDriver::Ws2812bDriver()
    : slot_allocated_(false), name_(nullptr), data_pin_(GPIO_NUM_NC), led_count_(0U), running_(false),
      channel_(nullptr), encoder_(nullptr), symbols_(nullptr), symbol_words_(0U)
{
    std::memset(grb_buffer_, 0, sizeof(grb_buffer_));
}

bool Ws2812bDriver::allocateSlot(const BoardConfig::PixelLedStringConfig &config, uint32_t *symbols,
                                 size_t symbol_words)
{
    if (slot_allocated_ || (symbols == nullptr))
    {
        return false;
    }

    name_ = config.name;
    data_pin_ = config.data_pin;
    led_count_ = config.led_count;
    if (led_count_ > kMaxLedsPerString)
    {
        led_count_ = static_cast<uint8_t>(kMaxLedsPerString);
    }
    symbols_ = symbols;
    symbol_words_ = symbol_words;

    std::memset(grb_buffer_, 0, sizeof(grb_buffer_));
    slot_allocated_ = true;
    (void)s_registered;
    return true;
}

const char *Ws2812bDriver::getName() const
{
    return (name_ != nullptr) ? name_ : "ws2812b";
}

void Ws2812bDriver::releaseRmt()
{
    if (channel_ != nullptr)
    {
        (void)rmt_disable(channel_);
        (void)rmt_del_channel(channel_);
        channel_ = nullptr;
    }
    if (encoder_ != nullptr)
    {
        (void)rmt_del_encoder(encoder_);
        encoder_ = nullptr;
    }
}

esp_err_t Ws2812bDriver::initialize()
{
    if (!slot_allocated_ || data_pin_ == GPIO_NUM_NC || led_count_ == 0U)
    {
        ESP_LOGE(TAG, "%s: invalid configuration (pin=%d, count=%u)", getName(),
                 static_cast<int>(data_pin_), static_cast<unsigned>(led_count_));
        return ESP_ERR_INVALID_ARG;
    }
    if (!symbolLayoutMatches())
    {
        ESP_LOGE(TAG, "%s: RMT symbol layout differs from ws2812b_symbols.h", getName());
        return ESP_ERR_INVALID_STATE;
    }

    auto &gpio = PMHAL::GPIOManager::instance();
    esp_err_t err = gpio.allocate(data_pin_, PMHAL::GPIOUsage::OUTPUT, getName());
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "%s: failed to allocate GPIO%d: %s", getName(), static_cast<int>(data_pin_),
                 esp_err_to_name(err));
        return err;
    }

    const size_t frame_words = ws2812FrameWords(static_cast<size_t>(led_count_) * kPixelLedGrbChannels);
    rmt_tx_channel_config_t channel_config = {};
    channel_config.gpio_num = data_pin_;
    channel_config.clk_src = RMT_CLK_SRC_DEFAULT;
    channel_config.resolution_hz = kWs2812RmtHz;
    channel_config.mem_block_symbols = rmtMemoryWords(frame_words);
    channel_config.trans_queue_depth = 1U;
    err = rmt_new_tx_channel(&channel_config, &channel_);
    if (err == ESP_OK)
    {
        const rmt_copy_encoder_config_t encoder_config = {};
        err = rmt_new_copy_encoder(&encoder_config, &encoder_);
    }
    if (err == ESP_OK)
    {
        err = rmt_enable(channel_);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "%s: RMT setup on GPIO%d failed: %s", getName(), static_cast<int>(data_pin_),
                 esp_err_to_name(err));
        releaseRmt();
        (void)gpio.free(data_pin_);
        return err;
    }

    ESP_LOGI(TAG, "%s: initialized on GPIO%d with %u LEDs (RMT, %u memory words)", getName(),
             static_cast<int>(data_pin_), static_cast<unsigned>(led_count_),
             static_cast<unsigned>(channel_config.mem_block_symbols));
    return ESP_OK;
}

esp_err_t Ws2812bDriver::start()
{
    running_ = true;
    esp_err_t err = clear();
    if (err != ESP_OK)
    {
        return err;
    }

    return refresh();
}

esp_err_t Ws2812bDriver::stop()
{
    if (running_ && data_pin_ != GPIO_NUM_NC)
    {
        clear();
        refresh();
        if (channel_ != nullptr)
        {
            (void)rmt_tx_wait_all_done(channel_, kRefreshWaitMs);  // the dark frame goes out
        }
    }
    releaseRmt();

    if (data_pin_ != GPIO_NUM_NC)
    {
        PMHAL::GPIOManager::instance().free(data_pin_);
    }

    running_ = false;
    return ESP_OK;
}

bool Ws2812bDriver::isRunning() const
{
    return running_;
}

esp_err_t Ws2812bDriver::setPixel(uint8_t index, const uint8_t grb[kPixelLedGrbChannels])
{
    if (grb == nullptr || index >= led_count_)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t offset = static_cast<size_t>(index) * kPixelLedGrbChannels;
    grb_buffer_[offset] = grb[0];
    grb_buffer_[offset + 1U] = grb[1];
    grb_buffer_[offset + 2U] = grb[2];
    return ESP_OK;
}

esp_err_t Ws2812bDriver::clear()
{
    std::memset(grb_buffer_, 0, static_cast<size_t>(led_count_) * kPixelLedGrbChannels);
    return ESP_OK;
}

esp_err_t Ws2812bDriver::refresh()
{
    if (!running_ || (channel_ == nullptr) || (encoder_ == nullptr) || (symbols_ == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }

    // The RMT reads the symbols while a frame goes out: the last one must be out first.
    esp_err_t err = rmt_tx_wait_all_done(channel_, kRefreshWaitMs);
    if (err != ESP_OK)
    {
        return err;
    }
    const size_t words = encodeWs2812Frame(grb_buffer_, static_cast<size_t>(led_count_) * kPixelLedGrbChannels,
                                           symbols_, symbol_words_);
    if (words == 0U)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    const rmt_transmit_config_t transmit_config = {};
    return rmt_transmit(channel_, encoder_, symbols_, words * sizeof(uint32_t), &transmit_config);
}

} // namespace PMPixelLed
