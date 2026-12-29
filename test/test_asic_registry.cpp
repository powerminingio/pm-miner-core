// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_registry.cpp
 * @brief Host-based tests for the ASIC registry (the shared driver-registry contract)
 */

#include "asic/asic_registry.h"
#include "host_test.h"
#include "contracts/driver_registry_contract.h"
#include "fakes/fake_asic_driver.h"

namespace
{

struct AsicFamily
{
    using Registry = PMAsic::AsicRegistry;
    static constexpr const char *kPlatformPrefix = "test_asic_";

    static BoardConfig::AsicConfig makeConfig(const char *name)
    {
        BoardConfig::AsicConfig cfg = {};
        cfg.platform = "fake";
        cfg.name = name;
        cfg.default_frequency = 650U;
        cfg.default_voltage = 1100U;
        return cfg;
    }
    static PMAsic::IAsicDriver *make(const char *name)
    {
        PMTestFakes::FakeAsicDriver *driver = new PMTestFakes::FakeAsicDriver();
        driver->name = name;
        return driver;
    }
    static const char *nameOf(PMAsic::IAsicDriver *driver)
    {
        return driver->getName();
    }
};

} // namespace

TEST(asic_registry_meets_the_driver_registry_contract)
{
    PMTestContracts::runDriverRegistryContract<AsicFamily>();
}

PM_HOST_TEST_MAIN()
