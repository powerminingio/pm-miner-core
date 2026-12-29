// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_power_supervisor.cpp
 * @brief Host tests for PowerSupervisor's bound collaborators
 *
 * The supervisor acts only on what the composition root bound once, never on a registry lookup per
 * tick. These tests drive the real 1 Hz pass against fakes bound through PowerSupervisor::Deps.
 *
 * MiningCoordinator is concrete: this file defines the handful of members the
 * supervisor calls, as test_dvfs_controller.cpp does, over a recording struct.
 */

#include "core/fan_tune_policy.h"
#include "core/fault_registry.h"
#include "core/mining_mode_settings.h"
#include "core/generated/board_config.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "host_test.h"
#include "mining/mining_coordinator.h"
#include "power_domain/power_domain_interface.h"
#include "supervision/power_supervisor.h"
#include "thermal/thermal_controller.h"

#include <cmath>
#include <cstring>

using PMSupervision::PowerSupervisor;

namespace
{

/// What the supervisor did to "the" coordinator.
struct CoordinatorLog
{
    bool gated = false;
    bool held = false;
    bool hashing = true;
    int hold_requests = 0;
    int stops = 0;
    uint32_t last_adjust_mhz = 0U;
    int adjusts = 0;
};
CoordinatorLog g_coord;

class FakeTempSensor : public PMThermal::ITemperatureSensor
{
  public:
    explicit FakeTempSensor(const char *name) : name_(name)
    {
    }
    const char *getName() const override
    {
        return name_;
    }
    bool isRunning() const override
    {
        return true;
    }
    float getTemperature() const override
    {
        return temperature;
    }
    bool isValid() const override
    {
        return !std::isnan(temperature);
    }
    float temperature = NAN;

  private:
    const char *name_;
};

class FakeVr : public PMVoltageRegulator::IVoltageRegulator
{
  public:
    explicit FakeVr(const char *name) : name_(name)
    {
    }
    const char *getName() const override
    {
        return name_;
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t setVoltage(uint32_t voltage_mv) override
    {
        voltage_mv_ = voltage_mv;
        return ESP_OK;
    }
    uint32_t getVoltage() const override
    {
        return voltage_mv_;
    }
    esp_err_t setCurrentLimit(uint32_t) override
    {
        return ESP_OK;
    }
    esp_err_t enable() override
    {
        enabled_ = true;
        return ESP_OK;
    }
    esp_err_t disable() override
    {
        enabled_ = false;
        disables++;
        return ESP_OK;
    }
    bool isEnabled() const override
    {
        return enabled_;
    }
    float getInputVoltage() const override
    {
        return vin_v;
    }
    float getInputOverVoltageLimitV() const override
    {
        return input_ov_limit_v;
    }
    float getOutputVoltage() const override
    {
        return 0.35f;
    }
    float getOutputCurrent() const override
    {
        return 10.0f;
    }
    float getTemperature() const override
    {
        return 50.0f;
    }
    bool isFaulted() const override
    {
        return false;
    }
    uint16_t getFaults() const override
    {
        return faults;
    }
    esp_err_t clearFaults() override
    {
        faults = 0U;
        clears++;
        return ESP_OK;
    }
    esp_err_t waitForPowerGood(uint32_t) override
    {
        return ESP_OK;
    }
    PMVoltageRegulator::VRStatus getStatus() const override
    {
        return PMVoltageRegulator::VRStatus::ENABLED;
    }

    float vin_v = 12.0f;
    float input_ov_limit_v = -1.0f;
    uint16_t faults = 0U;
    int clears = 0;
    int disables = 0;

  private:
    const char *name_;
    uint32_t voltage_mv_ = 350U;
    bool enabled_ = true;
};

class FakePowerDomain : public PMPowerDomain::IPowerDomain
{
  public:
    const char *getName() const override
    {
        return "fake_pd";
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t renegotiate() override
    {
        renegotiations++;
        return renegotiate_result;
    }
    uint32_t getRequestedVoltageMv() const override
    {
        return requested_mv;
    }
    bool sourceWithoutPd() const override
    {
        return without_pd;
    }
    uint32_t getRequestedCurrentMa() const override
    {
        return 3000U;
    }
    uint32_t getNegotiatedVoltageMv() const override
    {
        return negotiated_mv;
    }
    uint32_t getNegotiatedCurrentMa() const override
    {
        return (negotiated_mv != 0U) ? 3000U : 0U;
    }

    int renegotiations = 0;
    esp_err_t renegotiate_result = ESP_FAIL;
    uint32_t negotiated_mv = 0U;
    uint32_t requested_mv = 12000U;
    bool without_pd = false;
};

class FakeAsic : public PMAsic::IAsicDriver
{
  public:
    const char *getName() const override
    {
        return "fake_asic";
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t setFrequency(uint32_t freq_mhz) override
    {
        frequency_mhz = freq_mhz;
        return ESP_OK;
    }
    uint32_t getFrequency() const override
    {
        return frequency_mhz;
    }
    esp_err_t submitWork(const PMAsic::MiningWork *) override
    {
        return ESP_OK;
    }
    esp_err_t pollResults(PMAsic::MiningResult *, uint32_t) override
    {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t flushWork() override
    {
        return ESP_OK;
    }
    PMAsic::AsicStatus getStatus() const override
    {
        return PMAsic::AsicStatus::IDLE;
    }
    uint64_t getHashrate() const override
    {
        return 0U;
    }
    esp_err_t getStatistics(PMAsic::AsicStats *) const override
    {
        return ESP_OK;
    }
    float getChipTemperature(uint8_t) const override
    {
        return 55.0f;
    }
    uint8_t getChipCount() const override
    {
        return 1U;
    }
    const char *getChipModel() const override
    {
        return "FAKE";
    }
    const char *getDriverVersion() const override
    {
        return "1.0";
    }
    const char *getHardwareRevision() const override
    {
        return "A";
    }
    esp_err_t selfTest() override
    {
        return ESP_OK;
    }
    esp_err_t reset() override
    {
        return ESP_OK;
    }

    uint32_t frequency_mhz = 500U;
};

PMMining::MiningCoordinator &coordinator()
{
    static PMMining::MiningCoordinator instance;
    return instance;
}

PowerSupervisor &fresh()
{
    PMCore::FaultRegistry::instance().resetForTest();
    PowerSupervisor::instance().resetForTest();
    g_coord = CoordinatorLog{};
    test_stubs::timer::setTimeUs(1000LL * 1000000LL);
    return PowerSupervisor::instance();
}

void tick(PMThermal::ThermalState state = PMThermal::ThermalState::NORMAL, float temp = 40.0f)
{
    PowerSupervisor::thermalStateTrampoline(state, temp, nullptr);
}

void advanceS(int64_t seconds)
{
    test_stubs::timer::advanceTimeUs(seconds * 1000000LL);
}

const char *faultDetail(PMCore::FaultCode code)
{
    static PMCore::FaultRecord record = {};
    if (!PMCore::FaultRegistry::instance().getRecord(code, &record))
    {
        return "";
    }
    return record.detail;
}

} // namespace

// Only the current-limit injection reads the board VR table; no test injects one.
namespace BoardConfig
{
static const MiningModeConfig g_modes[2] = {
    {"quiet", 430U, 330U, 0U, 2100U, 85U, 4500U}, // capped
    {"open", 620U, 336U, 0U, 0U, 0U, 0U},
};
const MiningModeConfig *getMiningModeConfigs()
{
    return g_modes;
}
size_t getMiningModeCount()
{
    return 2U;
}
const char *getDefaultMiningModeId()
{
    return "open";
}
const VRConfig *getVRConfigs()
{
    return nullptr;
}
size_t getVRCount()
{
    return 0U;
}
} // namespace BoardConfig

// ---- The members of MiningCoordinator the supervisor calls -------------------------------

namespace PMMining
{
MiningCoordinator::MiningCoordinator()
{
}
MiningCoordinator::~MiningCoordinator()
{
}
esp_err_t MiningCoordinator::initialize()
{
    return ESP_OK;
}
esp_err_t MiningCoordinator::start()
{
    return ESP_OK;
}
esp_err_t MiningCoordinator::stop()
{
    g_coord.stops++;
    return ESP_OK;
}
bool MiningCoordinator::isHashPowerGated() const
{
    return g_coord.gated;
}
bool MiningCoordinator::isFaultHeld() const
{
    return g_coord.held;
}
bool MiningCoordinator::isMaintenanceInProgress() const
{
    return false;
}
bool MiningCoordinator::isHashing() const
{
    return g_coord.hashing && !g_coord.gated;
}
void MiningCoordinator::requestFaultHold()
{
    g_coord.held = true;
    g_coord.hold_requests++;
}
void MiningCoordinator::releaseFaultHold()
{
    g_coord.held = false;
}
void MiningCoordinator::restartAsicRecovery()
{
}
esp_err_t MiningCoordinator::requestPowerGoodRecoveryReset()
{
    return ESP_OK;
}
esp_err_t MiningCoordinator::adjustFrequency(uint32_t freq_mhz)
{
    g_coord.last_adjust_mhz = freq_mhz;
    g_coord.adjusts++;
    return ESP_OK;
}
} // namespace PMMining

// ---- Tests --------------------------------------------------------------------------------

TEST(unbound_supervisor_touches_nothing)
{
    fresh();
    PowerSupervisor::thermalShutdownTrampoline(95.0f, nullptr);
    for (int i = 0; i < 10; i++)
    {
        tick(PMThermal::ThermalState::WARNING, 80.0f);
        advanceS(1);
    }
    ASSERT_EQ(g_coord.hold_requests, 0);
    ASSERT_EQ(g_coord.stops, 0);
    ASSERT_EQ(g_coord.adjusts, 0);
}

TEST(boot_pd_failure_holds_and_retries_on_the_bound_power_domain)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    FakePowerDomain pd;
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PMPowerDomain::IPowerDomain *pds[] = {&pd};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.power_domains = pds;
    deps.power_domain_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);

    // The input reads the requested 12 V, but the source spoke PD: still a failure.
    supervisor.holdForBootPdFailure("ESP_FAIL at power_domain");
    tick();
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::PD_NEGOTIATION_FAILED));
    ASSERT_TRUE(g_coord.hold_requests > 0);
    ASSERT_EQ(pd.renegotiations, 0);

    advanceS(30);
    tick();
    ASSERT_EQ(pd.renegotiations, 1);
    ASSERT_STREQ(faultDetail(PMCore::FaultCode::PD_NEGOTIATION_FAILED), "ESP_FAIL at power_domain");
}

namespace
{

/// A boot PD failure on @p pd with the regulator reading @p vin_v, one pass later.
PowerSupervisor &bootPdFailureWithInput(FakeVr *vr, FakePowerDomain *pd, float vin_v)
{
    PowerSupervisor &supervisor = fresh();
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {vr};
    PMPowerDomain::IPowerDomain *pds[] = {pd};
    vr->vin_v = vin_v;
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.power_domains = pds;
    deps.power_domain_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    supervisor.holdForBootPdFailure("ESP_ERR_INVALID_ARG at start");
    tick();
    return supervisor;
}

} // namespace

TEST(a_source_without_pd_at_the_requested_voltage_runs_without_a_fault)
{
    FakeVr vr("hash_vr");
    FakePowerDomain pd;
    pd.without_pd = true;
    PowerSupervisor &supervisor = bootPdFailureWithInput(&vr, &pd, 12.3f);
    ASSERT_TRUE(!supervisor.pdFailed());
    ASSERT_TRUE(!PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::PD_NEGOTIATION_FAILED));
    ASSERT_EQ(g_coord.hold_requests, 0);

    advanceS(30);
    tick();
    ASSERT_EQ(pd.renegotiations, 0);
    ASSERT_EQ(g_coord.hold_requests, 0);
}

TEST(a_source_without_pd_is_judged_against_the_requested_contract_not_12_v)
{
    FakeVr vr("hash_vr");
    FakePowerDomain pd;
    pd.without_pd = true;
    pd.requested_mv = 9000U;
    ASSERT_TRUE(!bootPdFailureWithInput(&vr, &pd, 9.2f).pdFailed());

    FakeVr vr12("hash_vr");
    FakePowerDomain pd12;
    pd12.without_pd = true;
    pd12.requested_mv = 9000U;
    ASSERT_TRUE(bootPdFailureWithInput(&vr12, &pd12, 12.0f).pdFailed());
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::PD_NEGOTIATION_FAILED));
    ASSERT_TRUE(g_coord.hold_requests > 0);
}

TEST(a_source_without_pd_below_the_requested_voltage_still_holds)
{
    FakeVr vr("hash_vr");
    FakePowerDomain pd;
    pd.without_pd = true;
    PowerSupervisor &supervisor = bootPdFailureWithInput(&vr, &pd, 5.0f);
    ASSERT_TRUE(supervisor.pdFailed());
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::PD_NEGOTIATION_FAILED));
    ASSERT_TRUE(g_coord.hold_requests > 0);
}

TEST(input_over_voltage_uses_the_bound_regulators_own_limit)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    vr.input_ov_limit_v = 7.0f;
    vr.vin_v = 8.0f;
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);

    tick();
    advanceS(1);
    tick();
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE));
    ASSERT_STREQ(faultDetail(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE), "8.0 V, limit 7.0 V");
    ASSERT_TRUE(g_coord.held);
}

TEST(input_over_voltage_limit_follows_the_bound_pd_contract)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    vr.vin_v = 6.0f; // no regulator limit: the 5 V contract x 1.1 = 5.5 V applies
    FakePowerDomain pd;
    pd.negotiated_mv = 5000U;
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PMPowerDomain::IPowerDomain *pds[] = {&pd};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.power_domains = pds;
    deps.power_domain_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);

    tick();
    advanceS(1);
    tick();
    ASSERT_STREQ(faultDetail(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE), "6.0 V, limit 5.5 V");
}

// UpdatePowerHold() runs one helper per step. Across them: the regulator sample feeds the supply
// trip, the trip holds, "Restart mining" (the first step of the next pass) clears the fault and the
// hold step releases the coordinator.
TEST(restart_mining_ends_an_input_hold_and_releases_the_coordinator)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    vr.input_ov_limit_v = 7.0f;
    vr.vin_v = 8.0f;
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    // One bad sample is not a trip.
    tick();
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE));
    ASSERT_FALSE(g_coord.held);
    advanceS(1);
    tick();
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE));
    ASSERT_TRUE(g_coord.held);

    // Supply back in range: the hold stays until "Restart mining" or its own resume.
    vr.vin_v = 6.5f;
    supervisor.requestRestartMining();
    advanceS(1);
    tick();
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE));
    ASSERT_FALSE(g_coord.held);

    // Still in range: nothing trips again.
    advanceS(1);
    tick();
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE));
    ASSERT_FALSE(g_coord.held);
}

// An A3197 reset latches a SiC450 OV fault while the rail restarts within ~13 ms. Cleared while
// power-good holds, a later power-good loss is named as itself.
TEST(a_latched_over_voltage_is_cleared_and_a_later_power_good_loss_is_named_correctly)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    vr.faults = static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE);
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    tick();
    ASSERT_EQ(vr.clears, 1);
    ASSERT_FALSE(g_coord.held);

    vr.faults = static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST);
    advanceS(1);
    tick();
    advanceS(1);
    tick();
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::VR_POWER_GOOD_LOST));
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_OVER_VOLTAGE));
}

// The regulator's decoded faults pick the fault code. A rail that lost power-good with no named
// cause holds as vr_power_good_lost after two samples; an over-voltage *fault* with it is reported
// as itself on the first.
TEST(power_good_loss_holds_as_power_good_lost_and_ov_fault_as_over_voltage)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr vr("hash_vr");
    vr.faults = static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST);
    PMVoltageRegulator::IVoltageRegulator *vrs[] = {&vr};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = vrs;
    deps.hash_vr_count = 1U;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    tick();
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_POWER_GOOD_LOST));
    advanceS(1);
    tick();
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::VR_POWER_GOOD_LOST));
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_OVER_VOLTAGE));
    ASSERT_TRUE(g_coord.held);

    PowerSupervisor &second = fresh();
    FakeVr ov_vr("hash_vr");
    ov_vr.faults = static_cast<uint16_t>(
        static_cast<uint16_t>(PMVoltageRegulator::VRFault::POWER_GOOD_LOST) |
        static_cast<uint16_t>(PMVoltageRegulator::VRFault::OVER_VOLTAGE));
    PMVoltageRegulator::IVoltageRegulator *ov_vrs[] = {&ov_vr};
    deps.hash_vrs = ov_vrs;
    second.bind(deps);

    tick();
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::VR_OVER_VOLTAGE));
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::VR_POWER_GOOD_LOST));
}

// With the pool or Wi-Fi down the A3197 has no work and its temperature is not refreshed, long
// before the hash gate closes (15 s with the network down, 120 s with it up). That must not raise
// thermal_sensor_failed.
TEST(no_pool_work_keeps_a_silent_asic_sensor_offline_not_failed)
{
    PowerSupervisor &supervisor = fresh();
    PMThermal::ThermalController controller;
    ASSERT_EQ(controller.initialize(), ESP_OK);
    FakeTempSensor asic("asic_temp_asic_main");
    controller.addSensor(&asic, PMThermal::ThermalController::kZoneAsic);
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.thermal = &controller;
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    asic.temperature = 60.0f;
    tick();
    controller.runMonitorCycleForTest();
    advanceS(1);
    PMCore::SensorHealthState health = PMCore::SensorHealthState::WARMUP;
    ASSERT_TRUE(controller.getSensorHealth(0U, nullptr, &health));
    ASSERT_TRUE(health == PMCore::SensorHealthState::OK);

    g_coord.hashing = false; // the pool went away: work flushed, gate still open
    asic.temperature = NAN;
    for (int i = 0; i < 30; i++)
    {
        tick();
        controller.runMonitorCycleForTest();
        advanceS(1);
    }
    ASSERT_TRUE(controller.getSensorHealth(0U, nullptr, &health));
    ASSERT_TRUE(health == PMCore::SensorHealthState::OFFLINE);
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_SENSOR_FAILED));

    // Hashing again with no reading: that is a failure.
    g_coord.hashing = true;
    for (int i = 0; i < 200; i++)
    {
        tick();
        controller.runMonitorCycleForTest();
        advanceS(1);
    }
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::THERMAL_SENSOR_FAILED));
}

// The running mode's fan cap goes down to the fan, and what the cooling makes of it goes up to the
// fan tune.
TEST(the_running_modes_fan_cap_reaches_the_fan_and_the_heat_reading_the_tune)
{
    PowerSupervisor &supervisor = fresh();
    PMThermal::ThermalController controller;
    ASSERT_EQ(controller.initialize(), ESP_OK);
    FakeTempSensor asic("asic_temp_asic_main");
    controller.addSensor(&asic, PMThermal::ThermalController::kZoneAsic);
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.thermal = &controller;
    supervisor.bind(deps);

    PMCore::publishActiveMode("quiet");
    asic.temperature = 60.0f;
    for (int i = 0; i < 3; i++)
    {
        tick(PMThermal::ThermalState::NORMAL, 60.0f);
        controller.runMonitorCycleForTest();
        advanceS(1);
    }
    ASSERT_EQ(controller.getFanLimitPercent(), 46U); // 2,100 RPM less 1 %, at 45 RPM per percent
    const PMCore::HeatSample heat = PMCore::heatSample();
    ASSERT_TRUE(heat.valid);
    ASSERT_EQ(heat.cap_rpm, 2100U);
    ASSERT_EQ(heat.limit_pct, 46U);
    ASSERT_TRUE((heat.target_c == 85.0f) && (heat.temperature_c == 60.0f));

    tick(PMThermal::ThermalState::CRITICAL, NAN);
    ASSERT_FALSE(PMCore::heatSample().valid); // no reading: nothing to tune on

    PMCore::publishActiveMode("open");
    tick(PMThermal::ThermalState::NORMAL, 60.0f);
    controller.runMonitorCycleForTest();
    ASSERT_FALSE(PMCore::heatSample().valid);
    ASSERT_EQ(controller.getFanLimitPercent(), 100U);
}

TEST(governor_backs_off_the_bound_chip_while_hot)
{
    PowerSupervisor &supervisor = fresh();
    FakeAsic asic;
    PMAsic::IAsicDriver *asics[] = {&asic};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.asics = asics;
    deps.asic_count = 1U;
    supervisor.bind(deps);

    for (int i = 0; (i < 10) && (g_coord.adjusts == 0); i++)
    {
        tick(PMThermal::ThermalState::WARNING, 80.0f);
        advanceS(1);
    }
    ASSERT_EQ(g_coord.adjusts, 1);
    ASSERT_EQ(g_coord.last_adjust_mhz, 500U - PMCore::kGovernorStepMhz);
}

// The thermal controller now calls back on every cycle; one that holds the state repeats its last
// report. Neither repeat may read as a sensor or heat fault.
TEST(repeated_thermal_reports_raise_no_sensor_fault)
{
    PowerSupervisor &supervisor = fresh();
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.fault_hold_supported = true;
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    // Before the first reading: NORMAL with no temperature.
    for (int i = 0; i < 4; i++)
    {
        tick(PMThermal::ThermalState::NORMAL, NAN);
        advanceS(1);
    }
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_WARNING));
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_CRITICAL));
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_SENSORS_ALL_INVALID));
    ASSERT_FALSE(g_coord.held);

    // A held WARNING with its last temperature keeps the warning, and only that.
    for (int i = 0; i < 4; i++)
    {
        tick(PMThermal::ThermalState::WARNING, 80.0f);
        advanceS(1);
    }
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::THERMAL_WARNING));
    ASSERT_STREQ(faultDetail(PMCore::FaultCode::THERMAL_WARNING), "80.0 C");
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_SENSORS_ALL_INVALID));
    ASSERT_FALSE(g_coord.held);
}

TEST(no_gate_thermal_stop_cuts_bound_hash_and_auxiliary_rails)
{
    PowerSupervisor &supervisor = fresh();
    FakeVr hash_vr("hash_vr");
    FakeVr aux_vr("aux_vr");
    PMVoltageRegulator::IVoltageRegulator *hash_vrs[] = {&hash_vr};
    PMVoltageRegulator::IVoltageRegulator *aux_vrs[] = {&aux_vr};
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    deps.hash_vrs = hash_vrs;
    deps.hash_vr_count = 1U;
    deps.aux_vrs = aux_vrs;
    deps.aux_vr_count = 1U;
    deps.fault_hold_supported = false; // no gateable rail: the stop-until-reboot path
    supervisor.bind(deps);

    PowerSupervisor::thermalShutdownTrampoline(95.0f, nullptr);
    ASSERT_EQ(g_coord.stops, 1);
    ASSERT_EQ(hash_vr.disables, 1);
    ASSERT_EQ(aux_vr.disables, 1);
    ASSERT_TRUE(PMCore::FaultRegistry::instance().isActive(PMCore::FaultCode::THERMAL_SHUTDOWN));

    // Latched: the fail-safe re-fires every cycle, the rails are cut once.
    PowerSupervisor::thermalShutdownTrampoline(95.0f, nullptr);
    ASSERT_EQ(hash_vr.disables, 1);
}

// The supervisor owns the thermal_mon watchdog.
TEST(thermal_mon_watchdog_without_a_bound_coordinator_does_nothing)
{
    PowerSupervisor &supervisor = fresh();
    test_stubs::system::restartCount() = 0U;
    for (int i = 0; i < 4; i++)
    {
        supervisor.checkThermalMonProgress(7U);
        supervisor.checkThermalMonLiveness();
    }
    ASSERT_FALSE(PMCore::FaultRegistry::instance().isActive(
        PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE));
    ASSERT_EQ(g_coord.hold_requests, 0);
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);
}

TEST(thermal_mon_stall_holds_after_one_check_and_restarts_after_two)
{
    PowerSupervisor &supervisor = fresh();
    test_stubs::system::restartCount() = 0U;
    PowerSupervisor::Deps deps = {};
    deps.coordinator = &coordinator();
    supervisor.bind(deps);
    auto &faults = PMCore::FaultRegistry::instance();

    // The first reading is only a baseline, so a slow start is not a stall.
    supervisor.checkThermalMonProgress(5U);
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE));
    supervisor.checkThermalMonProgress(9U);
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE));

    // One check without progress: fault and hold, no restart.
    supervisor.checkThermalMonProgress(9U);
    ASSERT_TRUE(faults.isActive(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE));
    ASSERT_EQ(g_coord.hold_requests, 1);
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);

    // Progress again clears it (thermal_mon's updatePowerHold() then releases the hold).
    supervisor.checkThermalMonProgress(10U);
    ASSERT_FALSE(faults.isActive(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE));
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);

    // Two checks without progress: restart.
    supervisor.checkThermalMonProgress(10U);
    ASSERT_EQ(g_coord.hold_requests, 2);
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);
    supervisor.checkThermalMonProgress(10U);
    ASSERT_EQ(test_stubs::system::restartCount(), 1U);
}

PM_HOST_TEST_MAIN()
