// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_dhcp_hostname.cpp
 * @brief Host tests: which hostname a device uses (PMCore::effectiveDhcpHostname)
 *
 * The setup wizard sends its hostname field even when it was left blank, and
 * {"wifi":{"hostname":""}} is a valid request. Storing the empty name would leave the device
 * without a hostname and mDNS off, so an empty or invalid stored name means the board's own.
 */

#include "input_validation.h"
#include <cstring>
#include "host_test.h"

TEST(a_stored_name_wins_over_the_board_default)
{
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("miner-7", "bitcube"), "miner-7");
}

TEST(an_empty_or_missing_stored_name_is_the_board_default)
{
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("", "bitcube"), "bitcube");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname(nullptr, "bitcube"), "bitcube");
}

TEST(an_invalid_stored_name_is_the_board_default)
{
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("-leading", "bitcube"), "bitcube");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("has space", "bitcube"), "bitcube");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("under_score", "bitcube"), "bitcube");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("this-name-is-far-too-long-to-be-a-dhcp-hostname-at-all",
                                               "bitcube"),
                 "bitcube");
}

TEST(with_no_usable_board_default_the_device_has_no_name)
{
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("", ""), "");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("", nullptr), "");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname(nullptr, nullptr), "");
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("", "-bad-"), "");
    // A valid stored name needs no board default.
    ASSERT_STREQ(PMCore::effectiveDhcpHostname("miner-7", nullptr), "miner-7");
}

TEST(the_answer_is_one_of_the_arguments_not_a_copy)
{
    const char *stored = "miner-7";
    const char *board = "bitcube";
    ASSERT_TRUE(PMCore::effectiveDhcpHostname(stored, board) == stored);
    ASSERT_TRUE(PMCore::effectiveDhcpHostname("", board) == board);
}

PM_HOST_TEST_MAIN()
