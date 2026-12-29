// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file host_test.h
 * @brief Shared minimal harness for host tests
 *
 * Every suite in test/ uses it (HostTestHarnessTests in test_system_integration.py checks
 * that none defines its own TEST / ASSERT_* / EXPECT_* or main()). Use PM_HOST_TEST_MAIN()
 * once per executable to emit main().
 */

#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace pm_host_test
{

struct TestEntry
{
    const char *name;
    void (*fn)();
};

constexpr int MAX_TESTS = 256;

inline TestEntry *tests()
{
    static TestEntry entries[MAX_TESTS];
    return entries;
}

inline int &testCount()
{
    static int count = 0;
    return count;
}

inline void registerTest(const char *name, void (*fn)())
{
    if (testCount() >= MAX_TESTS)
    {
        // A dropped test would pass silently: stop the whole executable instead.
        std::fprintf(stderr, "host_test: more than %d tests, raise MAX_TESTS (%s)\n", MAX_TESTS,
                     name);
        std::abort();
    }
    tests()[testCount()] = {name, fn};
    testCount()++;
}

inline int runAll()
{
    int failures = 0;
    for (int index = 0; index < testCount(); index++)
    {
        std::printf("RUN  %s\n", tests()[index].name);
        std::fflush(stdout); // a test that crashes is still named
        try
        {
            tests()[index].fn();
            std::printf("PASS %s\n", tests()[index].name);
        }
        catch (...)
        {
            // ASSERT_* throws int; anything else a test throws is a failure too.
            std::printf("FAIL %s\n", tests()[index].name);
            failures++;
        }
    }
    std::printf("\n%d test(s), %d failure(s)\n", testCount(), failures);
    return (failures == 0) ? 0 : 1;
}

} // namespace pm_host_test

#define TEST(name)                                                                                 \
    static void test_##name();                                                                     \
    struct TestReg_##name                                                                          \
    {                                                                                              \
        TestReg_##name()                                                                           \
        {                                                                                          \
            pm_host_test::registerTest(#name, test_##name);                                        \
        }                                                                                          \
    } reg_##name;                                                                                  \
    static void test_##name()

#define ASSERT_TRUE(cond)                                                                          \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "  FAIL: %s:%d: %s is false\n", __FILE__, __LINE__, #cond);       \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_EQ(a, b)                                                                            \
    do                                                                                             \
    {                                                                                              \
        auto _a = (a);                                                                             \
        auto _b = (b);                                                                             \
        if (!(_a == _b))                                                                           \
        {                                                                                          \
            std::fprintf(stderr, "  FAIL: %s:%d: %s != %s (%lld != %lld)\n", __FILE__, __LINE__,   \
                         #a, #b, static_cast<long long>(_a), static_cast<long long>(_b));          \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

#define ASSERT_NEAR(a, b, tol)                                                                     \
    do                                                                                             \
    {                                                                                              \
        double _a = static_cast<double>(a);                                                        \
        double _b = static_cast<double>(b);                                                        \
        if (std::fabs(_a - _b) > static_cast<double>(tol))                                         \
        {                                                                                          \
            std::fprintf(stderr, "  FAIL: %s:%d: %s != %s (%f != %f)\n", __FILE__, __LINE__, #a,   \
                         #b, _a, _b);                                                              \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

#define ASSERT_STREQ(a, b)                                                                         \
    do                                                                                             \
    {                                                                                              \
        /* Copies: (a) may point into a temporary that dies at the end of this statement. */     \
        const std::string _a = (a);                                                                \
        const std::string _b = (b);                                                                \
        if (_a != _b)                                                                              \
        {                                                                                          \
            std::fprintf(stderr, "  FAIL: %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__,          \
                         _a.c_str(), _b.c_str());                                                  \
            throw 1;                                                                               \
        }                                                                                          \
    } while (0)

#define PM_HOST_TEST_MAIN()                                                                        \
    int main()                                                                                     \
    {                                                                                              \
        return pm_host_test::runAll();                                                             \
    }
