// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file dvfs_controller.cpp
 * @brief DVFS apply paths, their persistence and the rail topology math
 *
 * Every write of the operating point goes through this file: the mode presets, the raw mining.*
 * writes, the boot apply and the hash-rail re-arm. A re-arm writes no NVS.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/dvfs_controller.h"
#include "core/config_manager.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "esp_log.h"
#include <cmath>
#include <cstdio>
#include <cstring>

static const char *const TAG = "DvfsController";

namespace
{

/// getInt32 default that tells a missing trim key from a stored value.
constexpr int32_t TRIM_MISSING_SENTINEL = -64;
constexpr uint32_t POWER_GOOD_TIMEOUT_MS = 5000U;

uint8_t primaryAsicChipCount()
{
    const size_t asic_count = BoardConfig::getAsicCount();
    const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
    if (asic_count == 0U || asic_cfgs == nullptr || asic_cfgs[0].chip_count == 0U)
    {
        return 1U;
    }
    return asic_cfgs[0].chip_count;
}

bool primaryAsicPowerSeries()
{
    const size_t asic_count = BoardConfig::getAsicCount();
    const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
    if (asic_count == 0U || asic_cfgs == nullptr)
    {
        return false;
    }
    return asic_cfgs[0].power_topology == BoardConfig::AsicPowerTopology::Series;
}

} // namespace

namespace PMMining
{

DvfsController &DvfsController::instance()
{
    static DvfsController controller;
    return controller;
}

void DvfsController::bind(const Deps &deps)
{
    asic_count_ = 0U;
    for (size_t i = 0U; (deps.asics != nullptr) && (i < deps.asic_count) &&
                        (asic_count_ < (BoardConfig::kAsicConfigCount + 1U));
         i++)
    {
        if (deps.asics[i] != nullptr)
        {
            asics_[asic_count_] = deps.asics[i];
            asic_count_++;
        }
    }
    vr_count_ = 0U;
    for (size_t i = 0U; (deps.vrs != nullptr) && (i < deps.vr_count) &&
                        (vr_count_ < (BoardConfig::kVRConfigCount + 1U));
         i++)
    {
        if (deps.vrs[i] != nullptr)
        {
            vrs_[vr_count_] = deps.vrs[i];
            vr_count_++;
        }
    }
    trim_only_rail_ = deps.trim_only_rail;
    start_hash_rails_ = deps.start_hash_rails;
    start_hash_rails_ctx_ = deps.start_hash_rails_ctx;
}

void DvfsController::setCoordinator(IAsicFrequencyApplier *coordinator)
{
    coordinator_ = coordinator;
}

uint32_t DvfsController::railMvToPerAsicMv(uint32_t rail_mv)
{
    if (!primaryAsicPowerSeries())
    {
        return rail_mv;
    }
    const uint32_t chips = static_cast<uint32_t>(primaryAsicChipCount());
    return (rail_mv + (chips / 2U)) / chips;
}

uint32_t DvfsController::perAsicMvToRailMv(uint32_t per_asic_mv)
{
    if (!primaryAsicPowerSeries())
    {
        return per_asic_mv;
    }
    const uint32_t chips = static_cast<uint32_t>(primaryAsicChipCount());
    if (chips == 0U || per_asic_mv > (UINT32_MAX / chips))
    {
        return UINT32_MAX;
    }
    return per_asic_mv * chips;
}

float DvfsController::railVoltsToPerAsicVolts(float rail_v)
{
    if (!primaryAsicPowerSeries())
    {
        return rail_v;
    }
    return rail_v / static_cast<float>(primaryAsicChipCount());
}

// ===================================================================
// Regulator passes
// ===================================================================

template <typename Op>
DvfsController::VrOutcome DvfsController::forEachControlVr(Op op, bool skip_not_supported,
                                                           bool abort_on_first_error,
                                                           const char *what) const
{
    VrOutcome outcome = {};
    for (size_t i = 0U; i < vr_count_; i++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = vrs_[i];
        if (vr == nullptr || !vr->supportsVoltageControl())
        {
            continue;
        }

        const esp_err_t err = op(*vr);
        if (skip_not_supported && (err == ESP_ERR_NOT_SUPPORTED))
        {
            continue;
        }
        outcome.any_supported = true;
        if (err == ESP_OK)
        {
            outcome.any_ok = true;
            continue;
        }

        ESP_LOGW(TAG, "Failed to set VR %s on %s: %s", what, vr->getName(), esp_err_to_name(err));
        if (outcome.first_err == ESP_OK)
        {
            outcome.first_err = err;
        }
        if (abort_on_first_error)
        {
            break;
        }
    }
    return outcome;
}

DvfsController::VrOutcome DvfsController::applyVoltageToRail(uint32_t rail_mv,
                                                             bool abort_on_first_error) const
{
    return forEachControlVr(
        [rail_mv](PMVoltageRegulator::IVoltageRegulator &vr) -> esp_err_t
        {
            const esp_err_t err = vr.setVoltage(rail_mv);
            if (err == ESP_OK)
            {
                const esp_err_t pg_err = vr.waitForPowerGood(POWER_GOOD_TIMEOUT_MS);
                if (pg_err != ESP_OK)
                {
                    ESP_LOGW(TAG, "VR power-good timeout after %lu mV on %s: %s",
                             static_cast<unsigned long>(rail_mv), vr.getName(),
                             esp_err_to_name(pg_err));
                }
            }
            return err;
        },
        false, abort_on_first_error, "voltage");
}

// ===================================================================
// Boot and re-arm
// ===================================================================

uint32_t DvfsController::configuredRailMv()
{
    uint32_t rail_mv = 0U;
    // 0 tells a missing key from a stored voltage; a miss is not persisted here
    // (loadPersistedAtBoot() seeds the key).
    (void)PMCore::ConfigManager::instance().getUint32(kNvsKeyAsicVoltage, &rail_mv, 0U, false);
    if (rail_mv != 0U)
    {
        return rail_mv;
    }
    const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
    if ((BoardConfig::getAsicCount() > 0U) && (asic_cfgs != nullptr))
    {
        return asic_cfgs[0].default_voltage;
    }
    const BoardConfig::VRConfig *primary_vr_cfg =
        PMVoltageRegulator::findPrimaryVoltageControlVrConfig();
    return (primary_vr_cfg != nullptr) ? primary_vr_cfg->default_voltage : 0U;
}

DvfsController::PersistedSettings DvfsController::loadPersistedAtBoot()
{
    const PersistedSettings settings = loadPersistedSettings(true);
    PMCore::publishActiveMode(settings.mining_mode);
    return settings;
}

DvfsController::PersistedSettings DvfsController::readPersisted()
{
    return loadPersistedSettings(false);
}

DvfsController::PersistedSettings DvfsController::loadPersistedSettings(bool repair_nvs)
{
    PersistedSettings settings = {{0}, 0U, 0U, 0, 0U, 0U};
    auto &cfg = PMCore::ConfigManager::instance();
    const BoardConfig::MiningModeConfig *default_mode_cfg = PMCore::findDefaultMiningModeConfig();
    if (default_mode_cfg != nullptr && default_mode_cfg->id != nullptr)
    {
        std::snprintf(settings.mining_mode, sizeof(settings.mining_mode), "%s",
                      default_mode_cfg->id);
    }
    (void)PMCore::loadCurrentMiningModeId(cfg, settings.mining_mode, sizeof(settings.mining_mode),
                                          repair_nvs);
    const BoardConfig::MiningModeConfig *active_mode_cfg =
        PMCore::findMiningModeConfigById(settings.mining_mode);
    PMCore::EffectiveMiningModePreset active_mode_preset = {};
    bool has_active_mode_preset = PMCore::loadEffectiveMiningModePresetById(
        cfg, settings.mining_mode, &active_mode_preset, repair_nvs);
    if (active_mode_cfg == nullptr && default_mode_cfg != nullptr)
    {
        std::snprintf(settings.mining_mode, sizeof(settings.mining_mode), "%s", default_mode_cfg->id);
        active_mode_cfg = default_mode_cfg;
        if (repair_nvs)
        {
            (void)cfg.setString(PMCore::NVS_KEY_MINING_MODE, settings.mining_mode);
        }
        has_active_mode_preset = PMCore::loadEffectiveMiningModePresetById(
            cfg, settings.mining_mode, &active_mode_preset, repair_nvs);
    }

    if (BoardConfig::getAsicCount() > 0U)
    {
        const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
        settings.asic_frequency_mhz = (has_active_mode_preset) ? active_mode_preset.frequency_mhz
                                                               : ((active_mode_cfg != nullptr)
                                                                      ? active_mode_cfg->frequency_mhz
                                                                      : asic_cfgs[0].default_frequency);
        cfg.getUint32(kNvsKeyAsicFrequency, &settings.asic_frequency_mhz,
                      settings.asic_frequency_mhz, repair_nvs);
    }

    // A mode with a fan-speed cap boots at the unit's tune point (the preset until it has
    // one), not at what an unfinished tune, or the raise-only autotune before it, left.
    const bool fan_capped = has_active_mode_preset &&
                            (PMCore::modeFanCap(active_mode_preset.index).max_rpm != 0U);
    if (fan_capped && repair_nvs)
    {
        const PMCore::UnitTunePoint point = PMCore::loadUnitTunePoint(active_mode_preset);
        settings.asic_frequency_mhz = point.frequency_mhz;
        (void)cfg.setUint32(kNvsKeyAsicFrequency, point.frequency_mhz);
        (void)cfg.setUint32(kNvsKeyAsicVoltage, perAsicMvToRailMv(point.voltage_mv));
    }

    if (BoardConfig::getVRCount() > 0U)
    {
        int32_t default_trim_steps = 0;
        const BoardConfig::VRConfig *primary_vr_cfg = PMVoltageRegulator::findPrimaryVoltageControlVrConfig();
        if (primary_vr_cfg != nullptr)
        {
            default_trim_steps = primary_vr_cfg->default_trim_steps;
        }
        if (default_trim_steps < kTrimStepsMin || default_trim_steps > kTrimStepsMax)
        {
            default_trim_steps = 0;
        }

        // One-time reset of a trim value no user could have chosen. Boards whose
        // regulator had no trim support still had a codegen-seeded
        // asic_trim_steps written at flash time, and the gateway never persisted
        // a user value there because every setVoltageTrimSteps call returned
        // ESP_ERR_NOT_SUPPORTED. Now that the SiC450 applies VOUT_TRIM, leaving
        // that stale value in place would shift the rail on the first boot after
        // an update. Boot only: the re-arm reads whatever trim NVS holds.
        uint32_t trim_migrated = 0U;
        cfg.getUint32(kNvsKeyTrimMigration, &trim_migrated, 0U, false);
        if (repair_nvs && (trim_migrated == 0U))
        {
            esp_err_t mig_err = cfg.setInt32(kNvsKeyAsicTrimSteps, default_trim_steps);
            if (mig_err == ESP_OK)
            {
                ESP_LOGI(TAG, "Reset stored ASIC trim to the board default (%ld steps)",
                         static_cast<long>(default_trim_steps));
                // Only latch the flag once the reset landed, so a failed write
                // is retried on the next boot.
                (void)cfg.setUint32(kNvsKeyTrimMigration, 1U);
            }
            else
            {
                ESP_LOGW(TAG, "Failed to reset stored ASIC trim: %s", esp_err_to_name(mig_err));
            }
        }

        cfg.getInt32(kNvsKeyAsicTrimSteps, &settings.asic_trim_steps, TRIM_MISSING_SENTINEL,
                     false);
        if (settings.asic_trim_steps < kTrimStepsMin || settings.asic_trim_steps > kTrimStepsMax)
        {
            settings.asic_trim_steps = default_trim_steps;
            if (repair_nvs)
            {
                esp_err_t trim_err = cfg.setInt32(kNvsKeyAsicTrimSteps, settings.asic_trim_steps);
                if (trim_err != ESP_OK)
                {
                    ESP_LOGW(TAG, "Failed to persist startup ASIC trim (%ld steps): %s",
                             static_cast<long>(settings.asic_trim_steps),
                             esp_err_to_name(trim_err));
                }
            }
        }

        // asic_voltage holds rail mV. A mode preset is per-ASIC mV (as applyPreset()
        // takes it), so a series chain multiplies it by its chip count; the ASIC's
        // default_voltage is already the rail's (configuredRailMv() uses it as is).
        uint32_t default_voltage_mv = 0U;
        if (BoardConfig::getAsicCount() > 0U)
        {
            if (has_active_mode_preset)
            {
                default_voltage_mv = perAsicMvToRailMv(active_mode_preset.voltage_mv);
            }
            else if (active_mode_cfg != nullptr)
            {
                default_voltage_mv = perAsicMvToRailMv(active_mode_cfg->voltage_mv);
            }
            else
            {
                const BoardConfig::AsicConfig *asic_cfgs = BoardConfig::getAsicConfigs();
                default_voltage_mv = asic_cfgs[0].default_voltage;
            }
        }
        else if (primary_vr_cfg != nullptr)
        {
            default_voltage_mv = primary_vr_cfg->default_voltage;
        }
        else
        {
            // No ASIC and no adjustable regulator: nothing to default to.
        }

        // Read from the canonical key first. A default of 0 tells a missing key
        // from a valid configured voltage.
        cfg.getUint32(kNvsKeyAsicVoltage, &settings.asic_voltage_mv, 0U, false);
        if (settings.asic_voltage_mv == 0U)
        {
            settings.asic_voltage_mv = default_voltage_mv;
            if (repair_nvs)
            {
                esp_err_t persist_err = cfg.setUint32(kNvsKeyAsicVoltage, settings.asic_voltage_mv);
                if (persist_err != ESP_OK)
                {
                    ESP_LOGW(TAG, "Failed to persist startup ASIC voltage (%lu mV): %s",
                             static_cast<unsigned long>(settings.asic_voltage_mv),
                             esp_err_to_name(persist_err));
                }
            }
        }

        // The unit's own floor (voltage autotune) survives a factory reset, which reseeds
        // asic_voltage to the preset: the rail never starts below what the unit needs.
        size_t floor_index = 0U;
        char floor_mode[PMCore::kMiningModeIdMaxLength + 1U] = {};
        if (!fan_capped &&
            PMCore::loadAutotuneMode(cfg, &floor_index, floor_mode, sizeof(floor_mode)))
        {
            const uint32_t floor_rail_mv =
                perAsicMvToRailMv(PMCore::loadUnitVoltageFloorMv(floor_index, floor_mode));
            if (floor_rail_mv > settings.asic_voltage_mv)
            {
                settings.asic_voltage_mv = floor_rail_mv;
                if (repair_nvs)
                {
                    (void)cfg.setUint32(kNvsKeyAsicVoltage, settings.asic_voltage_mv);
                }
            }
        }

        // Frequency source policy: use persisted NVS value only.
        const uint32_t default_vr_frequency_khz =
            (has_active_mode_preset) ? active_mode_preset.vr_frequency_khz
                                     : ((active_mode_cfg != nullptr)
                                            ? active_mode_cfg->vr_frequency_khz
                                            : 0U);
        cfg.getUint32(kNvsKeyVrFrequency, &settings.vr_frequency_khz, default_vr_frequency_khz,
                      repair_nvs);
        cfg.getUint32(kNvsKeyVrSlewRate, &settings.vr_slew_rate_uv_per_us, 0U, false);
    }

    return settings;
}

void DvfsController::applyPersistedBeforeVrInit(const PersistedSettings &settings) const
{
    if (settings.vr_frequency_khz > 0U)
    {
        const uint32_t khz = settings.vr_frequency_khz;
        (void)forEachControlVr([khz](PMVoltageRegulator::IVoltageRegulator &vr)
                               { return vr.setSwitchingFrequencyKHz(khz); },
                               true, false, "switching frequency");
    }
    if (settings.vr_slew_rate_uv_per_us > 0U)
    {
        const float mv_per_us = static_cast<float>(settings.vr_slew_rate_uv_per_us) / 1000.0f;
        (void)forEachControlVr([mv_per_us](PMVoltageRegulator::IVoltageRegulator &vr)
                               { return vr.setSlewRateMvPerUs(mv_per_us); },
                               true, false, "slew rate");
    }
}

void DvfsController::applyPersistedVrRuntime(const PersistedSettings &settings) const
{
    if ((settings.asic_voltage_mv > 0U) && !trim_only_rail_)
    {
        (void)applyVoltageToRail(settings.asic_voltage_mv, false);
    }
    const int32_t steps = settings.asic_trim_steps;
    (void)forEachControlVr([steps](PMVoltageRegulator::IVoltageRegulator &vr)
                           { return vr.setVoltageTrimSteps(steps); },
                           true, false, "trim");
}

void DvfsController::applyPersistedAsicFrequency(const PersistedSettings &settings) const
{
    if (settings.asic_frequency_mhz == 0U)
    {
        return;
    }
    for (size_t i = 0U; i < asic_count_; i++)
    {
        if (asics_[i] == nullptr)
        {
            continue;
        }
        const esp_err_t err = asics_[i]->setFrequency(settings.asic_frequency_mhz);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to apply persisted frequency on %s: %s", asics_[i]->getName(),
                     esp_err_to_name(err));
        }
    }
}

esp_err_t DvfsController::rearmHashRail() const
{
    if (start_hash_rails_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // The gate switched these rails off; whatever the regulator latched while it
    // was off (power-good lost, under-voltage) is our doing, and a driver left
    // FAULTED refuses start(). Clear it so the rail can come back. Also when the
    // driver still believes it is enabled: a fault hold gates a rail whose driver
    // went FAULTED while on (comm loss, over-current), and skipping those left
    // start() refusing with ESP_ERR_INVALID_STATE on every retry.
    for (size_t i = 0U; i < vr_count_; i++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = vrs_[i];
        if ((vr != nullptr) && vr->supportsOutputGating() &&
            (!vr->isEnabled() || (vr->getStatus() == PMVoltageRegulator::VRStatus::FAULTED)))
        {
            (void)vr->clearFaults();
        }
    }

    // NVS may have moved since boot (mode switch, raw mining.* write): read it
    // again, but leave the boot migrations and repairs to boot.
    const PersistedSettings settings = readPersisted();
    applyPersistedBeforeVrInit(settings);
    const esp_err_t err = start_hash_rails_(start_hash_rails_ctx_);
    if (err != ESP_OK)
    {
        return err;
    }
    // SiC450Driver::start() programs config_.default_voltage, so NVS has to win
    // again after every rail bring-up, exactly as it does at boot.
    applyPersistedVrRuntime(settings);
    return ESP_OK;
}

// ===================================================================
// Raw mining.* writes
// ===================================================================

DvfsController::RawResult DvfsController::setTrimSteps(int32_t trim_steps)
{
    RawResult result = {};
    int32_t applied = trim_steps;
    const VrOutcome outcome = forEachControlVr(
        [trim_steps, &applied](PMVoltageRegulator::IVoltageRegulator &vr) -> esp_err_t
        {
            const esp_err_t err = vr.setVoltageTrimSteps(trim_steps);
            if (err == ESP_OK)
            {
                // Persist what the driver applied, not what was asked for:
                // a driver may hold a narrower range than the API.
                applied = vr.getVoltageTrimSteps();
            }
            return err;
        },
        true, false, "trim");

    if (!outcome.any_supported)
    {
        result.apply_err = ESP_ERR_NOT_SUPPORTED;
        result.apply_detail = "no voltage regulator took it";
        return result;
    }
    if (!outcome.any_ok)
    {
        result.apply_err = outcome.first_err;
        result.apply_detail = "rejected by the voltage regulator";
        return result;
    }

    result.persist_err = PMCore::ConfigManager::instance().setInt32(kNvsKeyAsicTrimSteps, applied);
    if (result.persist_err == ESP_OK)
    {
        ESP_LOGI(TAG, "VR trim set to %ld steps", static_cast<long>(applied));
    }
    else
    {
        result.persist_key = kNvsKeyAsicTrimSteps;
    }
    return result;
}

DvfsController::RawResult DvfsController::setVrSwitchingFrequencyKHz(uint32_t frequency_khz)
{
    RawResult result = {};
    uint32_t applied = frequency_khz;
    const VrOutcome outcome = forEachControlVr(
        [frequency_khz, &applied](PMVoltageRegulator::IVoltageRegulator &vr) -> esp_err_t
        {
            const esp_err_t err = vr.setSwitchingFrequencyKHz(frequency_khz);
            if (err == ESP_OK)
            {
                applied = vr.getSwitchingFrequencyKHz();
            }
            return err;
        },
        true, false, "switching frequency");

    if (!outcome.any_ok)
    {
        result.apply_err = outcome.any_supported ? outcome.first_err : ESP_ERR_NOT_SUPPORTED;
        return result;
    }

    result.persist_err = PMCore::ConfigManager::instance().setUint32(kNvsKeyVrFrequency, applied);
    if (result.persist_err == ESP_OK)
    {
        ESP_LOGI(TAG, "VR switching frequency set to %lu kHz", static_cast<unsigned long>(applied));
    }
    else
    {
        result.persist_key = kNvsKeyVrFrequency;
    }
    return result;
}

DvfsController::RawResult DvfsController::setVrSlewRateMvPerUs(float slew_rate_mv_per_us)
{
    RawResult result = {};
    float applied = slew_rate_mv_per_us;
    const VrOutcome outcome = forEachControlVr(
        [slew_rate_mv_per_us, &applied](PMVoltageRegulator::IVoltageRegulator &vr) -> esp_err_t
        {
            const esp_err_t err = vr.setSlewRateMvPerUs(slew_rate_mv_per_us);
            if (err == ESP_OK)
            {
                applied = vr.getSlewRateMvPerUs();
            }
            return err;
        },
        true, false, "slew rate");

    if (!outcome.any_ok)
    {
        result.apply_err = outcome.any_supported ? outcome.first_err : ESP_ERR_NOT_SUPPORTED;
        return result;
    }

    const uint32_t applied_uv_per_us = static_cast<uint32_t>(std::lround(applied * 1000.0f));
    result.persist_err =
        PMCore::ConfigManager::instance().setUint32(kNvsKeyVrSlewRate, applied_uv_per_us);
    if (result.persist_err == ESP_OK)
    {
        ESP_LOGI(TAG, "VR slew rate set to %.4f mV/us", static_cast<double>(applied));
    }
    else
    {
        result.persist_key = kNvsKeyVrSlewRate;
    }
    return result;
}

DvfsController::RawResult DvfsController::setRawVoltage(uint32_t per_asic_mv)
{
    RawResult result = {};
    const uint32_t rail_mv = perAsicMvToRailMv(per_asic_mv);
    if (trim_only_rail_)
    {
        ESP_LOGI(TAG,
                 "Trim-only hash VR board: treating requested voltage as informational "
                 "(per-ASIC=%lu mV rail=%lu mV)",
                 static_cast<unsigned long>(per_asic_mv), static_cast<unsigned long>(rail_mv));
    }
    else
    {
        // No voltage-control regulator at all counts as applied, as it always has.
        const VrOutcome outcome = applyVoltageToRail(rail_mv, false);
        if (outcome.any_supported && !outcome.any_ok)
        {
            result.apply_err = outcome.first_err;
            result.apply_detail = "rejected by the voltage regulator";
            return result;
        }
    }

    if (!PMCore::rawMiningSettingsPersist())
    {
        // The mode is the setting: running chip only, the preset is untouched.
        ESP_LOGI(TAG,
                 "VR voltage set to %lu mV per-ASIC (%lu mV rail); not saved, the mining mode "
                 "restores its preset",
                 static_cast<unsigned long>(per_asic_mv), static_cast<unsigned long>(rail_mv));
        return result;
    }

    auto &cfg = PMCore::ConfigManager::instance();
    result.persist_err = cfg.setUint32(kNvsKeyAsicVoltage, rail_mv);
    if (result.persist_err == ESP_OK)
    {
        ESP_LOGI(TAG, "VR voltage set to %lu mV per-ASIC (%lu mV rail)",
                 static_cast<unsigned long>(per_asic_mv), static_cast<unsigned long>(rail_mv));
    }
    else
    {
        result.persist_key = kNvsKeyAsicVoltage;
    }
    return result;
}

DvfsController::RawResult DvfsController::setRawFrequency(uint32_t frequency_mhz)
{
    RawResult result = {};
    if (coordinator_ == nullptr)
    {
        result.apply_err = ESP_ERR_INVALID_STATE;
        result.apply_detail = "mining coordinator not running";
        return result;
    }
    result.apply_err = coordinator_->adjustFrequency(frequency_mhz);
    if (result.apply_err != ESP_OK)
    {
        return result;
    }

    if (!PMCore::rawMiningSettingsPersist())
    {
        // The mode is the setting: running chip only, the preset is untouched.
        ESP_LOGI(TAG,
                 "ASIC frequency set to %lu MHz; not saved, the mining mode restores its preset",
                 static_cast<unsigned long>(frequency_mhz));
        return result;
    }

    result.persist_err =
        PMCore::ConfigManager::instance().setUint32(kNvsKeyAsicFrequency, frequency_mhz);
    if (result.persist_err == ESP_OK)
    {
        ESP_LOGI(TAG, "ASIC frequency set to %lu MHz", static_cast<unsigned long>(frequency_mhz));
    }
    else
    {
        result.persist_key = kNvsKeyAsicFrequency;
    }
    return result;
}

bool DvfsController::isActiveMode(size_t mode_index, const char *mode_id)
{
    size_t now_index = 0U;
    char now_id[PMCore::kMiningModeIdMaxLength + 1U] = {};
    return (mode_id != nullptr) &&
           PMCore::loadAutotuneMode(PMCore::ConfigManager::instance(), &now_index, now_id,
                                    sizeof(now_id)) &&
           (now_index == mode_index) && (std::strcmp(now_id, mode_id) == 0);
}

esp_err_t DvfsController::applyTunePoint(size_t mode_index, const char *mode_id,
                                         const PMCore::UnitTunePoint &point)
{
    if ((coordinator_ == nullptr) || (asic_count_ == 0U) || (asics_[0] == nullptr) ||
        !isActiveMode(mode_index, mode_id))
    {
        return ESP_ERR_INVALID_STATE;
    }
    auto &cfg = PMCore::ConfigManager::instance();
    const uint32_t live_mhz = asics_[0]->getFrequency();
    const uint32_t rail_mv = perAsicMvToRailMv(point.voltage_mv);
    const bool move_rail = rail_mv != configuredRailMv();
    // Voltage first on the way up, clock first on the way down. An unchanged clock is left
    // alone: every PLL change costs the chip's own group sorting about a minute.
    const bool rail_first = point.frequency_mhz > live_mhz;

    // Each half is saved as soon as it is in place, so a failed second half leaves the saved
    // values true to the hardware.
    auto set_rail = [&]() -> esp_err_t
    {
        const esp_err_t rail_err = applyVoltageToRail(rail_mv, true).first_err;
        return (rail_err == ESP_OK) ? cfg.setUint32(kNvsKeyAsicVoltage, rail_mv) : rail_err;
    };
    esp_err_t err = (move_rail && rail_first) ? set_rail() : ESP_OK;
    if ((err == ESP_OK) && (point.frequency_mhz != live_mhz))
    {
        err = coordinator_->adjustFrequency(point.frequency_mhz);
        if (err == ESP_OK)
        {
            err = cfg.setUint32(kNvsKeyAsicFrequency, point.frequency_mhz);
        }
    }
    if ((err == ESP_OK) && move_rail && !rail_first)
    {
        err = set_rail();
    }
    return err;
}

esp_err_t DvfsController::raiseAutotunedVoltage(size_t mode_index, const char *mode_id,
                                                uint32_t per_asic_mv)
{
    if (trim_only_rail_)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // A mode switch since the window was judged (HTTP, the UI) owns the rail now.
    if (!isActiveMode(mode_index, mode_id))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t rail_mv = perAsicMvToRailMv(per_asic_mv);
    const VrOutcome outcome = applyVoltageToRail(rail_mv, true);
    if (outcome.first_err != ESP_OK)
    {
        return outcome.first_err;
    }
    if (!outcome.any_ok)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // asic_voltage: every later bring-up (re-arm, maintenance, boot) starts from it.
    esp_err_t err = PMCore::ConfigManager::instance().setUint32(kNvsKeyAsicVoltage, rail_mv);
    if (err == ESP_OK)
    {
        err = PMCore::persistUnitVoltageFloorMv(mode_index, mode_id, per_asic_mv);
    }
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Voltage autotune: %lu mV per-ASIC (%lu mV rail) saved for '%s'",
                 static_cast<unsigned long>(per_asic_mv), static_cast<unsigned long>(rail_mv),
                 mode_id);
    }
    return err;
}

DvfsController::AutotuneContext DvfsController::readAutotuneContext()
{
    AutotuneContext context = {};
    auto &cfg = PMCore::ConfigManager::instance();
    context.valid = PMCore::loadAutotuneMode(cfg, &context.mode_index, context.mode_id,
                                             sizeof(context.mode_id));
    (void)cfg.getUint32(kNvsKeyAsicFrequency, &context.frequency_mhz, 0U, false);
    context.voltage_mv = railMvToPerAsicMv(configuredRailMv());
    if (context.valid && PMCore::loadEffectiveMiningModePresetByIndex(cfg, context.mode_index,
                                                                      &context.preset, false))
    {
        context.fan_capped = PMCore::modeFanCap(context.mode_index).max_rpm != 0U;
    }
    return context;
}

uint32_t DvfsController::autotuneStepMv() const
{
    if (trim_only_rail_)
    {
        return 0U;
    }
    for (size_t i = 0U; i < vr_count_; i++)
    {
        const PMVoltageRegulator::IVoltageRegulator *vr = vrs_[i];
        if ((vr == nullptr) || !vr->supportsVoltageControl())
        {
            continue;
        }
        const uint32_t step_uv = vr->getVoltageStepUv();
        if (step_uv == 0U)
        {
            return 0U;
        }
        const uint32_t per_asic_mv = railMvToPerAsicMv((step_uv + 999U) / 1000U);
        return (per_asic_mv > 0U) ? per_asic_mv : 1U;
    }
    return 0U;
}

// ===================================================================
// Mode presets
// ===================================================================

esp_err_t DvfsController::applyPreset(const PMCore::EffectiveMiningModePreset &requested,
                                      bool persist_mode_id)
{
    // Where this unit runs the mode: its fan tune point, or the preset itself.
    PMCore::EffectiveMiningModePreset preset = requested;
    const PMCore::UnitTunePoint point = PMCore::loadUnitTunePoint(requested);
    preset.frequency_mhz = point.frequency_mhz;
    preset.voltage_mv = point.voltage_mv;

    if (preset.id == nullptr || preset.id[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }
    // The clock changes only through the coordinator (gate and maintenance guard); refuse before
    // anything is applied, as setRawFrequency() does.
    if (coordinator_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    auto &cfg = PMCore::ConfigManager::instance();

    uint32_t current_frequency_mhz = 0U;
    if ((asic_count_ > 0U) && (asics_[0] != nullptr))
    {
        current_frequency_mhz = asics_[0]->getFrequency();
    }

    auto apply_voltage = [&](uint32_t voltage_mv) -> esp_err_t
    {
        // Trim-only boards adjust through trim and frequency only.
        if (trim_only_rail_)
        {
            return ESP_OK;
        }
        return applyVoltageToRail(perAsicMvToRailMv(voltage_mv), true).first_err;
    };

    auto apply_frequency = [&](uint32_t frequency_mhz) -> esp_err_t
    { return coordinator_->adjustFrequency(frequency_mhz); };

    if (preset.vr_frequency_khz > 0U)
    {
        const uint32_t khz = preset.vr_frequency_khz;
        const VrOutcome outcome =
            forEachControlVr([khz](PMVoltageRegulator::IVoltageRegulator &vr)
                             { return vr.setSwitchingFrequencyKHz(khz); },
                             true, true, "switching frequency");
        if (outcome.first_err != ESP_OK)
        {
            return outcome.first_err;
        }
        esp_err_t persist_vr_freq_err = cfg.setUint32(kNvsKeyVrFrequency, preset.vr_frequency_khz);
        if (persist_vr_freq_err != ESP_OK)
        {
            return persist_vr_freq_err;
        }
    }

    // Raising the clock needs the voltage first; lowering sheds the clock
    // first so the rail never runs a high clock at the low voltage.
    if (preset.frequency_mhz > current_frequency_mhz)
    {
        esp_err_t voltage_err = apply_voltage(preset.voltage_mv);
        if (voltage_err != ESP_OK)
        {
            return voltage_err;
        }
        esp_err_t frequency_err = apply_frequency(preset.frequency_mhz);
        if (frequency_err != ESP_OK)
        {
            return frequency_err;
        }
    }
    else
    {
        esp_err_t frequency_err = apply_frequency(preset.frequency_mhz);
        if (frequency_err != ESP_OK)
        {
            return frequency_err;
        }
        esp_err_t voltage_err = apply_voltage(preset.voltage_mv);
        if (voltage_err != ESP_OK)
        {
            return voltage_err;
        }
    }

    esp_err_t persist_freq_err = cfg.setUint32(kNvsKeyAsicFrequency, preset.frequency_mhz);
    if (persist_freq_err != ESP_OK)
    {
        return persist_freq_err;
    }
    esp_err_t persist_voltage_err =
        cfg.setUint32(kNvsKeyAsicVoltage, perAsicMvToRailMv(preset.voltage_mv));
    if (persist_voltage_err != ESP_OK)
    {
        return persist_voltage_err;
    }
    if (persist_mode_id)
    {
        esp_err_t persist_mode_err = cfg.setString(PMCore::NVS_KEY_MINING_MODE, preset.id);
        if (persist_mode_err != ESP_OK)
        {
            return persist_mode_err;
        }
    }
    PMCore::publishActiveMode(preset.id);
    ESP_LOGI(TAG, "Applied mining mode '%s' (%lu MHz, %lu mV)", preset.id,
             static_cast<unsigned long>(preset.frequency_mhz),
             static_cast<unsigned long>(preset.voltage_mv));
    return ESP_OK;
}

// ===================================================================
// ASIC clock change on a running chain
// ===================================================================

esp_err_t DvfsController::applyChainFrequency(PMAsic::IAsicDriver *const *asics,
                                              size_t asic_count, uint32_t freq_mhz,
                                              RailOffFn rail_off, RailOnFn rail_on,
                                              void *rail_ctx)
{
    if ((asics == nullptr) || (asic_count == 0U) || (asics[0] == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }

    // The first chip stands for the chain: all chips are adjusted together.
    const uint32_t current_freq = asics[0]->getFrequency();
    if (freq_mhz == current_freq)
    {
        return ESP_OK;
    }

    // Voltage is whatever was configured - a mining-mode preset or an explicit
    // API override, persisted in NVS. A frequency change never recomputes it:
    // there is no V/F model, because a guessed curve would silently override
    // the operating point chosen for the board.
    const uint32_t configured_voltage = configuredRailMv();

    ESP_LOGI(TAG, "Frequency: %lu MHz -> %lu MHz at configured VR %lu mV (%zu ASICs)",
             static_cast<unsigned long>(current_freq), static_cast<unsigned long>(freq_mhz),
             static_cast<unsigned long>(configured_voltage), asic_count);

    // Check if any ASIC requires VR power cycling for frequency changes
    bool needs_vr_cycle = false;
    for (size_t i = 0U; i < asic_count; i++)
    {
        if ((asics[i] != nullptr) && asics[i]->requiresVrCycleOnFreqChange())
        {
            needs_vr_cycle = true;
            break;
        }
    }

    if (needs_vr_cycle && (rail_off != nullptr) && (rail_on != nullptr))
    {
        // VR power cycle: disable VR -> reconfigure ASICs -> re-enable VR
        ESP_LOGI(TAG, "DVFS: VR power cycle (disable -> reconfig -> enable)");

        // 1. Disable VR output (hash cores lose power, IO domain stays alive)
        esp_err_t err = rail_off(rail_ctx);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "DVFS VR disable failed: %s", esp_err_to_name(err));
            return err;
        }

        // 2. Reconfigure ASIC PLL at new frequency (IO domain still powered)
        for (size_t i = 0U; i < asic_count; i++)
        {
            if (asics[i] == nullptr)
            {
                continue;
            }
            err = asics[i]->setFrequency(freq_mhz);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "DVFS setFrequency failed on %s: %s", asics[i]->getName(),
                         esp_err_to_name(err));
                // Re-enable VR at the configured voltage to avoid leaving
                // cores unpowered
                (void)rail_on(configured_voltage, rail_ctx);
                return err;
            }
        }

        // 3. Re-enable VR at the configured voltage and wait for power good
        err = rail_on(configured_voltage, rail_ctx);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "DVFS VR re-enable failed: %s", esp_err_to_name(err));
            return err;
        }

        return ESP_OK;
    }

    // The VR setpoint is left alone: only the PLL changes here.
    for (size_t i = 0U; i < asic_count; i++)
    {
        if (asics[i] == nullptr)
        {
            continue;
        }
        const esp_err_t err = asics[i]->setFrequency(freq_mhz);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "setFrequency failed on %s: %s", asics[i]->getName(),
                     esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

} // namespace PMMining
