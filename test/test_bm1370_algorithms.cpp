// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_bm1370_algorithms.cpp
 * @brief Host-based tests for BM1370 algorithm encodings
 */

#include "bm1370/bm1370_algorithms.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"

static uint8_t referenceReverseBits8(uint8_t value)
{
    uint8_t reversed = 0;
    for (int bit = 0; bit < 8; bit++)
    {
        if ((value & (1U << bit)) != 0U)
        {
            reversed = static_cast<uint8_t>(reversed | (1U << (7 - bit)));
        }
    }
    return reversed;
}

static uint32_t referenceTicketMaskRegister(uint32_t difficulty)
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

    uint32_t mask_value = rounded - 1U;
    uint32_t encoded = 0;
    for (int i = 0; i < 4; i++)
    {
        uint8_t byte = static_cast<uint8_t>((mask_value >> (i * 8)) & 0xFFU);
        uint8_t reversed = referenceReverseBits8(byte);
        encoded |= static_cast<uint32_t>(reversed) << (i * 8);
    }
    return encoded;
}

static float referenceMinPllError(float target_frequency_mhz)
{
    float min_error = 1e9f;
    for (uint8_t ref = 1; ref <= 2; ref++)
    {
        for (uint8_t pd1 = 1; pd1 <= 7; pd1++)
        {
            for (uint8_t pd2 = 1; pd2 <= 7; pd2++)
            {
                if (pd1 <= pd2)
                {
                    continue;
                }

                float divider =
                    static_cast<float>(ref) * static_cast<float>(pd1) * static_cast<float>(pd2);
                for (uint16_t fb = 160; fb <= 239; fb++)
                {
                    float actual = 25.0f * static_cast<float>(fb) / divider;
                    float error = fabsf(actual - target_frequency_mhz);
                    if (error < min_error)
                    {
                        min_error = error;
                    }
                }
            }
        }
    }
    return min_error;
}

TEST(reverse_bits_examples_match_reference)
{
    for (uint32_t value = 0U; value <= 0xFFU; value++)
    {
        ASSERT_EQ(PMAsic::BM1370Algo::reverseBitsInEachByte(value),
                  static_cast<uint32_t>(referenceReverseBits8(static_cast<uint8_t>(value))));
    }
    ASSERT_EQ(PMAsic::BM1370Algo::reverseBitsInEachByte(0x01020384U), 0x8040C021U);
}

TEST(ticket_mask_reference_examples)
{
    // Reference values from ESP-Miner BM1370 ticket-mask encoding.
    ASSERT_EQ(PMAsic::BM1370Algo::encodeTicketMaskRegister(1), 0x00000000U);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeTicketMaskRegister(256), 0x000000FFU);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeTicketMaskRegister(512), 0x000080FFU);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeTicketMaskRegister(1024), 0x0000C0FFU);
}

TEST(ticket_mask_value_boundaries)
{
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(0), 0x00000000U);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(1), 0x00000000U);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(2), 0x00000001U);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(3), 0x00000001U);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(4), 0x00000003U);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(1023), 0x000001FFU);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(1024), 0x000003FFU);
    ASSERT_EQ(PMAsic::BM1370Algo::computeTicketMaskValue(0xFFFFFFFFU), 0x7FFFFFFFU);
}

TEST(ticket_mask_matches_independent_reference)
{
    uint32_t x = 0x12345678U;
    for (int i = 0; i < 5000; i++)
    {
        x = x * 1664525U + 1013904223U;
        uint32_t difficulty = x;
        ASSERT_EQ(PMAsic::BM1370Algo::encodeTicketMaskRegister(difficulty),
                  referenceTicketMaskRegister(difficulty));
    }
}

TEST(ticket_mask_value_shape_property)
{
    uint32_t x = 0xCAFEBABEU;
    for (int i = 0; i < 5000; i++)
    {
        x = x * 1103515245U + 12345U;
        uint32_t difficulty = x;
        uint32_t mask = PMAsic::BM1370Algo::computeTicketMaskValue(difficulty);

        // mask must have contiguous low bits set: mask = 2^k - 1.
        ASSERT_TRUE(((mask + 1U) & mask) == 0U);

        if (difficulty == 0U)
        {
            ASSERT_EQ(mask, 0U);
        }
        else
        {
            ASSERT_TRUE((mask + 1U) <= difficulty);
        }
    }
}

TEST(version_mask_register_encoding)
{
    ASSERT_EQ(PMAsic::BM1370Algo::encodeVersionMaskRegister(0x00000000U), 0x90000000U);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeVersionMaskRegister(0x1FFFE000U), 0x9000FFFFU);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeVersionMaskRegister(0xFFFFFFFFU), 0x9000FFFFU);
    ASSERT_EQ(PMAsic::BM1370Algo::encodeVersionMaskRegister(0x00002000U), 0x90000001U);
}

TEST(version_mask_matches_formula_for_random_values)
{
    uint32_t x = 0x9E3779B9U;
    for (int i = 0; i < 5000; i++)
    {
        x = x * 1664525U + 1013904223U;
        uint32_t mask = x;
        uint32_t expected = 0x90000000U | ((mask >> 13) & 0xFFFFU);
        ASSERT_EQ(PMAsic::BM1370Algo::encodeVersionMaskRegister(mask), expected);
    }
}

TEST(fast_uart_register_encoding)
{
    ASSERT_EQ(PMAsic::BM1370Algo::fastUartRegisterValue(), 0x11300200U);
}

TEST(pll_known_vector_485mhz)
{
    PMAsic::BM1370Algo::PllConfig cfg = PMAsic::BM1370Algo::computePllConfig(485.0f);
    ASSERT_EQ(cfg.fb_divider, 194);
    ASSERT_EQ(cfg.refdiv, 2);
    ASSERT_EQ(cfg.postdiv1, 5);
    ASSERT_EQ(cfg.postdiv2, 1);
    ASSERT_EQ(cfg.register_value, 0x50C20240U);
    ASSERT_NEAR(cfg.actual_frequency_mhz, 485.0f, 0.0001f);
}

TEST(pll_selection_is_valid_and_globally_optimal)
{
    float targets[] = {50.0f, 100.0f, 150.0f, 200.0f, 300.0f, 450.0f, 485.0f, 600.0f, 800.0f};

    for (float target : targets)
    {
        PMAsic::BM1370Algo::PllConfig cfg = PMAsic::BM1370Algo::computePllConfig(target);

        ASSERT_TRUE(cfg.fb_divider >= 160 && cfg.fb_divider <= 239);
        ASSERT_TRUE(cfg.refdiv >= 1 && cfg.refdiv <= 2);
        ASSERT_TRUE(cfg.postdiv1 >= 1 && cfg.postdiv1 <= 7);
        ASSERT_TRUE(cfg.postdiv2 >= 1 && cfg.postdiv2 <= 7);
        ASSERT_TRUE(cfg.postdiv1 > cfg.postdiv2);

        float actual = 25.0f * static_cast<float>(cfg.fb_divider) /
                       (static_cast<float>(cfg.refdiv) * static_cast<float>(cfg.postdiv1) *
                        static_cast<float>(cfg.postdiv2));
        ASSERT_NEAR(cfg.actual_frequency_mhz, actual, 0.0001f);

        float min_error = referenceMinPllError(target);
        float cfg_error = fabsf(cfg.actual_frequency_mhz - target);
        ASSERT_TRUE(cfg_error <= (min_error + 0.0001f));

        uint8_t expected_vdo = ((25.0f * static_cast<float>(cfg.fb_divider) /
                                 static_cast<float>(cfg.refdiv)) >= 2400.0f)
                                   ? 0x50U
                                   : 0x40U;
        uint8_t expected_postdiv = static_cast<uint8_t>(((cfg.postdiv1 - 1U) & 0x0FU) << 4 |
                                                        ((cfg.postdiv2 - 1U) & 0x0FU));
        uint32_t expected_reg = (static_cast<uint32_t>(expected_vdo) << 24) |
                                (static_cast<uint32_t>(cfg.fb_divider) << 16) |
                                (static_cast<uint32_t>(cfg.refdiv) << 8) |
                                static_cast<uint32_t>(expected_postdiv);

        ASSERT_EQ(cfg.vdo_scale, expected_vdo);
        ASSERT_EQ(cfg.postdiv_register, expected_postdiv);
        ASSERT_EQ(cfg.register_value, expected_reg);
    }
}

TEST(pll_ties_take_the_slowest_oscillator_then_the_smallest_post_dividers)
{
    // 400 MHz is exact as 2000 / 5, 2400 / 6 and 4000 / 10. 406.25 MHz needs a product of 6, which
    // both 6 x 1 and 3 x 2 make: the larger first divider is used.
    const PMAsic::BM1370Algo::PllConfig cfg = PMAsic::BM1370Algo::computePllConfig(400.0f);
    ASSERT_EQ(cfg.register_value, 0x40A00240U);
    const PMAsic::BM1370Algo::PllConfig six = PMAsic::BM1370Algo::computePllConfig(406.25f);
    ASSERT_EQ(six.postdiv1, 6);
    ASSERT_EQ(six.postdiv2, 1);
}

TEST(pll_random_targets_globally_optimal)
{
    uint32_t x = 0xA5A5A5A5U;
    for (int i = 0; i < 200; i++)
    {
        x = x * 1664525U + 1013904223U;
        float target = 50.0f + static_cast<float>(x % 751U); // [50..800]

        PMAsic::BM1370Algo::PllConfig cfg = PMAsic::BM1370Algo::computePllConfig(target);
        float min_error = referenceMinPllError(target);
        float cfg_error = fabsf(cfg.actual_frequency_mhz - target);
        ASSERT_TRUE(cfg_error <= (min_error + 0.0001f));
    }
}

PM_HOST_TEST_MAIN()
