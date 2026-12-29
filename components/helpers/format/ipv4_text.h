// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ipv4_text.h
 * @brief An lwIP IPv4 address as dotted-decimal text
 *
 * The one IPv4 formatter for the status JSON (station, gateway, DNS and setup-hotspot addresses)
 * and the display status.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace PMHelpers
{

/// "255.255.255.255" plus the terminator.
inline constexpr size_t kIpv4TextLength = 16U;

/**
 * @brief Write @p addr as "a.b.c.d" into @p out (truncated to @p out_len, always terminated)
 *
 * @p addr is in lwIP order (`ip4_addr_t::addr`, `esp_ip4_addr_t::addr`): network byte order,
 * so the first octet is the low byte on the little-endian ESP32.
 */
inline void formatIpv4(char *out, size_t out_len, uint32_t addr)
{
    if ((out == nullptr) || (out_len == 0U))
    {
        return;
    }

    (void)std::snprintf(out, out_len, "%lu.%lu.%lu.%lu",
                        static_cast<unsigned long>(addr & 0xFFU),
                        static_cast<unsigned long>((addr >> 8) & 0xFFU),
                        static_cast<unsigned long>((addr >> 16) & 0xFFU),
                        static_cast<unsigned long>((addr >> 24) & 0xFFU));
}

} // namespace PMHelpers
