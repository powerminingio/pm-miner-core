// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_ws2812b_symbols.cpp
 * @brief WS2812B bits as RMT symbol words: timing, bit order, reset and frame length
 */

#include "ui_devices/pixel_led/ws2812b/ws2812b_symbols.h"
#include "host_test.h"

#include <vector>

using namespace PMPixelLed;

namespace
{

uint32_t duration0(uint32_t word)
{
    return word & 0x7FFFU;
}
bool level0(uint32_t word)
{
    return (word & 0x8000U) != 0U;
}
uint32_t duration1(uint32_t word)
{
    return (word >> 16U) & 0x7FFFU;
}
bool level1(uint32_t word)
{
    return (word & 0x80000000U) != 0U;
}

} // namespace

TEST(bits_are_high_then_low_for_the_datasheet_times)
{
    // 50 ns ticks: a 0 is 400 ns high and 850 ns low, a 1 is 800 ns high and 450 ns low.
    ASSERT_TRUE(level0(kWs2812Bit0) && !level1(kWs2812Bit0));
    ASSERT_EQ(duration0(kWs2812Bit0) * 50U, 400U);
    ASSERT_EQ(duration1(kWs2812Bit0) * 50U, 850U);
    ASSERT_TRUE(level0(kWs2812Bit1) && !level1(kWs2812Bit1));
    ASSERT_EQ(duration0(kWs2812Bit1) * 50U, 800U);
    ASSERT_EQ(duration1(kWs2812Bit1) * 50U, 450U);
}

TEST(the_reset_holds_the_line_low_past_280_microseconds)
{
    ASSERT_TRUE(!level0(kWs2812Reset) && !level1(kWs2812Reset));
    ASSERT_TRUE(((duration0(kWs2812Reset) + duration1(kWs2812Reset)) * 50U) > 280000U);
}

TEST(bytes_go_out_most_significant_bit_first_then_the_reset)
{
    const uint8_t grb[2] = {0xA0U, 0x01U};
    uint32_t out[17] = {};
    ASSERT_EQ(encodeWs2812Frame(grb, 2U, out, 17U), 17U);
    const uint8_t expected[16] = {1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    for (size_t i = 0U; i < 16U; i++)
    {
        ASSERT_EQ(out[i], (expected[i] != 0U) ? kWs2812Bit1 : kWs2812Bit0);
    }
    ASSERT_EQ(out[16], kWs2812Reset);
}

TEST(a_frame_is_24_words_a_led_plus_the_reset)
{
    for (size_t leds : {static_cast<size_t>(1U), static_cast<size_t>(4U), static_cast<size_t>(64U)})
    {
        const std::vector<uint8_t> grb(leds * 3U, 0x5AU);
        std::vector<uint32_t> out(ws2812FrameWords(grb.size()));
        ASSERT_EQ(out.size(), (leds * 24U) + 1U);
        ASSERT_EQ(encodeWs2812Frame(grb.data(), grb.size(), out.data(), out.size()), out.size());
    }
}

TEST(a_buffer_too_small_writes_nothing)
{
    const uint8_t grb[3] = {1U, 2U, 3U};
    uint32_t out[24] = {};
    ASSERT_EQ(encodeWs2812Frame(grb, 3U, out, 24U), 0U);
    ASSERT_EQ(out[0], 0U);
    ASSERT_EQ(encodeWs2812Frame(nullptr, 3U, out, 24U), 0U);
}

PM_HOST_TEST_MAIN()
