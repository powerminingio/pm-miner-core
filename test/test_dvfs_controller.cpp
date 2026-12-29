// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_dvfs_controller.cpp
 * @brief Host tests for DvfsController: raw writes, presets, boot load and apply
 *
 * Pins the error policy of each path: a raw voltage succeeds when any regulator took it, a preset
 * stops at the first failing regulator, trim saves what the driver applied, raw voltage and
 * frequency are saved only on boards without modes, and loadPersistedAtBoot() keeps its migrations.
 * The hash-rail re-arm reads NVS without writing it and keeps the boot order of VR operations.
 */

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "host_test.h"
#include "mining/dvfs_controller.h"

#include <cstring>
#include <string>

using PMMining::DvfsController;

namespace
{

BoardConfig::MiningModeConfig g_modes[2] = {
    {"quiet", 430U, 330U, 0U, 0U, 0U, 0U},
    {"turbo", 620U, 336U, 0U, 0U, 0U, 0U},
};
size_t g_mode_count = 2U;

BoardConfig::AsicConfig g_asic_cfg = {};
BoardConfig::VRConfig g_vr_cfg = {};

/// Every VR operation and rail start, in order ("C:vr_a" = clearFaults on vr_a).
std::string g_ops;

void logOp(const char *op, const char *name)
{
    g_ops += op;
    g_ops += ':';
    g_ops += name;
    g_ops += ' ';
}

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
        voltage_calls++;
        logOp("V", name_);
        if (voltage_err == ESP_OK)
        {
            voltage_mv_ = voltage_mv;
        }
        return voltage_err;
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
        return ESP_OK;
    }
    esp_err_t disable() override
    {
        return ESP_OK;
    }
    bool isEnabled() const override
    {
        return enabled;
    }
    float getOutputVoltage() const override
    {
        return 0.0f;
    }
    float getOutputCurrent() const override
    {
        return 0.0f;
    }
    float getTemperature() const override
    {
        return 40.0f;
    }
    bool isFaulted() const override
    {
        return false;
    }
    uint16_t getFaults() const override
    {
        return 0U;
    }
    esp_err_t clearFaults() override
    {
        logOp("C", name_);
        return ESP_OK;
    }
    esp_err_t waitForPowerGood(uint32_t) override
    {
        return ESP_OK;
    }
    PMVoltageRegulator::VRStatus getStatus() const override
    {
        return status;
    }
    esp_err_t setVoltageTrimSteps(int32_t trim_steps) override
    {
        trim_calls++;
        logOp("T", name_);
        if (trim_err != ESP_OK)
        {
            return trim_err;
        }
        trim_steps_ = (trim_steps > trim_limit) ? trim_limit : trim_steps;
        return ESP_OK;
    }
    int32_t getVoltageTrimSteps() const override
    {
        return trim_steps_;
    }
    esp_err_t setSwitchingFrequencyKHz(uint32_t frequency_khz) override
    {
        frequency_calls++;
        logOp("F", name_);
        if (frequency_err == ESP_OK)
        {
            frequency_khz_ = frequency_khz;
        }
        return frequency_err;
    }
    uint32_t getSwitchingFrequencyKHz() const override
    {
        return frequency_khz_;
    }
    uint32_t getVoltageStepUv() const override
    {
        return step_uv;
    }

    esp_err_t voltage_err = ESP_OK;
    uint32_t step_uv = 0U;
    esp_err_t trim_err = ESP_OK;
    esp_err_t frequency_err = ESP_OK;
    int32_t trim_limit = 63;
    bool enabled = true;
    PMVoltageRegulator::VRStatus status = PMVoltageRegulator::VRStatus::ENABLED;
    int voltage_calls = 0;
    int trim_calls = 0;
    int frequency_calls = 0;

  private:
    const char *name_;
    uint32_t voltage_mv_ = 0U;
    int32_t trim_steps_ = 0;
    uint32_t frequency_khz_ = 0U;
};

class FakeAsic : public PMAsic::IAsicDriver
{
  public:
    const char *getName() const override
    {
        return "asic0";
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
        g_ops += "P:asic ";
        if (set_frequency_err != ESP_OK)
        {
            return set_frequency_err;
        }
        frequency_mhz = freq_mhz;
        return ESP_OK;
    }
    bool requiresVrCycleOnFreqChange() const override
    {
        return needs_vr_cycle;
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

    uint32_t frequency_mhz = 430U;
    esp_err_t set_frequency_err = ESP_OK;
    bool needs_vr_cycle = false;
};

FakeVr g_vr_a("vr_a");
FakeVr g_vr_b("vr_b");
FakeAsic g_asic;

/// Stands in for MiningCoordinator: the clock change reaches the chip through it.
class FakeCoordinator : public PMMining::IAsicFrequencyApplier
{
  public:
    esp_err_t adjustFrequency(uint32_t freq_mhz) override
    {
        g_ops += "A ";
        calls++;
        if (err != ESP_OK)
        {
            return err;
        }
        return g_asic.setFrequency(freq_mhz);
    }

    int calls = 0;
    esp_err_t err = ESP_OK;
};

FakeCoordinator g_coordinator;

esp_err_t g_start_err = ESP_OK;
int g_start_calls = 0;

/// Stands in for the composition root's startByType("vr").
esp_err_t fakeStartRails(void *ctx)
{
    (void)ctx;
    g_start_calls++;
    g_ops += "S ";
    return g_start_err;
}

uint32_t totalNvsSets()
{
    uint32_t total = 0U;
    for (const auto &entry : test_stubs::nvs::state().set_counts)
    {
        total += entry.second;
    }
    return total;
}

PMCore::ConfigManager &cfg()
{
    return PMCore::ConfigManager::instance();
}

uint32_t nvsU32(const char *key)
{
    uint32_t value = 0xFFFFFFFFU;
    (void)cfg().getUint32(key, &value, 0xFFFFFFFFU, false);
    return value;
}

int32_t nvsI32(const char *key)
{
    int32_t value = -9999;
    (void)cfg().getInt32(key, &value, -9999, false);
    return value;
}

/// Two hash regulators, one chip, no coordinator bound. @p modes: board has mining modes.
DvfsController &fresh(bool modes, bool trim_only = false)
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
    g_mode_count = modes ? 2U : 0U;
    g_modes[0].max_fan_rpm = 0U;
    g_modes[1].max_fan_rpm = 0U;

    g_asic_cfg = {};
    g_asic_cfg.name = "asic0";
    g_asic_cfg.chip_count = 1U;
    g_asic_cfg.default_frequency = 400U;
    g_asic_cfg.default_voltage = 320U;
    g_asic_cfg.power_topology = BoardConfig::AsicPowerTopology::Parallel;
    g_vr_cfg = {};
    g_vr_cfg.role = BoardConfig::VRRole::HashEngine;
    g_vr_cfg.platform = "sic450";
    g_vr_cfg.name = "main_vr";
    g_vr_cfg.default_voltage = 330U;
    g_vr_cfg.default_trim_steps = 0;

    g_vr_a = FakeVr("vr_a");
    g_vr_b = FakeVr("vr_b");
    g_asic = FakeAsic();
    g_coordinator = FakeCoordinator();
    g_ops.clear();
    g_start_err = ESP_OK;
    g_start_calls = 0;

    static PMVoltageRegulator::IVoltageRegulator *vrs[2] = {&g_vr_a, &g_vr_b};
    static PMAsic::IAsicDriver *asics[1] = {&g_asic};
    DvfsController::Deps deps = {};
    deps.asics = asics;
    deps.asic_count = 1U;
    deps.vrs = vrs;
    deps.vr_count = 2U;
    deps.trim_only_rail = trim_only;
    deps.start_hash_rails = fakeStartRails;
    deps.start_hash_rails_ctx = nullptr;
    DvfsController &dvfs = DvfsController::instance();
    dvfs.bind(deps);
    dvfs.setCoordinator(nullptr);
    return dvfs;
}

} // namespace

namespace BoardConfig
{
const MiningModeConfig *getMiningModeConfigs()
{
    return (g_mode_count > 0U) ? g_modes : nullptr;
}
size_t getMiningModeCount()
{
    return g_mode_count;
}
const char *getDefaultMiningModeId()
{
    return "quiet";
}
size_t getAsicCount()
{
    return 1U;
}
const AsicConfig *getAsicConfigs()
{
    return &g_asic_cfg;
}
size_t getVRCount()
{
    return 1U;
}
const VRConfig *getVRConfigs()
{
    return &g_vr_cfg;
}
} // namespace BoardConfig

// ---- Raw voltage --------------------------------------------------------------------------

TEST(raw_voltage_succeeds_when_any_regulator_takes_it)
{
    DvfsController &dvfs = fresh(false);
    g_vr_a.voltage_err = ESP_ERR_TIMEOUT;
    const DvfsController::RawResult r = dvfs.setRawVoltage(335U);
    ASSERT_EQ(r.apply_err, ESP_OK);
    ASSERT_EQ(g_vr_a.voltage_calls, 1);
    ASSERT_EQ(g_vr_b.getVoltage(), 335U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 335U);
}

TEST(raw_voltage_fails_when_every_regulator_refuses)
{
    DvfsController &dvfs = fresh(false);
    g_vr_a.voltage_err = ESP_ERR_TIMEOUT;
    g_vr_b.voltage_err = ESP_ERR_INVALID_RESPONSE;
    const DvfsController::RawResult r = dvfs.setRawVoltage(335U);
    ASSERT_EQ(r.apply_err, ESP_ERR_TIMEOUT);
    ASSERT_STREQ(r.apply_detail, "rejected by the voltage regulator");
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
}

TEST(raw_voltage_and_frequency_are_not_saved_on_boards_with_modes)
{
    DvfsController &dvfs = fresh(true);
    const DvfsController::RawResult r = dvfs.setRawVoltage(335U);
    ASSERT_EQ(r.apply_err, ESP_OK);
    ASSERT_EQ(g_vr_b.getVoltage(), 335U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
}

TEST(trim_only_board_skips_raw_voltage)
{
    DvfsController &dvfs = fresh(false, true);
    const DvfsController::RawResult r = dvfs.setRawVoltage(335U);
    ASSERT_EQ(r.apply_err, ESP_OK);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
    ASSERT_EQ(g_vr_b.voltage_calls, 0);
}

TEST(raw_frequency_without_a_coordinator_is_refused)
{
    DvfsController &dvfs = fresh(false);
    const DvfsController::RawResult r = dvfs.setRawFrequency(500U);
    ASSERT_EQ(r.apply_err, ESP_ERR_INVALID_STATE);
    ASSERT_STREQ(r.apply_detail, "mining coordinator not running");
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 0xFFFFFFFFU);
}

// ---- Trim and VR switching frequency ---------------------------------------------------------

TEST(trim_saves_what_the_driver_applied)
{
    DvfsController &dvfs = fresh(true);
    g_vr_a.trim_limit = 5;
    g_vr_b.trim_err = ESP_ERR_NOT_SUPPORTED;
    const DvfsController::RawResult r = dvfs.setTrimSteps(10);
    ASSERT_EQ(r.apply_err, ESP_OK);
    ASSERT_EQ(nvsI32(DvfsController::kNvsKeyAsicTrimSteps), 5);
}

TEST(trim_with_no_trim_capable_regulator_is_not_supported)
{
    DvfsController &dvfs = fresh(true);
    g_vr_a.trim_err = ESP_ERR_NOT_SUPPORTED;
    g_vr_b.trim_err = ESP_ERR_NOT_SUPPORTED;
    const DvfsController::RawResult r = dvfs.setTrimSteps(3);
    ASSERT_EQ(r.apply_err, ESP_ERR_NOT_SUPPORTED);
    ASSERT_STREQ(r.apply_detail, "no voltage regulator took it");
    ASSERT_EQ(nvsI32(DvfsController::kNvsKeyAsicTrimSteps), -9999);
}

TEST(vr_frequency_failure_reports_the_regulator_error)
{
    DvfsController &dvfs = fresh(true);
    g_vr_a.frequency_err = ESP_ERR_INVALID_ARG;
    g_vr_b.frequency_err = ESP_ERR_NOT_SUPPORTED;
    const DvfsController::RawResult r = dvfs.setVrSwitchingFrequencyKHz(500U);
    ASSERT_EQ(r.apply_err, ESP_ERR_INVALID_ARG);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyVrFrequency), 0xFFFFFFFFU);
}

// ---- Presets ----------------------------------------------------------------------------------

PMCore::EffectiveMiningModePreset turboPreset()
{
    PMCore::EffectiveMiningModePreset preset = {};
    preset.id = "turbo";
    preset.frequency_mhz = 620U;
    preset.voltage_mv = 336U;
    return preset;
}

TEST(preset_stops_at_the_first_failing_regulator)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    g_vr_a.voltage_err = ESP_ERR_TIMEOUT;
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_ERR_TIMEOUT);
    ASSERT_EQ(g_vr_b.voltage_calls, 0);
    ASSERT_EQ(g_coordinator.calls, 0);
    ASSERT_EQ(g_asic.frequency_mhz, 430U);
}

TEST(preset_raises_voltage_before_the_clock_and_persists)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_OK);
    ASSERT_STREQ(g_ops, "V:vr_a V:vr_b A P:asic ");
    ASSERT_EQ(g_vr_a.getVoltage(), 336U);
    ASSERT_EQ(g_asic.frequency_mhz, 620U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 620U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 336U);
}

TEST(preset_lowers_the_clock_before_the_voltage)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    g_asic.frequency_mhz = 700U;
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_OK);
    ASSERT_STREQ(g_ops, "A P:asic V:vr_a V:vr_b ");
}

TEST(preset_stops_when_the_coordinator_refuses_the_clock)
{
    // A gated rail or running maintenance: nothing is saved.
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    g_coordinator.err = ESP_ERR_INVALID_STATE;
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(g_asic.frequency_mhz, 430U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 0xFFFFFFFFU);
}

TEST(preset_without_a_coordinator_is_refused)
{
    // A preset must not write the chips directly when no coordinator is bound, past the hash-power
    // gate and the maintenance guard.
    DvfsController &dvfs = fresh(true);
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_ERR_INVALID_STATE);
    ASSERT_STREQ(g_ops, "");
    ASSERT_EQ(g_asic.frequency_mhz, 430U);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 0xFFFFFFFFU);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
    ASSERT_TRUE(!test_stubs::nvs::contains("mining_mode"));
}

// ---- The voltage every rail re-enable uses ------------------------------

TEST(configured_rail_is_the_persisted_voltage)
{
    (void)fresh(false);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 345U) == ESP_OK);
    ASSERT_EQ(DvfsController::configuredRailMv(), 345U);
}

TEST(configured_rail_never_asks_for_zero_while_nvs_is_empty)
{
    // The coordinator's maintenance recovery re-enable read NVS alone and passed
    // 0 mV to the VR enable callback when asic_voltage was missing.
    (void)fresh(false);
    ASSERT_EQ(DvfsController::configuredRailMv(), 320U); // the ASIC's default_voltage
    // A read, not a seed: loadPersistedAtBoot() owns writing the key.
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
}

// ---- Boot load and apply ----------------------------------------------------------------------

TEST(load_without_any_voltage_uses_the_mode_preset)
{
    (void)fresh(true);
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_STREQ(s.mining_mode, "quiet");
    ASSERT_EQ(s.asic_frequency_mhz, 430U);
    ASSERT_EQ(s.asic_voltage_mv, 330U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 330U);
}

/// A 12-chip series chain: the rail carries the sum of the chips.
void makeSeriesChain(uint32_t rail_default_mv)
{
    g_asic_cfg.power_topology = BoardConfig::AsicPowerTopology::Series;
    g_asic_cfg.chip_count = 12U;
    g_asic_cfg.default_voltage = rail_default_mv;
}

TEST(load_on_a_series_chain_seeds_the_preset_as_rail_millivolts)
{
    // The mode preset is per-ASIC mV; asic_voltage is rail mV. The seed stored the
    // per-ASIC value unconverted, so the rail would have come up at 1/12 of its voltage.
    (void)fresh(true);
    makeSeriesChain(3600U);
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_voltage_mv, 3960U); // 12 x the quiet preset's 330 mV
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 3960U);
    ASSERT_EQ(DvfsController::readPersisted().asic_voltage_mv, 3960U); // the re-arm's view
}

TEST(load_on_a_series_chain_without_modes_keeps_the_rail_default)
{
    // The ASIC's default_voltage is already rail mV (configuredRailMv() uses it as is).
    (void)fresh(false);
    makeSeriesChain(3600U);
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_voltage_mv, 3600U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 3600U);
}

TEST(load_resolves_an_unknown_saved_mode_to_the_default)
{
    (void)fresh(true);
    ASSERT_TRUE(cfg().setString("mining_mode", "bogus") == ESP_OK);
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_STREQ(s.mining_mode, "quiet");
    ASSERT_EQ(s.asic_frequency_mhz, 430U);
}

TEST(load_resets_a_seeded_trim_once)
{
    (void)fresh(true);
    ASSERT_TRUE(cfg().setInt32(DvfsController::kNvsKeyAsicTrimSteps, 7) == ESP_OK);
    DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_trim_steps, 0);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyTrimMigration), 1U);
    ASSERT_TRUE(cfg().setInt32(DvfsController::kNvsKeyAsicTrimSteps, 3) == ESP_OK);
    s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_trim_steps, 3);
}

TEST(boot_apply_sets_voltage_trim_and_frequency)
{
    DvfsController &dvfs = fresh(true);
    DvfsController::PersistedSettings s = {};
    s.asic_voltage_mv = 333U;
    s.asic_trim_steps = 2;
    s.asic_frequency_mhz = 450U;
    g_vr_a.voltage_err = ESP_ERR_TIMEOUT; // boot logs and carries on
    dvfs.applyPersistedVrRuntime(s);
    dvfs.applyPersistedAsicFrequency(s);
    ASSERT_EQ(g_vr_b.getVoltage(), 333U);
    ASSERT_EQ(g_vr_a.getVoltageTrimSteps(), 2);
    ASSERT_EQ(g_vr_b.getVoltageTrimSteps(), 2);
    ASSERT_EQ(g_asic.frequency_mhz, 450U);
}

TEST(boot_apply_skips_voltage_on_trim_only_boards)
{
    DvfsController &dvfs = fresh(true, true);
    DvfsController::PersistedSettings s = {};
    s.asic_voltage_mv = 333U;
    s.asic_trim_steps = 4;
    dvfs.applyPersistedVrRuntime(s);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
    ASSERT_EQ(g_vr_a.getVoltageTrimSteps(), 4);
}

// ---- Voltage autotune -------------------------------------------------------------

TEST(autotune_raise_sets_the_rail_and_saves_the_unit_floor)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(cfg().setString("mining_mode", "turbo") == ESP_OK);
    ASSERT_EQ(dvfs.raiseAutotunedVoltage(1U, "turbo", 340U), ESP_OK);
    ASSERT_EQ(g_vr_a.getVoltage(), 340U);
    ASSERT_EQ(g_vr_b.getVoltage(), 340U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 340U);
    ASSERT_EQ(PMCore::loadUnitVoltageFloorMv(1U, "turbo"), 340U);
}

TEST(autotune_raise_that_a_regulator_refuses_saves_nothing)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(cfg().setString("mining_mode", "turbo") == ESP_OK);
    g_vr_a.voltage_err = ESP_ERR_TIMEOUT;
    ASSERT_EQ(dvfs.raiseAutotunedVoltage(1U, "turbo", 340U), ESP_ERR_TIMEOUT);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
    ASSERT_EQ(PMCore::loadUnitVoltageFloorMv(1U, "turbo"), 0U);
}

TEST(autotune_raise_for_a_mode_no_longer_active_is_refused)
{
    // A mode switch between the judged window and the raise owns the rail.
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(cfg().setString("mining_mode", "quiet") == ESP_OK);
    ASSERT_EQ(dvfs.raiseAutotunedVoltage(1U, "turbo", 340U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
    ASSERT_EQ(PMCore::loadUnitVoltageFloorMv(1U, "turbo"), 0U);
}

// ---- Fan tune ---------------------------------------------------------------------

TEST(a_tune_move_goes_in_the_safe_order_and_is_saved)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    ASSERT_TRUE(cfg().setString("mining_mode", "turbo") == ESP_OK);
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_OK);

    g_ops.clear();
    ASSERT_EQ(dvfs.applyTunePoint(1U, "turbo", {632U, 338U}), ESP_OK);
    ASSERT_STREQ(g_ops, "V:vr_a V:vr_b A P:asic "); // up: the voltage first
    g_ops.clear();
    ASSERT_EQ(dvfs.applyTunePoint(1U, "turbo", {620U, 334U}), ESP_OK);
    ASSERT_STREQ(g_ops, "A P:asic V:vr_a V:vr_b "); // down: the clock first
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 620U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 334U);

    g_ops.clear();
    ASSERT_EQ(dvfs.applyTunePoint(1U, "turbo", {620U, 332U}), ESP_OK);
    ASSERT_STREQ(g_ops, "V:vr_a V:vr_b "); // the PLLs are left alone
    ASSERT_EQ(dvfs.applyTunePoint(0U, "quiet", {430U, 330U}), ESP_ERR_INVALID_STATE);
}

TEST(a_refused_clock_leaves_the_saved_clock_true)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    ASSERT_EQ(dvfs.applyPreset(turboPreset(), true), ESP_OK);
    g_coordinator.err = ESP_ERR_INVALID_STATE;
    ASSERT_EQ(dvfs.applyTunePoint(1U, "turbo", {632U, 338U}), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicFrequency), 620U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 338U); // the rail did move
}

TEST(a_capped_mode_runs_and_boots_at_its_tune_point_not_at_what_was_left)
{
    DvfsController &dvfs = fresh(true);
    dvfs.setCoordinator(&g_coordinator);
    g_modes[1].max_fan_rpm = 3300U;
    ASSERT_TRUE(cfg().setString("mining_mode", "turbo") == ESP_OK);
    // What the raise-only autotune left on a production unit.
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicFrequency, 620U) == ESP_OK);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 356U) == ESP_OK);
    ASSERT_EQ(PMCore::persistUnitVoltageFloorMv(1U, "turbo", 356U), ESP_OK);

    DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_voltage_mv, 336U);
    ASSERT_EQ(PMCore::activeModeFanCap().max_rpm, 3300U);

    PMCore::EffectiveMiningModePreset preset = turboPreset();
    preset.index = 1U;
    ASSERT_EQ(PMCore::persistUnitTunePoint(preset, {608U, 332U}), ESP_OK);
    s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_frequency_mhz, 608U);
    ASSERT_EQ(s.asic_voltage_mv, 332U);
    ASSERT_EQ(dvfs.applyPreset(preset, true), ESP_OK);
    ASSERT_EQ(g_asic.frequency_mhz, 608U);
    ASSERT_EQ(g_vr_a.getVoltage(), 332U);

    // A re-arm in the middle of a tune comes back to where the tune was.
    ASSERT_EQ(dvfs.applyTunePoint(1U, "turbo", {602U, 334U}), ESP_OK);
    s = DvfsController::readPersisted();
    ASSERT_EQ(s.asic_frequency_mhz, 602U);
    ASSERT_EQ(s.asic_voltage_mv, 334U);
}

TEST(autotune_raise_on_a_trim_only_board_is_not_supported)
{
    DvfsController &dvfs = fresh(true, true);
    ASSERT_EQ(dvfs.raiseAutotunedVoltage(1U, "turbo", 340U), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
}

TEST(boot_starts_at_the_unit_floor_after_a_factory_reset)
{
    // A factory reset reseeds asic_voltage to the preset; pm_calib keeps the floor.
    (void)fresh(true);
    ASSERT_EQ(PMCore::persistUnitVoltageFloorMv(0U, "quiet", 334U), ESP_OK);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 330U) == ESP_OK);
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_EQ(s.asic_voltage_mv, 334U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 334U);
}

TEST(autotune_step_is_one_regulator_code_in_whole_millivolts)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_EQ(dvfs.autotuneStepMv(), 0U); // the regulator does not know its step
    g_vr_a.step_uv = 1953U;               // SiC450, TPS546
    ASSERT_EQ(dvfs.autotuneStepMv(), 2U);
    g_vr_a.step_uv = 5000U; // TPS536 VID
    ASSERT_EQ(dvfs.autotuneStepMv(), 5U);
    makeSeriesChain(3600U);
    ASSERT_EQ(dvfs.autotuneStepMv(), 1U); // 5 mV over 12 chips rounds up to 1 mV each
    DvfsController &trim_only = fresh(true, true);
    g_vr_a.step_uv = 1953U;
    ASSERT_EQ(trim_only.autotuneStepMv(), 0U);
}

// ---- Hash-rail re-arm ----------------------------------------------------

/// NVS that every boot repair acts on: unknown mode, unmigrated and out-of-range
/// trim, no asic_voltage.
void seedNvsNeedingRepair()
{
    ASSERT_TRUE(cfg().setString("mining_mode", "bogus") == ESP_OK);
    ASSERT_TRUE(cfg().setInt32(DvfsController::kNvsKeyAsicTrimSteps, 99) == ESP_OK);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyVrFrequency, 700U) == ESP_OK);
}

TEST(rearm_performs_no_nvs_writes)
{
    DvfsController &dvfs = fresh(true);
    seedNvsNeedingRepair();
    test_stubs::nvs::state().set_counts.clear();
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_OK);
    ASSERT_EQ(totalNvsSets(), 0U);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 0xFFFFFFFFU);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyTrimMigration), 0xFFFFFFFFU);
    // Applied the values boot would have stored (the quiet preset's voltage).
    ASSERT_EQ(g_vr_a.getVoltage(), 330U);
    ASSERT_EQ(g_vr_a.getVoltageTrimSteps(), 0);
    ASSERT_EQ(g_vr_a.getSwitchingFrequencyKHz(), 700U);
}

TEST(rearm_on_empty_nvs_stores_no_defaults)
{
    // Every key missing: the getters must not seed their defaults either.
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_OK);
    ASSERT_EQ(totalNvsSets(), 0U);
    ASSERT_TRUE(!test_stubs::nvs::contains("mining_mode"));
    ASSERT_EQ(g_vr_a.getVoltage(), 330U); // the quiet preset
}

TEST(read_resolves_what_boot_load_stores)
{
    (void)fresh(true);
    seedNvsNeedingRepair();
    const DvfsController::PersistedSettings read = DvfsController::readPersisted();
    const DvfsController::PersistedSettings boot = DvfsController::loadPersistedAtBoot();
    ASSERT_STREQ(read.mining_mode, boot.mining_mode);
    ASSERT_EQ(read.asic_frequency_mhz, boot.asic_frequency_mhz);
    ASSERT_EQ(read.asic_voltage_mv, boot.asic_voltage_mv);
    ASSERT_EQ(read.asic_trim_steps, boot.asic_trim_steps);
    ASSERT_EQ(read.vr_frequency_khz, boot.vr_frequency_khz);
    ASSERT_EQ(read.vr_slew_rate_uv_per_us, boot.vr_slew_rate_uv_per_us);
}

TEST(boot_load_still_migrates_and_repairs)
{
    (void)fresh(true);
    seedNvsNeedingRepair();
    test_stubs::nvs::state().set_counts.clear();
    const DvfsController::PersistedSettings s = DvfsController::loadPersistedAtBoot();
    ASSERT_STREQ(s.mining_mode, "quiet");
    ASSERT_EQ(s.asic_voltage_mv, 330U);
    ASSERT_EQ(s.asic_trim_steps, 0);
    ASSERT_EQ(test_stubs::nvs::setCount(DvfsController::kNvsKeyTrimMigration), 1U);
    ASSERT_EQ(test_stubs::nvs::setCount(DvfsController::kNvsKeyAsicFrequency), 1U); // seeded
    ASSERT_TRUE(test_stubs::nvs::setCount(DvfsController::kNvsKeyAsicTrimSteps) > 0U);
    ASSERT_EQ(nvsI32(DvfsController::kNvsKeyAsicTrimSteps), 0);
    ASSERT_EQ(nvsU32(DvfsController::kNvsKeyAsicVoltage), 330U); // seeded
}

TEST(rearm_keeps_the_boot_order_of_vr_operations)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 340U) == ESP_OK);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyTrimMigration, 1U) == ESP_OK);
    ASSERT_TRUE(cfg().setInt32(DvfsController::kNvsKeyAsicTrimSteps, 5) == ESP_OK);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyVrFrequency, 700U) == ESP_OK);
    g_vr_a.enabled = false;                                // gated off
    g_vr_b.status = PMVoltageRegulator::VRStatus::FAULTED; // fault hold while on
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_OK);
    ASSERT_STREQ(g_ops, "C:vr_a C:vr_b F:vr_a F:vr_b S V:vr_a V:vr_b T:vr_a T:vr_b ");
    ASSERT_EQ(g_vr_b.getVoltage(), 340U);
    ASSERT_EQ(g_vr_b.getVoltageTrimSteps(), 5);
}

TEST(rearm_clears_faults_only_on_rails_that_are_off_or_faulted)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_OK);
    ASSERT_TRUE(g_ops.find("C:") == std::string::npos);
}

TEST(rearm_stops_when_the_rails_do_not_start)
{
    DvfsController &dvfs = fresh(true);
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 340U) == ESP_OK);
    g_start_err = ESP_ERR_TIMEOUT;
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_ERR_TIMEOUT);
    ASSERT_EQ(g_start_calls, 1);
    ASSERT_EQ(g_vr_a.voltage_calls, 0);
    ASSERT_EQ(g_vr_a.trim_calls, 0);
}

TEST(rearm_without_a_rail_starter_is_refused)
{
    DvfsController &dvfs = fresh(true);
    DvfsController::Deps deps = {};
    dvfs.bind(deps);
    g_vr_a.enabled = false;
    ASSERT_TRUE(dvfs.rearmHashRail() == ESP_ERR_INVALID_STATE);
    ASSERT_TRUE(g_ops.empty());
}

// ---- Clock change on a running chain -----------------------------------------------------

namespace
{

esp_err_t g_rail_off_err = ESP_OK;
esp_err_t g_rail_on_err = ESP_OK;
uint32_t g_rail_on_mv = 0U;

esp_err_t fakeRailOff(void *ctx)
{
    (void)ctx;
    g_ops += "OFF ";
    return g_rail_off_err;
}

esp_err_t fakeRailOn(uint32_t voltage_mv, void *ctx)
{
    (void)ctx;
    g_ops += "ON ";
    g_rail_on_mv = voltage_mv;
    return g_rail_on_err;
}

/// fresh() plus the rail hooks reset; the chain is the one fake chip.
PMAsic::IAsicDriver *const *chain()
{
    (void)fresh(true);
    g_rail_off_err = ESP_OK;
    g_rail_on_err = ESP_OK;
    g_rail_on_mv = 0U;
    static PMAsic::IAsicDriver *asics[1] = {&g_asic};
    return asics;
}

} // namespace

TEST(chain_frequency_already_in_place_touches_nothing)
{
    PMAsic::IAsicDriver *const *asics = chain();
    g_asic.needs_vr_cycle = true;
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 430U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_OK);
    ASSERT_TRUE(g_ops.empty());
}

TEST(chain_frequency_changes_only_the_pll_when_no_chip_needs_a_vr_cycle)
{
    PMAsic::IAsicDriver *const *asics = chain();
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 500U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_OK);
    ASSERT_STREQ(g_ops, "P:asic ");
    ASSERT_EQ(g_asic.frequency_mhz, 500U);
}

TEST(chain_frequency_cycles_the_rail_at_the_configured_voltage)
{
    PMAsic::IAsicDriver *const *asics = chain();
    ASSERT_TRUE(cfg().setUint32(DvfsController::kNvsKeyAsicVoltage, 345U) == ESP_OK);
    g_asic.needs_vr_cycle = true;
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 500U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_OK);
    ASSERT_STREQ(g_ops, "OFF P:asic ON ");
    ASSERT_EQ(g_rail_on_mv, 345U);
    ASSERT_EQ(g_asic.frequency_mhz, 500U);
}

TEST(chain_frequency_failure_still_brings_the_rail_back)
{
    PMAsic::IAsicDriver *const *asics = chain();
    g_asic.needs_vr_cycle = true;
    g_asic.set_frequency_err = ESP_ERR_TIMEOUT;
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 500U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_ERR_TIMEOUT);
    ASSERT_STREQ(g_ops, "OFF P:asic ON ");
    // No asic_voltage in NVS: the first ASIC's default.
    ASSERT_EQ(g_rail_on_mv, 320U);
}

TEST(chain_frequency_stops_when_the_rail_does_not_switch_off)
{
    PMAsic::IAsicDriver *const *asics = chain();
    g_asic.needs_vr_cycle = true;
    g_rail_off_err = ESP_ERR_INVALID_RESPONSE;
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 500U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_ERR_INVALID_RESPONSE);
    ASSERT_STREQ(g_ops, "OFF ");
    ASSERT_EQ(g_asic.frequency_mhz, 430U);
}

TEST(chain_frequency_without_rail_hooks_changes_only_the_pll)
{
    PMAsic::IAsicDriver *const *asics = chain();
    g_asic.needs_vr_cycle = true;
    ASSERT_EQ(DvfsController::applyChainFrequency(asics, 1U, 500U, nullptr, nullptr, nullptr),
              ESP_OK);
    ASSERT_STREQ(g_ops, "P:asic ");
}

TEST(chain_frequency_with_no_chips_is_refused)
{
    (void)chain();
    ASSERT_EQ(DvfsController::applyChainFrequency(nullptr, 0U, 500U, fakeRailOff, fakeRailOn,
                                                  nullptr),
              ESP_ERR_INVALID_STATE);
    ASSERT_TRUE(g_ops.empty());
}

PM_HOST_TEST_MAIN()
