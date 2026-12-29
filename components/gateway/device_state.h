// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file device_state.h
 * @brief How far the device is with bringing mining up, and its wall clock
 *
 * GET /api/status reports both; a product's screen shows them too.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMMining
{
class MiningCoordinator;
}
namespace PMWifi
{
class WiFiManager;
}

namespace PMGateway
{

/**
 * @brief How far the device is with bringing mining up
 *
 * The REST API reports it as the string startupPhaseName() gives (`ui.startup_phase`),
 * which is an external contract.
 */
enum class StartupPhase : uint8_t
{
    UNKNOWN = 0,      ///< Not resolved yet (API string "")
    SETUP_QR,         ///< Setup hotspot up: "setup_qr"
    SAFE_MODE,        ///< Boot-loop safe mode: "safe_mode"
    THERMAL_COOLDOWN, ///< Hashing stopped by a thermal shutdown: "thermal_cooldown"
    MINING_HALTED,    ///< Hashing stopped by another fault: "mining_halted"
    WIFI_CONNECTED,   ///< Associated, no address yet: "wifi_connected"
    CONNECTING_WIFI,  ///< Joining the network: "connecting_wifi"
    HASH_PAUSED,      ///< Hash power gated (no network or no pool work): "hash_paused"
    STARTING_MINING,  ///< Network up, mining not running yet: "starting_mining"
    READY,            ///< Mining: "ready"
};

/** The API string for @p phase (GET /api/status `ui.startup_phase`). */
inline const char *startupPhaseName(StartupPhase phase)
{
    switch (phase)
    {
    case StartupPhase::SETUP_QR:
        return "setup_qr";
    case StartupPhase::SAFE_MODE:
        return "safe_mode";
    case StartupPhase::THERMAL_COOLDOWN:
        return "thermal_cooldown";
    case StartupPhase::MINING_HALTED:
        return "mining_halted";
    case StartupPhase::WIFI_CONNECTED:
        return "wifi_connected";
    case StartupPhase::CONNECTING_WIFI:
        return "connecting_wifi";
    case StartupPhase::HASH_PAUSED:
        return "hash_paused";
    case StartupPhase::STARTING_MINING:
        return "starting_mining";
    case StartupPhase::READY:
        return "ready";
    case StartupPhase::UNKNOWN:
    default:
        return "";
    }
}

/** From the setup hotspot, the faults, the station and the coordinator; nullptr: not there (yet). */
StartupPhase resolveStartupPhase(PMWifi::WiFiManager *wifi,
                                 PMMining::MiningCoordinator *coordinator);

static constexpr size_t kTimeZoneLabelMaxChars = 16U;

/// The wall clock with its local offset.
struct ClockState
{
    uint64_t epoch_s = 0U;
    uint16_t subsecond_ms = 0U;
    bool local_valid = false; ///< false until the clock is set
    int32_t utc_offset_min = 0;
    char tz_label[kTimeZoneLabelMaxChars] = {};
};

/** Read the clock into @p out; left as it is while the clock is not set. */
void readClockState(ClockState *out);

} // namespace PMGateway
