// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_vr_registry.cpp
 * @brief Host-based tests for the voltage regulator registry (the shared driver-registry contract)
 */

#include "voltage_regulator/vr_registry.h"
#include "host_test.h"
#include "contracts/driver_registry_contract.h"
#include "fakes/fake_voltage_regulator.h"

namespace
{

struct VrFamily
{
    using Registry = PMVoltageRegulator::VRRegistry;
    static constexpr const char *kPlatformPrefix = "test_vr_";

    static BoardConfig::VRConfig makeConfig(const char *name)
    {
        BoardConfig::VRConfig cfg = {};
        cfg.platform = "tps546d24a";
        cfg.name = name;
        cfg.i2c_bus = "i2c0";
        cfg.i2c_address = 0x24U;
        cfg.enable_pin = 10;
        cfg.min_voltage = 800U;
        cfg.max_voltage = 1400U;
        cfg.current_limit = 20000U;
        cfg.default_voltage = 1166U;
        cfg.max_current = 40000U;
        return cfg;
    }
    static PMVoltageRegulator::IVoltageRegulator *make(const char *name)
    {
        PMTestFakes::FakeVoltageRegulator *driver = new PMTestFakes::FakeVoltageRegulator();
        driver->name = name;
        return driver;
    }
    static const char *nameOf(PMVoltageRegulator::IVoltageRegulator *driver)
    {
        return driver->getName();
    }
};

} // namespace

TEST(vr_registry_meets_the_driver_registry_contract)
{
    PMTestContracts::runDriverRegistryContract<VrFamily>();
}

PM_HOST_TEST_MAIN()
