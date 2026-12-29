// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace PMCore
{

/// NVS key of the active mining mode id. Stored on devices: never changes.
inline constexpr const char *NVS_KEY_MINING_MODE = "mining_mode";

static constexpr size_t kMiningModeIdMaxLength = 16U;

struct EffectiveMiningModePreset
{
    const char *id;
    uint32_t frequency_mhz;
    uint32_t voltage_mv;
    uint32_t vr_frequency_khz;
    size_t index;
};

/**
 * @brief Whether a mode id means the Quiet mode ("quiet", or the legacy "eco")
 *
 * The one product rule behind every Quiet/Turbo styling decision (accents,
 * labels, LED colours and breathing); anything else styles as Turbo. Call this
 * rather than comparing mode ids.
 */
inline bool isQuietMiningMode(const char *mode_id)
{
    if (mode_id == nullptr)
    {
        return false;
    }
    return (std::strcmp(mode_id, "quiet") == 0) || (std::strcmp(mode_id, "eco") == 0);
}

bool hasMiningModePresetSupport();
const BoardConfig::MiningModeConfig *findMiningModeConfigById(const char *mode_id);
const BoardConfig::MiningModeConfig *findDefaultMiningModeConfig();
// The loaders below store a missing key's default unless @p persist_if_missing
// is false (the hash-rail re-arm reads without writing NVS).
bool loadCurrentMiningModeId(ConfigManager &cfg, char *out_mode_id, size_t out_mode_id_len,
                             bool persist_if_missing = true);
bool makeMiningModePresetNvsKey(char *out_key, size_t out_key_size, size_t preset_index,
                                const char *suffix);
bool loadEffectiveMiningModePresetByIndex(ConfigManager &cfg, size_t preset_index,
                                          EffectiveMiningModePreset *out_preset,
                                          bool persist_if_missing = true);
bool loadEffectiveMiningModePresetById(ConfigManager &cfg, const char *mode_id,
                                       EffectiveMiningModePreset *out_preset,
                                       bool persist_if_missing = true);

/**
 * @brief Store a preset override: mmN_id plus the fields given (nullptr = leave as is)
 *
 * The only writer of preset overrides; reached through POST mining.mode_presets.
 */
esp_err_t persistMiningModePresetFields(ConfigManager &cfg, size_t preset_index, const char *mode_id,
                                        const uint32_t *frequency_mhz, const uint32_t *voltage_mv);

/// NVS namespace of the per-unit values a factory reset keeps: FactoryReset::eraseSettings()
/// erases the settings namespace (pm_miner) only.
inline constexpr const char *kUnitCalibrationNvsNamespace = "pm_calib";
/// The mode id a board without mining modes files its unit values under (index 0).
inline constexpr const char *kNoModeAutotuneId = "default";

/**
 * @brief The unit's own voltage floor for a preset, per-ASIC mV (voltage autotune); 0 = none
 *
 * Kept in kUnitCalibrationNvsNamespace under vt<index>_id / vt<index>_vm, and used only
 * when the stored id matches @p mode_id (a reordered preset list must not inherit it).
 */
uint32_t loadUnitVoltageFloorMv(size_t preset_index, const char *mode_id);

/// Store the unit's voltage floor for a preset (voltage autotune only).
esp_err_t persistUnitVoltageFloorMv(size_t preset_index, const char *mode_id,
                                    uint32_t voltage_mv);

/// A mode's fan-speed cap; max_rpm 0 = none.
struct ModeFanCap
{
    uint32_t max_rpm;
    uint32_t target_c;      ///< what the fan holds in this mode
    uint32_t full_duty_rpm; ///< what 100 % duty is taken to make until a tach answers
};

/// The cap of the board's mode at @p preset_index.
ModeFanCap modeFanCap(size_t preset_index);

/// Tell the rest of the firmware which mode runs (DvfsController, at boot and on a switch).
void publishActiveMode(const char *mode_id);

/// The running mode's cap, from any task, without reading NVS. None until the first publish.
ModeFanCap activeModeFanCap();

/// Where a unit runs a mode: the clock and voltage the fan tune settled on.
struct UnitTunePoint
{
    uint32_t frequency_mhz;
    uint32_t voltage_mv; ///< per-ASIC
};

/**
 * @brief The unit's saved tune point for a preset, else the preset's own clock and voltage
 *
 * Kept in kUnitCalibrationNvsNamespace under ft<index>_id / _fr / _pt, and used only for the
 * mode and preset it was tuned from: a preset the owner changes is a new start.
 */
UnitTunePoint loadUnitTunePoint(const EffectiveMiningModePreset &preset);

/// Store the unit's tune point for a preset (the fan tune only).
esp_err_t persistUnitTunePoint(const EffectiveMiningModePreset &preset, const UnitTunePoint &point);

/**
 * @brief The mode the voltage autotune files its result under
 *
 * The active mode's preset index and id; index 0 and kNoModeAutotuneId on a board without
 * mining modes. Reads NVS, writes nothing.
 */
bool loadAutotuneMode(ConfigManager &cfg, size_t *out_index, char *out_id, size_t out_id_len);

/**
 * @brief Whether a raw mining.voltage / mining.frequency write is saved for the next boot
 *
 * On a board with mining modes the mode is the setting: a raw write (a sweep script) changes the
 * running chip only, and a reboot or re-applying the mode restores the preset. Without modes the
 * raw value is the configuration and is saved.
 */
bool rawMiningSettingsPersist();

} // namespace PMCore
