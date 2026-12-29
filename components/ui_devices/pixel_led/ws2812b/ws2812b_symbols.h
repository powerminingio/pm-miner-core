// SPDX-License-Identifier: GPL-3.0-only
#pragma once

/**
 * @file ws2812b_symbols.h
 * @brief WS2812B bits as RMT symbol words (pure; the driver sends them, the host tests them)
 *
 * One RMT symbol word drives one WS2812B bit: level0 for duration0 ticks, then level1 for
 * duration1 ticks. As a 32-bit word (rmt_symbol_word_t.val on the little-endian S3):
 * duration0 in bits 0-14, level0 in bit 15, duration1 in bits 16-30, level1 in bit 31. The
 * driver checks that layout against the IDF type before it sends anything.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include <cstddef>
#include <cstdint>

namespace PMPixelLed
{

/** RMT tick rate the timings are counted in: 50 ns a tick. */
inline constexpr uint32_t kWs2812RmtHz = 20000000U;
inline constexpr uint32_t kWs2812T0hTicks = 8U;   ///< 400 ns high for a 0
inline constexpr uint32_t kWs2812T0lTicks = 17U;  ///< 850 ns low for a 0
inline constexpr uint32_t kWs2812T1hTicks = 16U;  ///< 800 ns high for a 1
inline constexpr uint32_t kWs2812T1lTicks = 9U;   ///< 450 ns low for a 1
/** Low after a frame before the LEDs latch it: newer WS2812B parts need over 280 us. */
inline constexpr uint32_t kWs2812ResetTicks = 6000U;  // 300 us, as two halves of one symbol

/** A symbol word: @p level0 for @p ticks0, then @p level1 for @p ticks1 (each under 2^15). */
constexpr uint32_t ws2812SymbolWord(bool level0, uint32_t ticks0, bool level1, uint32_t ticks1)
{
    return (ticks0 & 0x7FFFU) | (level0 ? 0x8000U : 0U) | ((ticks1 & 0x7FFFU) << 16U) |
           (level1 ? 0x80000000U : 0U);
}

inline constexpr uint32_t kWs2812Bit0 = ws2812SymbolWord(true, kWs2812T0hTicks, false, kWs2812T0lTicks);
inline constexpr uint32_t kWs2812Bit1 = ws2812SymbolWord(true, kWs2812T1hTicks, false, kWs2812T1lTicks);
inline constexpr uint32_t kWs2812Reset =
    ws2812SymbolWord(false, kWs2812ResetTicks / 2U, false, kWs2812ResetTicks / 2U);

/** Symbol words a frame of @p bytes GRB bytes takes: eight a byte, then the reset. */
constexpr size_t ws2812FrameWords(size_t bytes)
{
    return (bytes * 8U) + 1U;
}

/**
 * @brief @p bytes GRB bytes, most significant bit first, then the reset, into @p out
 * @return the words written, or 0 when @p out holds fewer than ws2812FrameWords(@p bytes)
 */
inline size_t encodeWs2812Frame(const uint8_t *grb, size_t bytes, uint32_t *out, size_t out_words)
{
    if ((grb == nullptr) || (out == nullptr) || (out_words < ws2812FrameWords(bytes)))
    {
        return 0U;
    }
    size_t word = 0U;
    for (size_t i = 0U; i < bytes; i++)
    {
        for (uint32_t bit = 0U; bit < 8U; bit++)
        {
            out[word] = ((grb[i] & (0x80U >> bit)) != 0U) ? kWs2812Bit1 : kWs2812Bit0;
            word++;
        }
    }
    out[word] = kWs2812Reset;
    return word + 1U;
}

} // namespace PMPixelLed
