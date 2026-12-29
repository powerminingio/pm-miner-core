// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hashrate_units.cpp
 * @brief Host tests for PMHelpers::scaleHashrate()
 *
 * One table and loop for the stats log and the display status line, which each
 * had a copy.
 */

#include "helpers/format/hashrate_units.h"
#include "host_test.h"

#include <cstdint>

TEST(below_a_thousand_stays_in_hashes_per_second)
{
    const PMHelpers::ScaledHashrate rate = PMHelpers::scaleHashrate(999U);
    ASSERT_NEAR(rate.value, 999.0, 1e-9);
    ASSERT_STREQ(rate.unit, "H/s");
    ASSERT_STREQ(PMHelpers::scaleHashrate(0U).unit, "H/s");
}

TEST(each_thousand_is_one_unit_up)
{
    ASSERT_STREQ(PMHelpers::scaleHashrate(1000U).unit, "KH/s");
    ASSERT_NEAR(PMHelpers::scaleHashrate(1000U).value, 1.0, 1e-9);
    const PMHelpers::ScaledHashrate bitcube = PMHelpers::scaleHashrate(620000000000ULL);
    ASSERT_STREQ(bitcube.unit, "GH/s");
    ASSERT_NEAR(bitcube.value, 620.0, 1e-9);
    const PMHelpers::ScaledHashrate tera = PMHelpers::scaleHashrate(1500000000000ULL);
    ASSERT_STREQ(tera.unit, "TH/s");
    ASSERT_NEAR(tera.value, 1.5, 1e-9);
}

TEST(the_largest_hashrate_stays_in_exa)
{
    // UINT64_MAX is ~18.4 EH/s; the table goes to QH/s, so no clamp is reached.
    const PMHelpers::ScaledHashrate max = PMHelpers::scaleHashrate(UINT64_MAX);
    ASSERT_STREQ(max.unit, "EH/s");
    ASSERT_NEAR(max.value, 18.446744073709553, 1e-6);
    ASSERT_EQ(PMHelpers::kHashrateUnitCount, static_cast<size_t>(11U));
    ASSERT_STREQ(PMHelpers::kHashrateUnits[PMHelpers::kHashrateUnitCount - 1U], "QH/s");
}

PM_HOST_TEST_MAIN()
