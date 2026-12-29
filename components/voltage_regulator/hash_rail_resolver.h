// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hash_rail_resolver.h
 * @brief Which regulator owns the hash rail, and what kind of board this is
 *
 * The single home of the hash-rail selection policies. Header-only and free of ComponentRegistry so
 * host tests can drive it with synthetic tables.
 *
 * Two deliberately different runtime selectors exist, and the difference is the point:
 *
 * - findPrimaryVoltageControlVr(): the regulator voltage control acts on.
 *   No fallback - when no regulator supports voltage control, there is no
 *   control, and pretending the first regulator is controllable would make a
 *   dumb-VR board claim adjustability.
 * - findPrimaryTelemetryVr(): the regulator aggregate readings are attributed
 *   to. Falls back to the first regulator, because telemetry attribution must
 *   name someone even on a board with no controllable rail.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "vr_interface.h"
#include "core/generated/board_config.h"
#include <cstddef>
#include <cstring>

namespace PMVoltageRegulator
{

/**
 * @brief Platforms whose driver cannot move the rail voltage
 *
 * This list is the config-time mirror of the drivers that override
 * supportsVoltageControl() to false, for decisions taken before driver
 * instances exist. hash_rail_resolver_tests
 * (non_adjustable_list_matches_the_drivers_capability_answers) pins the two in
 * agreement; a new non-adjustable platform must appear in both places.
 */
inline bool isNonAdjustableVrPlatform(const char *platform)
{
    if (platform == nullptr)
    {
        return false;
    }
    return (std::strcmp(platform, "dumb") == 0) || (std::strcmp(platform, "gpio_pgood") == 0);
}

inline bool isHashEngineVrConfig(const BoardConfig::VRConfig &vr_cfg)
{
    return vr_cfg.role == BoardConfig::VRRole::HashEngine;
}

/**
 * @brief A board whose hash rail is fixed but carries a trim device
 *
 * True when the hash-engine role holds both a non-adjustable rail (the real
 * supply) and an adjustable device (a trim DAC riding on it). Raw voltage
 * writes are refused on such a board; only trim moves the operating point.
 */
inline bool isTrimOnlyHashRail(const BoardConfig::VRConfig *vr_cfgs, size_t vr_count)
{
    if (vr_cfgs == nullptr || vr_count == 0U)
    {
        return false;
    }

    bool has_hash_adjustable = false;
    bool has_hash_non_adjustable = false;
    for (size_t i = 0U; i < vr_count; i++)
    {
        if (!isHashEngineVrConfig(vr_cfgs[i]))
        {
            continue;
        }

        if (isNonAdjustableVrPlatform(vr_cfgs[i].platform))
        {
            has_hash_non_adjustable = true;
        }
        else
        {
            has_hash_adjustable = true;
        }
    }

    return has_hash_non_adjustable && has_hash_adjustable;
}

/// isTrimOnlyHashRail() over this board's generated table.
inline bool isTrimOnlyHashVoltageBoard()
{
    return isTrimOnlyHashRail(BoardConfig::getVRConfigs(), BoardConfig::getVRCount());
}

/**
 * @brief Config of the first hash-engine regulator that can move the rail
 *
 * @return nullptr when every hash-engine regulator is non-adjustable
 */
inline const BoardConfig::VRConfig *
findPrimaryVoltageControlVrConfig(const BoardConfig::VRConfig *vr_cfgs, size_t vr_count)
{
    if (vr_cfgs == nullptr || vr_count == 0U)
    {
        return nullptr;
    }

    for (size_t i = 0U; i < vr_count; i++)
    {
        const BoardConfig::VRConfig &vr_cfg = vr_cfgs[i];
        if (!isHashEngineVrConfig(vr_cfg) || isNonAdjustableVrPlatform(vr_cfg.platform))
        {
            continue;
        }
        return &vr_cfg;
    }

    return nullptr;
}

/// findPrimaryVoltageControlVrConfig() over this board's generated table.
inline const BoardConfig::VRConfig *findPrimaryVoltageControlVrConfig()
{
    return findPrimaryVoltageControlVrConfig(BoardConfig::getVRConfigs(),
                                             BoardConfig::getVRCount());
}

/**
 * @brief The regulator voltage control acts on; nullptr when none supports it
 */
inline IVoltageRegulator *findPrimaryVoltageControlVr(IVoltageRegulator *const *vrs,
                                                      size_t vr_count)
{
    for (size_t i = 0U; i < vr_count; i++)
    {
        IVoltageRegulator *vr = vrs[i];
        if (vr != nullptr && vr->supportsVoltageControl())
        {
            return vr;
        }
    }
    return nullptr;
}

/**
 * @brief The regulator aggregate readings are attributed to
 *
 * First one that supports voltage control, else simply the first - telemetry
 * must name someone even on a board with no controllable rail.
 */
inline IVoltageRegulator *findPrimaryTelemetryVr(IVoltageRegulator *const *vrs, size_t vr_count)
{
    IVoltageRegulator *control = findPrimaryVoltageControlVr(vrs, vr_count);
    if (control != nullptr)
    {
        return control;
    }
    return (vr_count > 0U) ? vrs[0] : nullptr;
}

/**
 * @brief Default switching frequency a UI shows before any override
 *
 * The board yaml wins; a board that declares none inherits the silicon
 * default the driver reports (0 when the device has no programmable fsw).
 */
inline uint32_t resolveDefaultVrSwitchingFrequencyKHz(const BoardConfig::VRConfig *vr_cfg,
                                                      const IVoltageRegulator *vr)
{
    if (vr_cfg == nullptr)
    {
        return 0U;
    }

    uint32_t default_khz = vr_cfg->default_switching_frequency_khz;
    if (default_khz == 0U && vr != nullptr)
    {
        default_khz = vr->getDefaultSwitchingFrequencyKHz();
    }
    return default_khz;
}

} // namespace PMVoltageRegulator
