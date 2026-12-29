// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_bounded_copy.cpp
 * @brief Host tests for PMHelpers::copyBounded()
 */

#include "helpers/format/bounded_copy.h"
#include "host_test.h"

#include <cstring>

TEST(short_text_is_copied_and_the_rest_zeroed)
{
    char out[8];
    std::memset(out, 'x', sizeof(out));
    PMHelpers::copyBounded(out, sizeof(out), "abc");
    ASSERT_STREQ(out, "abc");
    for (size_t i = 3U; i < sizeof(out); i++)
    {
        ASSERT_EQ(out[i], '\0');
    }
}

TEST(long_text_is_truncated_and_terminated)
{
    char out[4] = {'x', 'x', 'x', 'x'};
    PMHelpers::copyBounded(out, sizeof(out), "abcdef");
    ASSERT_STREQ(out, "abc");
    PMHelpers::copyBounded(out, sizeof(out), "abc");
    ASSERT_STREQ(out, "abc");
}

TEST(null_source_gives_an_empty_string)
{
    char out[4] = {'x', 'x', 'x', 'x'};
    PMHelpers::copyBounded(out, sizeof(out), nullptr);
    ASSERT_EQ(out[0], '\0');
    ASSERT_EQ(out[1], 'x');
}

TEST(no_room_writes_nothing)
{
    char out[2] = {'x', 'x'};
    PMHelpers::copyBounded(out, 0U, "abc");
    ASSERT_EQ(out[0], 'x');
    PMHelpers::copyBounded(nullptr, 4U, "abc");
    PMHelpers::copyBounded(out, 1U, "abc");
    ASSERT_EQ(out[0], '\0');
    ASSERT_EQ(out[1], 'x');
}

PM_HOST_TEST_MAIN()
