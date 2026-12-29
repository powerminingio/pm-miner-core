// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_ipv4_text.cpp
 * @brief Host tests for PMHelpers::formatIpv4()
 *
 * The status JSON and the display status each formatted lwIP addresses with their own
 * snprintf; they share this one now.
 */

#include "helpers/format/ipv4_text.h"
#include "host_test.h"

#include <cstdint>

TEST(first_octet_is_the_low_byte)
{
    // 192.168.1.163 as lwIP stores it on a little-endian target.
    char text[PMHelpers::kIpv4TextLength] = {};
    PMHelpers::formatIpv4(text, sizeof(text), 0xA301A8C0U);
    ASSERT_STREQ(text, "192.168.1.163");
}

TEST(the_longest_address_fits_the_buffer)
{
    char text[PMHelpers::kIpv4TextLength] = {};
    PMHelpers::formatIpv4(text, sizeof(text), 0xFFFFFFFFU);
    ASSERT_STREQ(text, "255.255.255.255");
    PMHelpers::formatIpv4(text, sizeof(text), 0U);
    ASSERT_STREQ(text, "0.0.0.0");
}

TEST(a_short_buffer_truncates_and_stays_terminated)
{
    char text[8] = {'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x'};
    PMHelpers::formatIpv4(text, sizeof(text), 0x0104A8C0U);
    ASSERT_STREQ(text, "192.168");
    PMHelpers::formatIpv4(text, 0U, 0U);
    ASSERT_STREQ(text, "192.168");
    PMHelpers::formatIpv4(nullptr, 16U, 0U);
}

PM_HOST_TEST_MAIN()
