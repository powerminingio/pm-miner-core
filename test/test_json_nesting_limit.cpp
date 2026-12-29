// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_json_nesting_limit.cpp
 * @brief Host tests: cJSON refuses a tree deeper than the firmware's nesting limit
 *
 * cJSON parses recursively. With its default limit of 1000 levels, a POST /api/gateway body of
 * about 300 nested "[" would overflow the httpd task's stack and panic the device. The limit comes
 * from CONFIG_CJSON_NESTING_LIMIT in sdkconfig.defaults, which test/CMakeLists.txt reads.
 */

#include "cJSON.h"
#include <cstddef>
#include <cstring>
#include "host_test.h"

namespace
{

/// The request-body cap of POST /api/gateway, plus the terminator.
constexpr size_t kBodyBytes = 1025U;

/// Writes `depth` opening brackets, then the same number of closing ones.
void nestedArrays(char *out, size_t out_size, size_t depth)
{
    ASSERT_TRUE(((depth * 2U) + 1U) <= out_size);
    std::memset(out, '[', depth);
    std::memset(out + depth, ']', depth);
    out[depth * 2U] = '\0';
}

bool parses(const char *text)
{
    cJSON *root = cJSON_Parse(text);
    const bool ok = (root != nullptr);
    cJSON_Delete(root);
    return ok;
}

} // namespace

TEST(the_limit_is_small_enough_for_a_task_stack)
{
    // About 64 bytes of stack per level on the device: 16 levels is 1 KB, 1000 would be 64 KB.
    ASSERT_TRUE(CJSON_NESTING_LIMIT >= 8);
    ASSERT_TRUE(CJSON_NESTING_LIMIT <= 32);
}

TEST(a_tree_at_the_limit_parses)
{
    char body[kBodyBytes] = {};
    nestedArrays(body, sizeof(body), static_cast<size_t>(CJSON_NESTING_LIMIT));
    ASSERT_TRUE(parses(body));
}

TEST(one_level_deeper_is_refused)
{
    char body[kBodyBytes] = {};
    nestedArrays(body, sizeof(body), static_cast<size_t>(CJSON_NESTING_LIMIT) + 1U);
    ASSERT_FALSE(parses(body));
}

TEST(a_request_body_full_of_brackets_is_refused)
{
    // The input that crashed the device: the brackets never have to close.
    char body[kBodyBytes] = {};
    std::memset(body, '[', sizeof(body) - 1U);
    ASSERT_FALSE(parses(body));

    std::memset(body, 0, sizeof(body));
    (void)std::strcpy(body, "{\"mining\":");
    std::memset(body + std::strlen(body), '[', 300U);
    ASSERT_FALSE(parses(body));
}

TEST(nested_objects_are_limited_like_arrays)
{
    char body[kBodyBytes] = {};
    size_t used = 0U;
    ASSERT_TRUE(((static_cast<size_t>(CJSON_NESTING_LIMIT) + 1U) * 5U) < sizeof(body));
    for (size_t level = 0U; level < (static_cast<size_t>(CJSON_NESTING_LIMIT) + 1U); level++)
    {
        (void)std::memcpy(body + used, "{\"a\":", 5U);
        used += 5U;
    }
    ASSERT_FALSE(parses(body));
}

TEST(the_deepest_settings_request_is_well_inside_the_limit)
{
    // config > display > touch > calibration > inputs[] > item: six levels below the root.
    ASSERT_TRUE(parses("{\"config\":{\"display\":{\"touch\":{\"calibration\":"
                       "{\"inputs\":[{\"name\":\"main_touch\",\"points\":[[1,2],[3,4]]}]}}}}}"));
    ASSERT_TRUE(parses("{\"pool\":{\"fallback\":{\"url\":\"stratum+tcp://a:1\"}}}"));
}

PM_HOST_TEST_MAIN()
