// SPDX-License-Identifier: GPL-3.0-only
#include "mining_mode_settings.h"
#include "nvs.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace PMCore
{

bool hasMiningModePresetSupport()
{
    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    return (mode_cfgs != nullptr) && (mode_count > 0U);
}

const BoardConfig::MiningModeConfig *findMiningModeConfigById(const char *mode_id)
{
    if (mode_id == nullptr || mode_id[0] == '\0')
    {
        return nullptr;
    }

    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    if (mode_cfgs == nullptr || mode_count == 0U)
    {
        return nullptr;
    }

    for (size_t i = 0U; i < mode_count; i++)
    {
        if (mode_cfgs[i].id != nullptr && std::strcmp(mode_cfgs[i].id, mode_id) == 0)
        {
            return &mode_cfgs[i];
        }
    }

    return nullptr;
}

const BoardConfig::MiningModeConfig *findDefaultMiningModeConfig()
{
    const char *default_mode_id = BoardConfig::getDefaultMiningModeId();
    if (default_mode_id != nullptr && default_mode_id[0] != '\0')
    {
        const BoardConfig::MiningModeConfig *mode_cfg = findMiningModeConfigById(default_mode_id);
        if (mode_cfg != nullptr)
        {
            return mode_cfg;
        }
    }

    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    if (mode_cfgs == nullptr || mode_count == 0U)
    {
        return nullptr;
    }

    return &mode_cfgs[0];
}

bool loadCurrentMiningModeId(ConfigManager &cfg, char *out_mode_id, size_t out_mode_id_len,
                             bool persist_if_missing)
{
    if (out_mode_id == nullptr || out_mode_id_len == 0U)
    {
        return false;
    }

    out_mode_id[0] = '\0';

    const BoardConfig::MiningModeConfig *default_mode_cfg = findDefaultMiningModeConfig();
    const char *default_mode_id =
        (default_mode_cfg != nullptr && default_mode_cfg->id != nullptr) ? default_mode_cfg->id : "";
    size_t mode_len = out_mode_id_len;
    cfg.getString(NVS_KEY_MINING_MODE, out_mode_id, &mode_len, default_mode_id,
                  persist_if_missing);

    if (findMiningModeConfigById(out_mode_id) == nullptr)
    {
        std::snprintf(out_mode_id, out_mode_id_len, "%s", default_mode_id);
    }

    return out_mode_id[0] != '\0';
}

bool makeMiningModePresetNvsKey(char *out_key, size_t out_key_size, size_t preset_index,
                                const char *suffix)
{
    if (out_key == nullptr || out_key_size == 0U || suffix == nullptr || suffix[0] == '\0')
    {
        return false;
    }

    int written = std::snprintf(out_key, out_key_size, "mm%u_%s",
                                static_cast<unsigned>(preset_index), suffix);
    return (written > 0) && (static_cast<size_t>(written) < out_key_size);
}

/// The board preset with the owner's mm<N>_* overrides; the unit floor comes on top.
static bool loadPresetWithOverrides(ConfigManager &cfg, size_t preset_index,
                                    EffectiveMiningModePreset *out_preset, bool persist_if_missing)
{
    if (out_preset == nullptr)
    {
        return false;
    }

    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    if (mode_cfgs == nullptr || preset_index >= mode_count)
    {
        return false;
    }

    const BoardConfig::MiningModeConfig &mode_cfg = mode_cfgs[preset_index];
    if (mode_cfg.id == nullptr || mode_cfg.id[0] == '\0')
    {
        return false;
    }

    *out_preset = {
        mode_cfg.id,
        mode_cfg.frequency_mhz,
        mode_cfg.voltage_mv,
        mode_cfg.vr_frequency_khz,
        preset_index,
    };

    char id_key[16] = {};
    if (!makeMiningModePresetNvsKey(id_key, sizeof(id_key), preset_index, "id"))
    {
        return true;
    }

    char stored_id[kMiningModeIdMaxLength + 1U] = {};
    size_t stored_id_len = sizeof(stored_id);
    esp_err_t id_err = cfg.getString(id_key, stored_id, &stored_id_len);
    if (id_err != ESP_OK || std::strcmp(stored_id, mode_cfg.id) != 0)
    {
        return true;
    }

    char key[16] = {};
    if (makeMiningModePresetNvsKey(key, sizeof(key), preset_index, "fq"))
    {
        cfg.getUint32(key, &out_preset->frequency_mhz, out_preset->frequency_mhz,
                      persist_if_missing);
    }
    if (makeMiningModePresetNvsKey(key, sizeof(key), preset_index, "vm"))
    {
        cfg.getUint32(key, &out_preset->voltage_mv, out_preset->voltage_mv, persist_if_missing);
    }
    return true;
}

bool loadEffectiveMiningModePresetByIndex(ConfigManager &cfg, size_t preset_index,
                                          EffectiveMiningModePreset *out_preset,
                                          bool persist_if_missing)
{
    if (!loadPresetWithOverrides(cfg, preset_index, out_preset, persist_if_missing))
    {
        return false;
    }
    if (modeFanCap(preset_index).max_rpm != 0U)
    {
        return true; // the fan tune moves the voltage both ways: an old floor must not hold it up
    }
    // The voltage the autotune found for this unit is a floor: an override never undercuts it.
    const uint32_t floor_mv = loadUnitVoltageFloorMv(preset_index, out_preset->id);
    if (floor_mv > out_preset->voltage_mv)
    {
        out_preset->voltage_mv = floor_mv;
    }
    return true;
}

bool loadEffectiveMiningModePresetById(ConfigManager &cfg, const char *mode_id,
                                       EffectiveMiningModePreset *out_preset,
                                       bool persist_if_missing)
{
    if (mode_id == nullptr || mode_id[0] == '\0')
    {
        return false;
    }

    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    if (mode_cfgs == nullptr || mode_count == 0U)
    {
        return false;
    }

    for (size_t i = 0U; i < mode_count; i++)
    {
        if (mode_cfgs[i].id != nullptr && std::strcmp(mode_cfgs[i].id, mode_id) == 0)
        {
            return loadEffectiveMiningModePresetByIndex(cfg, i, out_preset, persist_if_missing);
        }
    }

    return false;
}

esp_err_t persistMiningModePresetFields(ConfigManager &cfg, size_t preset_index, const char *mode_id,
                                        const uint32_t *frequency_mhz, const uint32_t *voltage_mv)
{
    char key[16] = {};
    if (!makeMiningModePresetNvsKey(key, sizeof(key), preset_index, "id"))
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = cfg.setString(key, mode_id);
    if (err != ESP_OK)
    {
        return err;
    }

    if (frequency_mhz != nullptr)
    {
        if (!makeMiningModePresetNvsKey(key, sizeof(key), preset_index, "fq"))
        {
            return ESP_ERR_INVALID_ARG;
        }
        err = cfg.setUint32(key, *frequency_mhz);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    if (voltage_mv != nullptr)
    {
        if (!makeMiningModePresetNvsKey(key, sizeof(key), preset_index, "vm"))
        {
            return ESP_ERR_INVALID_ARG;
        }
        err = cfg.setUint32(key, *voltage_mv);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    return ESP_OK;
}

/// <prefix><index>_<suffix>, the per-unit keys in kUnitCalibrationNvsNamespace: vt (voltage
/// floor) and ft (fan tune point).
static bool makeUnitNvsKey(char *out_key, size_t out_key_size, const char *prefix,
                           size_t preset_index, const char *suffix)
{
    const int written = std::snprintf(out_key, out_key_size, "%s%u_%s", prefix,
                                      static_cast<unsigned>(preset_index), suffix);
    return (written > 0) && (static_cast<size_t>(written) < out_key_size);
}

uint32_t loadUnitVoltageFloorMv(size_t preset_index, const char *mode_id)
{
    if ((mode_id == nullptr) || (mode_id[0] == '\0'))
    {
        return 0U;
    }
    char id_key[16] = {};
    char vm_key[16] = {};
    if (!makeUnitNvsKey(id_key, sizeof(id_key), "vt", preset_index, "id") ||
        !makeUnitNvsKey(vm_key, sizeof(vm_key), "vt", preset_index, "vm"))
    {
        return 0U;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kUnitCalibrationNvsNamespace, NVS_READONLY, &handle) != ESP_OK)
    {
        return 0U; // never written: the namespace does not exist yet
    }
    char stored_id[kMiningModeIdMaxLength + 1U] = {};
    size_t stored_id_len = sizeof(stored_id);
    uint32_t floor_mv = 0U;
    if ((nvs_get_str(handle, id_key, stored_id, &stored_id_len) != ESP_OK) ||
        (std::strcmp(stored_id, mode_id) != 0) || (nvs_get_u32(handle, vm_key, &floor_mv) != ESP_OK))
    {
        floor_mv = 0U;
    }
    nvs_close(handle);
    return floor_mv;
}

esp_err_t persistUnitVoltageFloorMv(size_t preset_index, const char *mode_id,
                                    uint32_t voltage_mv)
{
    if ((mode_id == nullptr) || (mode_id[0] == '\0'))
    {
        return ESP_ERR_INVALID_ARG;
    }
    char id_key[16] = {};
    char vm_key[16] = {};
    if (!makeUnitNvsKey(id_key, sizeof(id_key), "vt", preset_index, "id") ||
        !makeUnitNvsKey(vm_key, sizeof(vm_key), "vt", preset_index, "vm"))
    {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kUnitCalibrationNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return err;
    }
    err = nvs_set_str(handle, id_key, mode_id);
    if (err == ESP_OK)
    {
        err = nvs_set_u32(handle, vm_key, voltage_mv);
    }
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

/// Index of the running mode in the board's table; past its end = none published.
static std::atomic<size_t> s_active_mode_index{SIZE_MAX};

ModeFanCap modeFanCap(size_t preset_index)
{
    const BoardConfig::MiningModeConfig *modes = BoardConfig::getMiningModeConfigs();
    if ((modes == nullptr) || (preset_index >= BoardConfig::getMiningModeCount()))
    {
        return {};
    }
    return {modes[preset_index].max_fan_rpm, modes[preset_index].fan_target_c,
            modes[preset_index].fan_full_rpm};
}

void publishActiveMode(const char *mode_id)
{
    const BoardConfig::MiningModeConfig *modes = BoardConfig::getMiningModeConfigs();
    const BoardConfig::MiningModeConfig *mode = findMiningModeConfigById(mode_id);
    s_active_mode_index.store((mode != nullptr) ? static_cast<size_t>(mode - modes) : SIZE_MAX,
                              std::memory_order_relaxed);
}

ModeFanCap activeModeFanCap()
{
    return modeFanCap(s_active_mode_index.load(std::memory_order_relaxed));
}

/// Two 16-bit values in one key, so a power cut never leaves half a pair.
static constexpr uint32_t packPair(uint32_t high, uint32_t low)
{
    return (high << 16U) | (low & 0xFFFFU);
}

UnitTunePoint loadUnitTunePoint(const EffectiveMiningModePreset &preset)
{
    const UnitTunePoint own = {preset.frequency_mhz, preset.voltage_mv};
    char id_key[16] = {};
    char from_key[16] = {};
    char point_key[16] = {};
    if ((preset.id == nullptr) ||
        !makeUnitNvsKey(id_key, sizeof(id_key), "ft", preset.index, "id") ||
        !makeUnitNvsKey(from_key, sizeof(from_key), "ft", preset.index, "fr") ||
        !makeUnitNvsKey(point_key, sizeof(point_key), "ft", preset.index, "pt"))
    {
        return own;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kUnitCalibrationNvsNamespace, NVS_READONLY, &handle) != ESP_OK)
    {
        return own; // never written: the namespace does not exist yet
    }
    char stored_id[kMiningModeIdMaxLength + 1U] = {};
    size_t stored_id_len = sizeof(stored_id);
    uint32_t from = 0U;
    uint32_t point = 0U;
    const bool found =
        (nvs_get_str(handle, id_key, stored_id, &stored_id_len) == ESP_OK) &&
        (std::strcmp(stored_id, preset.id) == 0) &&
        (nvs_get_u32(handle, from_key, &from) == ESP_OK) &&
        (from == packPair(preset.frequency_mhz, preset.voltage_mv)) &&
        (nvs_get_u32(handle, point_key, &point) == ESP_OK);
    nvs_close(handle);
    const UnitTunePoint tuned = {point >> 16U, point & 0xFFFFU};
    return (found && (tuned.frequency_mhz != 0U) && (tuned.voltage_mv != 0U)) ? tuned : own;
}

esp_err_t persistUnitTunePoint(const EffectiveMiningModePreset &preset, const UnitTunePoint &point)
{
    char id_key[16] = {};
    char from_key[16] = {};
    char point_key[16] = {};
    if ((preset.id == nullptr) || (preset.id[0] == '\0') ||
        !makeUnitNvsKey(id_key, sizeof(id_key), "ft", preset.index, "id") ||
        !makeUnitNvsKey(from_key, sizeof(from_key), "ft", preset.index, "fr") ||
        !makeUnitNvsKey(point_key, sizeof(point_key), "ft", preset.index, "pt"))
    {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kUnitCalibrationNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return err;
    }
    // The point before what it belongs to: a cut in between leaves it unused, not misused.
    err = nvs_set_u32(handle, point_key, packPair(point.frequency_mhz, point.voltage_mv));
    if (err == ESP_OK)
    {
        err = nvs_set_u32(handle, from_key, packPair(preset.frequency_mhz, preset.voltage_mv));
    }
    if (err == ESP_OK)
    {
        err = nvs_set_str(handle, id_key, preset.id);
    }
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

bool loadAutotuneMode(ConfigManager &cfg, size_t *out_index, char *out_id, size_t out_id_len)
{
    if ((out_index == nullptr) || (out_id == nullptr) || (out_id_len == 0U))
    {
        return false;
    }
    if (!hasMiningModePresetSupport())
    {
        *out_index = 0U;
        std::snprintf(out_id, out_id_len, "%s", kNoModeAutotuneId);
        return true;
    }
    if (!loadCurrentMiningModeId(cfg, out_id, out_id_len, false))
    {
        return false;
    }
    const BoardConfig::MiningModeConfig *mode_cfgs = BoardConfig::getMiningModeConfigs();
    const size_t mode_count = BoardConfig::getMiningModeCount();
    for (size_t i = 0U; i < mode_count; i++)
    {
        if ((mode_cfgs[i].id != nullptr) && (std::strcmp(mode_cfgs[i].id, out_id) == 0))
        {
            *out_index = i;
            return true;
        }
    }
    return false;
}

bool rawMiningSettingsPersist()
{
    return !hasMiningModePresetSupport();
}

} // namespace PMCore
