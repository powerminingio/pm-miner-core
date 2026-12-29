// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1370_algorithms.h
 * @brief Pure BM1370 encoding/selection algorithms
 *
 * Isolates deterministic register-encoding logic from hardware I/O so it can
 * be unit tested on host.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMAsic::BM1370Algo
{

/**
 * @brief Result of BM1370 PLL parameter selection.
 */
struct PllConfig
{
    uint8_t fb_divider;
    uint8_t refdiv;
    uint8_t postdiv1;
    uint8_t postdiv2;
    float actual_frequency_mhz;
    uint8_t vdo_scale;
    uint8_t postdiv_register;
    uint32_t register_value;
};

/**
 * @brief Reverse the bit order within each byte; the bytes stay in place (0x00000301 ->
 * 0x0000C080).
 */
uint32_t reverseBitsInEachByte(uint32_t value);

/**
 * @brief Compute BM1370 ticket mask value before per-byte bit reversal.
 *
 * Converts difficulty to the nearest lower power-of-two mask value:
 *   mask = floor_pow2(max(difficulty, 1)) - 1
 */
uint32_t computeTicketMaskValue(uint32_t difficulty);

/**
 * @brief Encode TICKET_MASK register value from pool difficulty.
 */
uint32_t encodeTicketMaskRegister(uint32_t difficulty);

/**
 * @brief Encode VERSION_MASK register value from Stratum version mask.
 *
 * BM1370 expects: 0x90000000 | ((mask >> 13) & 0xFFFF).
 */
uint32_t encodeVersionMaskRegister(uint32_t mask);

/**
 * @brief FAST_UART_CONFIG payload for 1 Mbaud operation.
 */
uint32_t fastUartRegisterValue();

/**
 * @brief Select PLL parameters and encode BM1370 PLL_PARAM register.
 */
PllConfig computePllConfig(float target_frequency_mhz);

} // namespace PMAsic::BM1370Algo
