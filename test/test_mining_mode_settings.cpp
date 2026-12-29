// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_mining_mode_settings.cpp
 * @brief Host tests for mining mode / preset resolution over the NVS stub
 *
 * Rules pinned: a saved preset override is used only while its stored id matches the board's
 * mode at that index; an unknown saved mode falls back to the board default. The board config
 * accessors are defined here, so each test picks its own modes.
 */

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "core/mining_mode_settings.h"
#include "host_test.h"
#include "nvs_flash.h"

#include <cstring>

using PMCore::ConfigManager;
using namespace PMCore;

namespace
{

BoardConfig::MiningModeConfig g_modes[2] = {
    {"quiet", 430U, 330U, 0U, 0U, 0U, 0U},
    {"turbo", 620U, 336U, 0U, 0U, 0U, 0U},
};

/// The same modes with the Bitcube's fan-speed caps.
void capModes(bool on)
{
    g_modes[0].max_fan_rpm = on ? 2100U : 0U;
    g_modes[0].fan_target_c = on ? 85U : 0U;
    g_modes[1].max_fan_rpm = on ? 3300U : 0U;
    g_modes[1].fan_target_c = on ? 85U : 0U;
    g_modes[0].fan_full_rpm = on ? 4500U : 0U;
    g_modes[1].fan_full_rpm = on ? 4500U : 0U;
}
size_t g_mode_count = 2U;
const char *g_default_mode = "quiet";

ConfigManager &cfg()
{
    return ConfigManager::instance();
}

void fresh()
{
    test_stubs::nvs::state().entries.clear();
    test_stubs::nvs::state().set_counts.clear();
    g_mode_count = 2U;
    capModes(false);
    g_default_mode = "quiet";
    if (cfg().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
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
    return g_default_mode;
}
} // namespace BoardConfig

TEST(no_saved_mode_resolves_to_board_default)
{
    fresh();
    char mode[kMiningModeIdMaxLength + 1U] = {};
    ASSERT_TRUE(loadCurrentMiningModeId(cfg(), mode, sizeof(mode)));
    ASSERT_STREQ(mode, "quiet");
}

TEST(unknown_saved_mode_falls_back_to_default)
{
    fresh();
    cfg().setString("mining_mode", "normal"); // a mode this board no longer has
    char mode[kMiningModeIdMaxLength + 1U] = {};
    ASSERT_TRUE(loadCurrentMiningModeId(cfg(), mode, sizeof(mode)));
    ASSERT_STREQ(mode, "quiet");
}

TEST(saved_known_mode_is_used)
{
    fresh();
    cfg().setString("mining_mode", "turbo");
    char mode[kMiningModeIdMaxLength + 1U] = {};
    ASSERT_TRUE(loadCurrentMiningModeId(cfg(), mode, sizeof(mode)));
    ASSERT_STREQ(mode, "turbo");
}

TEST(missing_default_id_uses_first_mode)
{
    fresh();
    g_default_mode = "";
    ASSERT_STREQ(findDefaultMiningModeConfig()->id, "quiet");
    g_default_mode = "nonexistent";
    ASSERT_STREQ(findDefaultMiningModeConfig()->id, "quiet");
}

TEST(board_without_modes_has_no_preset_support)
{
    fresh();
    g_mode_count = 0U;
    ASSERT_FALSE(hasMiningModePresetSupport());
    char mode[kMiningModeIdMaxLength + 1U] = {};
    ASSERT_FALSE(loadCurrentMiningModeId(cfg(), mode, sizeof(mode)));
    EffectiveMiningModePreset preset = {};
    ASSERT_FALSE(loadEffectiveMiningModePresetById(cfg(), "quiet", &preset));
}

TEST(preset_without_override_is_the_board_preset)
{
    fresh();
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.index, 1U);
    ASSERT_EQ(preset.frequency_mhz, 620U);
    ASSERT_EQ(preset.voltage_mv, 336U);
}

TEST(override_applies_only_when_its_id_matches)
{
    fresh();
    cfg().setString("mm1_id", "normal"); // written by firmware whose index 1 was another mode
    cfg().setUint32("mm1_fq", 999U);
    cfg().setUint32("mm1_vm", 400U);
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.frequency_mhz, 620U);
    ASSERT_EQ(preset.voltage_mv, 336U);

    cfg().setString("mm1_id", "turbo");
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.frequency_mhz, 999U);
    ASSERT_EQ(preset.voltage_mv, 400U);
}

TEST(partial_override_keeps_board_value_for_the_other_field)
{
    fresh();
    cfg().setString("mm0_id", "quiet");
    cfg().setUint32("mm0_vm", 325U);
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "quiet", &preset));
    ASSERT_EQ(preset.frequency_mhz, 430U);
    ASSERT_EQ(preset.voltage_mv, 325U);
}

TEST(preset_keys_fit_the_nvs_key_limit)
{
    char key[16] = {};
    const char *suffixes[] = {"id", "fq", "vm"};
    for (size_t index = 0U; index < 10U; index++)
    {
        for (const char *suffix : suffixes)
        {
            ASSERT_TRUE(makeMiningModePresetNvsKey(key, sizeof(key), index, suffix));
            ASSERT_TRUE(std::strlen(key) <= 15U);
        }
    }
    char tiny[5] = {};
    ASSERT_FALSE(makeMiningModePresetNvsKey(tiny, sizeof(tiny), 0U, "id"));
    ASSERT_FALSE(makeMiningModePresetNvsKey(key, sizeof(key), 0U, ""));
}

TEST(persisting_preset_fields_writes_an_override_the_loader_uses)
{
    fresh();
    const uint32_t voltage_mv = 340U;
    ASSERT_EQ(persistMiningModePresetFields(cfg(), 1U, "turbo", nullptr, &voltage_mv), ESP_OK);
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 340U);
    ASSERT_EQ(preset.frequency_mhz, 620U); // not written: board value
}

// A raw mining.voltage / mining.frequency write rewrote the selected mode's preset. On a board with
// modes a raw write is now running-only, so a reboot or a mode re-apply restores the preset; on a
// board without modes it is the setting itself.
TEST(raw_mining_settings_persist_only_on_boards_without_modes)
{
    fresh();
    ASSERT_FALSE(rawMiningSettingsPersist());
    g_mode_count = 0U;
    ASSERT_TRUE(rawMiningSettingsPersist());
}

// Voltage autotune floor (pm_calib).

TEST(unit_floor_raises_the_preset_and_an_override_cannot_undercut_it)
{
    fresh();
    ASSERT_EQ(persistUnitVoltageFloorMv(1U, "turbo", 342U), ESP_OK);
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 342U);
    const uint32_t lower = 330U;
    ASSERT_EQ(persistMiningModePresetFields(cfg(), 1U, "turbo", nullptr, &lower), ESP_OK);
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 342U);
    const uint32_t higher = 350U;
    ASSERT_EQ(persistMiningModePresetFields(cfg(), 1U, "turbo", nullptr, &higher), ESP_OK);
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 350U);
    // The other mode keeps its own value.
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "quiet", &preset));
    ASSERT_EQ(preset.voltage_mv, 330U);
}

TEST(unit_floor_under_another_mode_id_is_ignored)
{
    fresh();
    ASSERT_EQ(persistUnitVoltageFloorMv(1U, "eco", 350U), ESP_OK); // index 1 was "eco" once
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 336U);
    ASSERT_EQ(loadUnitVoltageFloorMv(1U, "turbo"), 0U);
}

TEST(unit_floor_survives_the_settings_erase)
{
    fresh();
    ASSERT_EQ(persistUnitVoltageFloorMv(0U, "quiet", 334U), ESP_OK);
    ASSERT_EQ(cfg().eraseAll(), ESP_OK); // what FactoryReset::eraseSettings() runs
    ASSERT_EQ(loadUnitVoltageFloorMv(0U, "quiet"), 334U);
}

// Fan-speed caps and the fan tune's point.

TEST(the_running_modes_fan_cap_is_known_without_nvs)
{
    fresh();
    capModes(true);
    publishActiveMode("quiet");
    ASSERT_EQ(activeModeFanCap().max_rpm, 2100U);
    ASSERT_EQ(activeModeFanCap().target_c, 85U);
    ASSERT_EQ(activeModeFanCap().full_duty_rpm, 4500U);
    publishActiveMode("turbo");
    ASSERT_EQ(activeModeFanCap().max_rpm, 3300U);
    publishActiveMode("gone");
    ASSERT_EQ(activeModeFanCap().max_rpm, 0U);
}

// The four production cubes carry floors the raise-only autotune left: a capped mode must start
// from its preset, not from those.
TEST(a_capped_mode_ignores_the_old_voltage_floor)
{
    fresh();
    ASSERT_EQ(persistUnitVoltageFloorMv(1U, "turbo", 356U), ESP_OK);
    EffectiveMiningModePreset preset = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 356U);
    capModes(true);
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &preset));
    ASSERT_EQ(preset.voltage_mv, 336U);
}

TEST(a_tune_point_belongs_to_its_mode_and_preset_and_survives_the_settings_erase)
{
    fresh();
    capModes(true);
    EffectiveMiningModePreset turbo = {};
    EffectiveMiningModePreset quiet = {};
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "turbo", &turbo));
    ASSERT_TRUE(loadEffectiveMiningModePresetById(cfg(), "quiet", &quiet));
    ASSERT_EQ(loadUnitTunePoint(turbo).frequency_mhz, 620U); // none yet: the preset
    ASSERT_EQ(persistUnitTunePoint(turbo, {632U, 330U}), ESP_OK);
    ASSERT_EQ(loadUnitTunePoint(turbo).frequency_mhz, 632U);
    ASSERT_EQ(loadUnitTunePoint(turbo).voltage_mv, 330U);
    ASSERT_EQ(loadUnitTunePoint(quiet).frequency_mhz, 430U);

    EffectiveMiningModePreset changed = turbo;
    changed.voltage_mv = 340U; // the owner's new preset is a new start
    ASSERT_EQ(loadUnitTunePoint(changed).voltage_mv, 340U);
    changed = turbo;
    changed.id = "eco"; // another mode at this index
    ASSERT_EQ(loadUnitTunePoint(changed).frequency_mhz, 620U);

    ASSERT_EQ(cfg().eraseAll(), ESP_OK); // what FactoryReset::eraseSettings() runs
    ASSERT_EQ(loadUnitTunePoint(turbo).voltage_mv, 330U);
}

TEST(autotune_mode_is_the_active_mode_or_default_without_modes)
{
    fresh();
    cfg().setString("mining_mode", "turbo");
    size_t index = 99U;
    char id[kMiningModeIdMaxLength + 1U] = {};
    ASSERT_TRUE(loadAutotuneMode(cfg(), &index, id, sizeof(id)));
    ASSERT_EQ(index, 1U);
    ASSERT_STREQ(id, "turbo");
    g_mode_count = 0U;
    ASSERT_TRUE(loadAutotuneMode(cfg(), &index, id, sizeof(id)));
    ASSERT_EQ(index, 0U);
    ASSERT_STREQ(id, kNoModeAutotuneId);
}

PM_HOST_TEST_MAIN()
