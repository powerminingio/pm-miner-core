// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1370_algorithms.cpp
 * @brief Pure BM1370 encoding/selection algorithms
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bm1370_algorithms.h"
#include <climits>
#include <cfloat>
#include <cmath>

namespace PMAsic::BM1370Algo
{

namespace
{

/// The PLL: 25 MHz / reference divider * feedback divider is the oscillator, which two post
/// dividers bring down to the hash clock.
constexpr float K_CRYSTAL_MHZ = 25.0f;
constexpr uint8_t K_REFERENCE_DIVIDERS[] = {2U, 1U};
constexpr long K_FEEDBACK_MIN = 160;
constexpr long K_FEEDBACK_MAX = 239;

/// Differences below this are rounding.
constexpr float K_SAME_MHZ = 0.0001f;

struct PostDividers
{
    uint8_t first;
    uint8_t second;
};

/// Every product the two post dividers can make, ascending. The first must be the larger one; of
/// two pairs with the same product, the one with the larger first divider is listed.
constexpr PostDividers K_POST_DIVIDERS[] = {
    {2, 1}, {3, 1}, {4, 1}, {5, 1}, {6, 1}, {7, 1}, {4, 2}, {5, 2}, {6, 2}, {7, 2},
    {5, 3}, {6, 3}, {5, 4}, {7, 3}, {6, 4}, {7, 4}, {6, 5}, {7, 5}, {7, 6},
};

} // namespace

uint32_t reverseBitsInEachByte(uint32_t value)
{
    value = ((value & 0x0F0F0F0FU) << 4U) | ((value >> 4U) & 0x0F0F0F0FU);
    value = ((value & 0x33333333U) << 2U) | ((value >> 2U) & 0x33333333U);
    return ((value & 0x55555555U) << 1U) | ((value >> 1U) & 0x55555555U);
}

uint32_t computeTicketMaskValue(uint32_t difficulty)
{
    uint32_t rounded = 1U;
    while (true)
    {
        uint64_t next = static_cast<uint64_t>(rounded) << 1;
        if (next > static_cast<uint64_t>(difficulty) || next > 0xFFFFFFFFULL)
        {
            break;
        }
        rounded = static_cast<uint32_t>(next);
    }
    return rounded - 1U;
}

uint32_t encodeTicketMaskRegister(uint32_t difficulty)
{
    return reverseBitsInEachByte(computeTicketMaskValue(difficulty));
}

uint32_t encodeVersionMaskRegister(uint32_t mask)
{
    const uint32_t versions_to_roll = mask >> 13;
    return 0x90000000U | (versions_to_roll & 0xFFFFU);
}

uint32_t fastUartRegisterValue()
{
    return 0x11300200U;
}

PllConfig computePllConfig(float target_frequency_mhz)
{
    // What an unreachable target gets.
    PllConfig best = {};
    best.fb_divider = static_cast<uint8_t>(K_FEEDBACK_MIN);
    best.refdiv = 1U;
    best.postdiv1 = 1U;
    best.postdiv2 = 1U;
    best.actual_frequency_mhz = K_CRYSTAL_MHZ * static_cast<float>(K_FEEDBACK_MIN);
    float best_oscillator_mhz = best.actual_frequency_mhz;
    float best_error_mhz = FLT_MAX;

    // Closest to the target wins, then the slowest oscillator, then the smallest post dividers.
    // The last needs no comparison: the table is ascending.
    for (const uint8_t reference : K_REFERENCE_DIVIDERS)
    {
        for (const PostDividers &post : K_POST_DIVIDERS)
        {
            const float post_product = static_cast<float>(post.first * post.second);
            const float mhz_per_feedback = K_CRYSTAL_MHZ / static_cast<float>(reference);
            const long feedback = lroundf(target_frequency_mhz * post_product / mhz_per_feedback);
            if ((feedback < K_FEEDBACK_MIN) || (feedback > K_FEEDBACK_MAX))
            {
                continue;
            }

            const float oscillator_mhz = mhz_per_feedback * static_cast<float>(feedback);
            const float actual_mhz = oscillator_mhz / post_product;
            const float error_mhz = fabsf(actual_mhz - target_frequency_mhz);
            const bool closer = error_mhz < (best_error_mhz - K_SAME_MHZ);
            const bool as_close = error_mhz < (best_error_mhz + K_SAME_MHZ);
            if (closer || (as_close && (oscillator_mhz < (best_oscillator_mhz - K_SAME_MHZ))))
            {
                best.fb_divider = static_cast<uint8_t>(feedback);
                best.refdiv = reference;
                best.postdiv1 = post.first;
                best.postdiv2 = post.second;
                best.actual_frequency_mhz = actual_mhz;
                best_oscillator_mhz = oscillator_mhz;
                best_error_mhz = error_mhz;
            }
        }
    }

    best.vdo_scale = (best_oscillator_mhz >= 2400.0f) ? 0x50U : 0x40U;
    best.postdiv_register =
        static_cast<uint8_t>(((best.postdiv1 - 1U) << 4U) | (best.postdiv2 - 1U));
    best.register_value = (static_cast<uint32_t>(best.vdo_scale) << 24U) |
                          (static_cast<uint32_t>(best.fb_divider) << 16U) |
                          (static_cast<uint32_t>(best.refdiv) << 8U) |
                          static_cast<uint32_t>(best.postdiv_register);
    return best;
}

} // namespace PMAsic::BM1370Algo
