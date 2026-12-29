// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_interface_defaults.cpp
 * @brief Host tests for default interface method behavior
 */

#include "asic/asic_interface.h"
#include "voltage_regulator/vr_interface.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/fake_asic_driver.h"
#include "fakes/fake_voltage_regulator.h"

namespace
{

// The fakes override only the pure virtuals, so every optional method answers
// with the interface default these tests pin.
using DummyAsicDriver = PMTestFakes::FakeAsicDriver;
using DummyVoltageRegulator = PMTestFakes::FakeVoltageRegulator;

void setTelemetry(DummyVoltageRegulator &vr, float voltage_v, float current_a)
{
    vr.output_voltage_v = voltage_v;
    vr.output_current_a = current_a;
}

} // namespace

TEST(asic_interface_default_methods_behave_as_expected)
{
    DummyAsicDriver driver;

    ASSERT_EQ(driver.readAndCacheTemperatures(), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(driver.readAndCacheVoltages(), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(driver.idleTemperatureRefreshIntervalMs(), 10000U);
    ASSERT_TRUE(driver.hasHardwareReset());
    ASSERT_EQ(driver.preparePinsBeforePower(), ESP_OK);
    ASSERT_NEAR(driver.getChipVoltage(0U), -1.0f, 0.001f);
    ASSERT_NEAR(driver.getChipQuality(0U), -1.0f, 0.001f);
    ASSERT_EQ(driver.getResultQueueOccupancyPercent(), 0U);
    ASSERT_EQ(driver.setDifficultyMask(4096U), ESP_OK);
    ASSERT_EQ(driver.setVersionMask(0x1FFFE000U), ESP_OK);
    ASSERT_TRUE(driver.getPowerSequence() == PMAsic::PowerSequence::VR_BEFORE_INIT);
    ASSERT_FALSE(driver.requiresVrCycleOnFreqChange());
    ASSERT_FALSE(driver.requiresPeriodicMaintenanceReset());
    ASSERT_FALSE(driver.allowsNoWorkHashGate());
    ASSERT_EQ(driver.getPeriodicMaintenanceIntervalMs(), 0U);
    // 0 means "no preference": MiningCoordinator keeps its shared
    // kNonceExhaustionMs default for drivers that do not declare a bound.
    ASSERT_EQ(driver.getWorkRotationIntervalMs(), 0U);
    driver.logDiagnostics();             // no-op default
    driver.recordNonceOutcome(0U, 4096U); // no-op default
    driver.bindStopRequest(nullptr);      // no-op default
}

TEST(asic_interface_dispatch_defaults_are_the_queued_rolling_model)
{
    DummyAsicDriver driver;

    // The defaults must encode today's BM13xx host behaviour, so a driver
    // that overrides nothing is dispatched the default way.
    ASSERT_TRUE(driver.wantsHostWorkQueue());
    ASSERT_TRUE(driver.wantsFlushOnJobChange());
    ASSERT_TRUE(driver.wantsPeriodicVersionMaskRefresh());
    ASSERT_TRUE(driver.supportsHitDifficultyAutotune());
    ASSERT_TRUE(driver.wantsHostWorkRotation());
    ASSERT_EQ(driver.getResultPollPeriodMs(), 0U);
}

TEST(vr_interface_default_optional_methods_behave_as_expected)
{
    DummyVoltageRegulator vr;

    ASSERT_TRUE(vr.supportsVoltageControl());
    ASSERT_TRUE(vr.supportsOutputGating());
    ASSERT_EQ(vr.setVoltageTrimSteps(5), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(vr.getVoltageTrimSteps(), 0);
    ASSERT_EQ(vr.setSwitchingFrequencyKHz(500U), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(vr.getSwitchingFrequencyKHz(), 0U);

    uint32_t min_khz = 0U;
    uint32_t max_khz = 0U;
    ASSERT_EQ(vr.getSwitchingFrequencyRangeKHz(&min_khz, &max_khz), ESP_ERR_NOT_SUPPORTED);
    ASSERT_NEAR(vr.getInputVoltage(), -1.0f, 0.001f);
    ASSERT_NEAR(vr.getInputPower(), -1.0f, 0.001f);
}

TEST(vr_interface_derived_predicates_follow_the_range_queries)
{
    DummyVoltageRegulator vr;

    // The base class supports none of the optional controls, so every
    // derived predicate must say so; they are non-virtual and cannot be
    // overridden out of agreement with the range queries.
    ASSERT_FALSE(vr.hasVoltageTrim());
    ASSERT_FALSE(vr.hasSwitchingFrequencyControl());
    ASSERT_FALSE(vr.hasSlewRateControl());
}

TEST(vr_interface_device_fact_defaults)
{
    DummyVoltageRegulator vr;

    ASSERT_EQ(vr.getDefaultSwitchingFrequencyKHz(), 0U);
    ASSERT_NEAR(vr.getInputOverVoltageLimitV(), -1.0f, 0.001f);
    ASSERT_EQ(vr.getSupplyStepBusGraceMs(), 0U);
}

TEST(vr_interface_default_output_power_uses_v_times_i_and_error_sentinel)
{
    DummyVoltageRegulator vr;

    setTelemetry(vr, 1.5f, 2.0f);
    ASSERT_NEAR(vr.getOutputPower(), 3.0f, 0.001f);

    setTelemetry(vr, -1.0f, 2.0f);
    ASSERT_NEAR(vr.getOutputPower(), -1.0f, 0.001f);

    setTelemetry(vr, 1.0f, -2.0f);
    ASSERT_NEAR(vr.getOutputPower(), -1.0f, 0.001f);
}

PM_HOST_TEST_MAIN()
