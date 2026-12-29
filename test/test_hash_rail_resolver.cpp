// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_hash_rail_resolver.cpp
 * @brief Host tests for the hash-rail selection policies
 *
 * These were two silently drifting copies in system_init.cpp and
 * device_gateway.cpp; the resolver is now the single home, so these tests pin
 * the policies themselves plus the one invariant that cannot be expressed in
 * code: the config-time non-adjustable platform list must agree with the
 * drivers that override supportsVoltageControl() to false.
 */

#include "voltage_regulator/hash_rail_resolver.h"
#include "voltage_regulator/dumb/dumb_vr_driver.h"
#include "voltage_regulator/gpio_pgood/gpio_pgood_vr_driver.h"
#include "host_test.h"
#include "fakes/fake_voltage_regulator.h"

namespace
{

using PMVoltageRegulator::IVoltageRegulator;

/// The shared fake plus the two device facts the resolver reads.
class FakeVr : public PMTestFakes::FakeVoltageRegulator
{
  public:
    FakeVr(const char *vr_name, bool voltage_control, uint32_t default_fsw_khz = 0U)
        : voltage_control_(voltage_control), default_fsw_khz_(default_fsw_khz)
    {
        name = vr_name;
        voltage_mv = 0U;
        output_voltage_v = 0.0f;
        output_current_a = 0.0f;
        temperature_c = 0.0f;
    }

    bool supportsVoltageControl() const override
    {
        return voltage_control_;
    }
    uint32_t getDefaultSwitchingFrequencyKHz() const override
    {
        return default_fsw_khz_;
    }

  private:
    bool voltage_control_;
    uint32_t default_fsw_khz_;
};

BoardConfig::VRConfig makeVrConfig(const char *platform, BoardConfig::VRRole role,
                                   uint32_t default_fsw_khz = 0U)
{
    BoardConfig::VRConfig cfg = {};
    cfg.platform = platform;
    cfg.name = platform;
    cfg.role = role;
    cfg.default_switching_frequency_khz = default_fsw_khz;
    return cfg;
}

} // namespace

TEST(non_adjustable_platform_list_is_dumb_and_gpio_pgood)
{
    ASSERT_TRUE(PMVoltageRegulator::isNonAdjustableVrPlatform("dumb"));
    ASSERT_TRUE(PMVoltageRegulator::isNonAdjustableVrPlatform("gpio_pgood"));
    ASSERT_TRUE(!PMVoltageRegulator::isNonAdjustableVrPlatform("sic450"));
    ASSERT_TRUE(!PMVoltageRegulator::isNonAdjustableVrPlatform("ds4412"));
    ASSERT_TRUE(!PMVoltageRegulator::isNonAdjustableVrPlatform("tps53679"));
    ASSERT_TRUE(!PMVoltageRegulator::isNonAdjustableVrPlatform(nullptr));
}

TEST(non_adjustable_list_matches_the_drivers_capability_answers)
{
    // The config-time list stands in for supportsVoltageControl() before
    // driver instances exist; the two must never disagree. If this fails, a
    // driver's capability changed without the resolver list (or vice versa).
    BoardConfig::VRConfig dumb_cfg = makeVrConfig("dumb", BoardConfig::VRRole::HashEngine);
    PMVoltageRegulator::DumbVRDriver dumb(dumb_cfg);
    ASSERT_EQ(PMVoltageRegulator::isNonAdjustableVrPlatform("dumb"),
              !dumb.supportsVoltageControl());

    BoardConfig::VRConfig pgood_cfg = makeVrConfig("gpio_pgood", BoardConfig::VRRole::HashEngine);
    PMVoltageRegulator::GpioPowerGoodVRDriver pgood(pgood_cfg);
    ASSERT_EQ(PMVoltageRegulator::isNonAdjustableVrPlatform("gpio_pgood"),
              !pgood.supportsVoltageControl());
}

TEST(trim_only_rail_requires_both_fixed_and_adjustable_hash_vrs)
{
    const BoardConfig::VRConfig trim_only[] = {
        makeVrConfig("dumb", BoardConfig::VRRole::HashEngine),
        makeVrConfig("ds4412", BoardConfig::VRRole::HashEngine),
    };
    ASSERT_TRUE(PMVoltageRegulator::isTrimOnlyHashRail(trim_only, 2U));

    const BoardConfig::VRConfig adjustable_only[] = {
        makeVrConfig("sic450", BoardConfig::VRRole::HashEngine),
    };
    ASSERT_TRUE(!PMVoltageRegulator::isTrimOnlyHashRail(adjustable_only, 1U));

    const BoardConfig::VRConfig fixed_only[] = {
        makeVrConfig("dumb", BoardConfig::VRRole::HashEngine),
    };
    ASSERT_TRUE(!PMVoltageRegulator::isTrimOnlyHashRail(fixed_only, 1U));

    // The trim device must sit on the hash rail: an auxiliary-role DAC does
    // not make the board trim-only.
    const BoardConfig::VRConfig aux_dac[] = {
        makeVrConfig("dumb", BoardConfig::VRRole::HashEngine),
        makeVrConfig("ds4412", BoardConfig::VRRole::Auxiliary),
    };
    ASSERT_TRUE(!PMVoltageRegulator::isTrimOnlyHashRail(aux_dac, 2U));

    ASSERT_TRUE(!PMVoltageRegulator::isTrimOnlyHashRail(nullptr, 0U));
}

TEST(primary_voltage_control_config_skips_fixed_and_auxiliary_vrs)
{
    const BoardConfig::VRConfig cfgs[] = {
        makeVrConfig("ds4412", BoardConfig::VRRole::Auxiliary),
        makeVrConfig("dumb", BoardConfig::VRRole::HashEngine),
        makeVrConfig("sic450", BoardConfig::VRRole::HashEngine),
    };
    const BoardConfig::VRConfig *primary =
        PMVoltageRegulator::findPrimaryVoltageControlVrConfig(cfgs, 3U);
    ASSERT_TRUE(primary == &cfgs[2]);

    const BoardConfig::VRConfig none[] = {
        makeVrConfig("dumb", BoardConfig::VRRole::HashEngine),
    };
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryVoltageControlVrConfig(none, 1U) == nullptr);
}

TEST(control_selector_returns_null_without_control_but_telemetry_falls_back)
{
    // The documented divergence: control must not pretend a dumb rail is
    // adjustable, while telemetry attribution must still name someone.
    FakeVr fixed("fixed", false);
    FakeVr adjustable("adjustable", true);

    IVoltageRegulator *only_fixed[] = {&fixed};
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryVoltageControlVr(only_fixed, 1U) == nullptr);
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryTelemetryVr(only_fixed, 1U) == &fixed);

    IVoltageRegulator *mixed[] = {&fixed, &adjustable};
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryVoltageControlVr(mixed, 2U) == &adjustable);
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryTelemetryVr(mixed, 2U) == &adjustable);

    ASSERT_TRUE(PMVoltageRegulator::findPrimaryVoltageControlVr(nullptr, 0U) == nullptr);
    ASSERT_TRUE(PMVoltageRegulator::findPrimaryTelemetryVr(nullptr, 0U) == nullptr);
}

TEST(default_switching_frequency_prefers_yaml_then_driver_silicon_default)
{
    FakeVr tps_like("tps_like", true, 500U);
    FakeVr no_fsw("no_fsw", true, 0U);

    const BoardConfig::VRConfig yaml_wins =
        makeVrConfig("tps53679", BoardConfig::VRRole::HashEngine, 650U);
    ASSERT_EQ(PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(&yaml_wins, &tps_like),
              650U);

    const BoardConfig::VRConfig yaml_silent =
        makeVrConfig("tps53679", BoardConfig::VRRole::HashEngine, 0U);
    ASSERT_EQ(PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(&yaml_silent, &tps_like),
              500U);
    ASSERT_EQ(PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(&yaml_silent, &no_fsw),
              0U);
    ASSERT_EQ(PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(&yaml_silent, nullptr),
              0U);
    ASSERT_EQ(PMVoltageRegulator::resolveDefaultVrSwitchingFrequencyKHz(nullptr, &tps_like), 0U);
}

PM_HOST_TEST_MAIN()
